/*
 * SDK speaker: one sound at a time, played from a PSRAM ring of 16 kHz mono
 * PCM by an output task. A producer (beep, TTS stream) calls
 * gadget_sound_begin(), writes PCM, then gadget_sound_end(). A new sound or
 * gadget_sound_stop() drops whatever is still queued. The board's amplifier
 * is switched on with the first samples and off after a second of silence.
 */
#include <math.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "lisa_kv.h"

#include "platform_arcs.h"
#include "gadget_board.h"
#include "gadget_pcm.h"
#include "gadget_sound.h"

#define TAG "gadget_sound"
#include "lisa_log.h"

#define RATE            GADGET_SOUND_RATE
#define RING_SAMPLES    (RATE * 30)     /* 30 s, 960 KB of PSRAM; ingress overflow fails explicitly */
#define PREFILL_SAMPLES (RATE * 25)     /* leave 5 s free so long replies cannot deadlock */
#define BLOCK           256             /* one DMA buffer, 16 ms */
#define AMP_OFF_MS      1000
#define AMP_ON_SETTLE_MS 20
#define KV_VOLUME       "gadget.volume"
#define DEFAULT_VOLUME  70

static int16_t *s_ring;
static size_t s_head, s_tail, s_count;     /* guarded by s_lock */
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static volatile uint32_t s_gen;            /* bumped by begin/stop: older producers give up */
static volatile gadget_sound_state_t s_state = GADGET_SOUND_IDLE;
static volatile bool s_input_done = true;
static volatile bool s_buffering;
static char s_error[48];
static bool s_adaptive, s_started;
static size_t s_prefill;
static uint64_t s_rebuffer_at;
static impo_arcs_playback_snapshot_t s_play;
static impo_arcs_receipts_t *s_receipts;
static char s_boot_id[17];
static int s_volume = DEFAULT_VOLUME;
static int32_t s_gain_q15;
static void (*s_set_amp)(bool on);

static void apply_volume(int percent)
{
    s_volume = percent;
    /* Squared curve: loudness feels closer to linear in percent. */
    s_gain_q15 = (int32_t)percent * percent * 32767 / 10000;
}

/* ---- ring ---- */

static size_t ring_take(int16_t *out, size_t max, uint32_t *gen)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *gen = s_gen;
    size_t n = s_count < max ? s_count : max;
    size_t first=RING_SAMPLES-s_tail;if(first>n)first=n;
    memcpy(out,s_ring+s_tail,first*sizeof(*out));
    memcpy(out+first,s_ring,(n-first)*sizeof(*out));
    s_tail=(s_tail+n)%RING_SAMPLES;
    s_count -= n;
    xSemaphoreGive(s_lock);
    return n;
}

size_t gadget_sound_room(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t room = RING_SAMPLES - s_count;
    xSemaphoreGive(s_lock);
    return room;
}

/* ---- producer side ---- */

static uint32_t begin_sound(const char *what, bool buffered, bool adaptive, uint32_t prefill, bool idle_only)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if(idle_only && s_state!=GADGET_SOUND_IDLE && s_state!=GADGET_SOUND_FAILED) { xSemaphoreGive(s_lock); return 0; }
    s_head = s_tail = s_count = 0;
    if(!++s_gen)++s_gen;
    impo_arcs_receipts_begin(s_receipts,s_gen,what,plat_uptime_ms());
    s_buffering = buffered;
    s_adaptive = adaptive;
    s_started = false;
    s_rebuffer_at = 0;
    s_prefill = adaptive ? RATE * prefill / 1000 : PREFILL_SAMPLES;
    memset(&s_play, 0, sizeof(s_play));
    s_play.generation = s_gen;
    s_play.prefill_ms = adaptive ? prefill : 25000;
    s_input_done = false;
    s_error[0] = '\0';
    s_state = GADGET_SOUND_FETCHING;
    uint32_t gen = s_gen;
    xSemaphoreGive(s_lock);
    LISA_LOGI(TAG, "begin %s gen=%u adaptive=%u prefill_ms=%u", what, (unsigned)gen,
              (unsigned)adaptive, (unsigned)s_play.prefill_ms);
    return gen;
}
uint32_t gadget_sound_begin(const char *what) { return begin_sound(what, false, false, 0, false); }
uint32_t gadget_sound_begin_buffered(const char *what) { return begin_sound(what, true, false, 0, false); }
uint32_t gadget_sound_begin_adaptive(const char *what, uint32_t prefill_ms)
{ return begin_sound(what, true, true, prefill_ms, false); }
uint32_t gadget_sound_begin_if_idle(const char *what)
{ return s_lock ? begin_sound(what,false,false,0,true) : 0; }
const char *gadget_sound_boot_id(void) { return s_boot_id; }
bool gadget_sound_receipt_get(uint32_t id, impo_arcs_receipt_t *out)
{
    if(!s_lock || !s_receipts)return false;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    bool found=impo_arcs_receipts_get(s_receipts,id,out);
    xSemaphoreGive(s_lock);return found;
}
void gadget_sound_receipt_watch(uint32_t id)
{
    if(!s_lock)return;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    for(unsigned i=0;i<IMPO_RECEIPT_HISTORY;i++) {
        impo_arcs_receipt_t *r=&s_receipts->entries[i];
        if(r->playback_id==id){r->notify=true;if(r->state>=IMPO_PLAYBACK_COMPLETED)r->pending_event=true;}
    }
    xSemaphoreGive(s_lock);
}
bool gadget_sound_receipt_event(impo_arcs_receipt_t *out)
{
    if(!s_lock || !out)return false;
    bool found=false;xSemaphoreTake(s_lock,portMAX_DELAY);
    for(unsigned n=0;n<IMPO_RECEIPT_HISTORY;n++) {
        unsigned i=(s_receipts->next+n)%IMPO_RECEIPT_HISTORY;
        if(s_receipts->entries[i].pending_event){*out=s_receipts->entries[i];found=true;break;}
    }
    xSemaphoreGive(s_lock);return found;
}
void gadget_sound_receipt_event_ack(uint32_t id)
{
    if(!s_lock)return;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    for(unsigned i=0;i<IMPO_RECEIPT_HISTORY;i++)
        if(s_receipts->entries[i].playback_id==id)s_receipts->entries[i].pending_event=false;
    xSemaphoreGive(s_lock);
}
void gadget_sound_playback_snapshot(impo_arcs_playback_snapshot_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->generation=s_gen;out->queued_samples=(uint32_t)s_count;
    out->played_samples=s_play.played_samples;out->underruns=s_play.underruns;
    out->underrun_ms=s_play.underrun_ms+(s_rebuffer_at ? (uint32_t)(plat_uptime_ms()-s_rebuffer_at) : 0);
    out->prefill_ms=s_play.prefill_ms;out->first_write_ms=s_play.first_write_ms;
    out->last_write_ms=s_play.last_write_ms;out->rebuffering=s_started && s_buffering;
    xSemaphoreGive(s_lock);
}

int gadget_sound_write(uint32_t gen, const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    uint32_t waited = 0;
    while (samples > 0) {
        if (gen != s_gen) {
            return -1;   /* replaced or stopped */
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (gen != s_gen || s_state==GADGET_SOUND_FAILED) { xSemaphoreGive(s_lock); return -1; }
        size_t room = RING_SAMPLES - s_count;
        size_t n = samples < room ? samples : room;
        size_t first=RING_SAMPLES-s_head;if(first>n)first=n;
        memcpy(s_ring+s_head,pcm,first*sizeof(*pcm));
        memcpy(s_ring,pcm+first,(n-first)*sizeof(*pcm));
        s_head=(s_head+n)%RING_SAMPLES;
        s_count += n;
        if (n > 0 && !s_buffering && (s_state == GADGET_SOUND_FETCHING || s_state == GADGET_SOUND_DECODING)) {
            s_state = GADGET_SOUND_PLAYING;
        }
        xSemaphoreGive(s_lock);
        pcm += n;
        samples -= n;
        if (samples > 0) {
            if (waited >= timeout_ms) {
                return -2;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            waited += 20;
        }
    }
    return 0;
}

void gadget_sound_end(uint32_t gen, const char *error)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen != s_gen) { xSemaphoreGive(s_lock); return; }
    if (error) {
        if(s_rebuffer_at){s_play.underrun_ms+=(uint32_t)(plat_uptime_ms()-s_rebuffer_at);s_rebuffer_at=0;}
        s_head=s_tail=s_count=0;s_buffering=false;
        snprintf(s_error,sizeof(s_error),"%s",error);
        s_state=GADGET_SOUND_FAILED;
        impo_arcs_receipts_update(s_receipts,gen,IMPO_PLAYBACK_FAILED,error,plat_uptime_ms());
    }
    s_input_done=true;
    xSemaphoreGive(s_lock);
    if (error) LISA_LOGW(TAG,"sound failed: %s",error);
}

void gadget_sound_set_decoding(uint32_t gen)
{
    if (gen == s_gen && s_state == GADGET_SOUND_FETCHING) {
        s_state = GADGET_SOUND_DECODING;
    }
}

void gadget_sound_release_buffer(uint32_t gen)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (gen == s_gen && !s_adaptive && s_buffering && s_count && s_state != GADGET_SOUND_FAILED) {
        s_prefill = s_count;
        s_play.prefill_ms = (uint32_t)(s_count * 1000u / RATE);
        s_buffering = false;
    }
    xSemaphoreGive(s_lock);
}

void gadget_sound_stop(void)
{
    xSemaphoreTake(s_lock,portMAX_DELAY);
    impo_arcs_receipts_update(s_receipts,s_gen,IMPO_PLAYBACK_INTERRUPTED,"stopped",plat_uptime_ms());
    s_gen++;s_buffering=false;s_head=s_tail=s_count=0;s_input_done=true;s_state=GADGET_SOUND_IDLE;
    xSemaphoreGive(s_lock);
}

/* ---- state ---- */

gadget_sound_state_t gadget_sound_state(void)
{
    return s_state;
}

const char *gadget_sound_error(void)
{
    return s_error;
}

int gadget_sound_volume(void)
{
    return s_volume;
}

int gadget_sound_set_volume(int percent)
{
    if (percent < 0 || percent > 100) {
        return -1;
    }
    apply_volume(percent);
    lisa_kv_set_int(KV_VOLUME, percent);
    return 0;
}

/* ---- beep: a short rising chirp, 620 -> 1180 Hz over 90 ms (the impo-gadget-sdk sound) ---- */

static int chirp(double f0, double f1, uint32_t *playback_id)
{
    enum { N = RATE * 90 / 1000 };
    static int16_t *pcm;
    if (pcm == NULL && (pcm = malloc(N * sizeof(int16_t))) == NULL) {
        return -1;
    }
    double phase = 0;
    for (int i = 0; i < N; i++) {
        double x = (double)i / N;
        double f = f0 + (f1 - f0) * x;
        phase += 2 * M_PI * f / RATE;
        double env = (x < 0.1 ? x / 0.1 : 1.0) * (1 - x) * (1 - x);
        double v = sin(phase) + 0.3 * sin(3 * phase);
        pcm[i] = (int16_t)(7000 * env * v);
    }
    uint32_t gen = gadget_sound_begin("beep");
    if(playback_id)*playback_id=gen;
    int r = gadget_sound_write(gen, pcm, N, 500);
    gadget_sound_end(gen, NULL);
    return r;
}

int gadget_sound_beep(void)
{
    return chirp(620, 1180, NULL);
}

int gadget_sound_beep_tracked(uint32_t *playback_id) { return chirp(620,1180,playback_id); }

int gadget_sound_beep_down(void)
{
    return chirp(1180, 620, NULL);
}

/* ---- output task ---- */

static void out_task(void *arg)
{
    (void)arg;
    static int16_t block[BLOCK];
    int wd = plat_watchdog_register("gadget_snd", 5000);
    bool amp = false;
    uint32_t quiet_ms = 0;
    uint16_t tail_rms[10] = { 0 }, tail_peak[10] = { 0 };   /* the last 160 ms played, for the log */
    unsigned tail_at = 0;
    bool played = false;
    uint32_t written_gen = 0;
    for (;;) {
        plat_watchdog_checkin(wd);
        /* Keep the current 30 s PSRAM ring; do not increase internal SRAM. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_adaptive && s_started && !s_input_done && !s_buffering && s_count < BLOCK) {
            s_buffering=true;s_rebuffer_at=plat_uptime_ms();s_play.underruns++;
            uint32_t target=s_play.prefill_ms+200;
            if (target>2000) target=2000;
            s_play.prefill_ms=target;s_prefill=RATE*target/1000;
        }
        bool wait=s_buffering && !s_input_done && s_count<s_prefill;
        bool silence=wait && s_started && s_adaptive;
        uint32_t wait_gen=s_gen;
        if (!wait && s_buffering) {
            s_buffering=false;
            if (s_rebuffer_at) {
                s_play.underrun_ms+=(uint32_t)(plat_uptime_ms()-s_rebuffer_at);s_rebuffer_at=0;
            }
            if (s_count) s_state=GADGET_SOUND_PLAYING;
        }
        xSemaphoreGive(s_lock);
        if (wait) {
            if (silence) { if(wait_gen!=s_gen)continue;memset(block,0,sizeof(block));plat_audio_write(block,BLOCK); }
            else vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        uint32_t gen;
        size_t n = ring_take(block, BLOCK, &gen);
        if (n == 0) {
            if (played) {
                played = false;
                char line[160];
                int o = 0;
                for (unsigned i = 0; i < 10; i++) {
                    unsigned k = (tail_at + i) % 10;
                    o += snprintf(line + o, sizeof(line) - o, " %u/%u", tail_rms[k], tail_peak[k]);
                }
                LISA_LOGI(TAG, "ended; last 10 blocks rms/peak:%s", line);
            }
            xSemaphoreTake(s_lock,portMAX_DELAY);
            /* ARCS has twelve 16 ms DMA buffers. A 200 ms guard covers their
             * maximum queued tail; this is a software drain, not acoustic proof. */
            if(gen==s_gen && s_input_done && !s_count && s_state==GADGET_SOUND_PLAYING &&
               plat_uptime_ms()-s_play.last_write_ms>=200) {
                s_state=GADGET_SOUND_IDLE;
                impo_arcs_receipts_update(s_receipts,gen,IMPO_PLAYBACK_COMPLETED,NULL,plat_uptime_ms());
            }
            xSemaphoreGive(s_lock);
            if (amp && quiet_ms >= AMP_OFF_MS) {
                LISA_LOGI(TAG, "amp off");
                s_set_amp(false);
                amp = false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            quiet_ms += 10;
            continue;
        }
        quiet_ms = 0;
        if (!amp && s_set_amp != NULL) {
            s_set_amp(true);
            amp = true;
            vTaskDelay(pdMS_TO_TICKS(AMP_ON_SETTLE_MS));
        }
        if (gen != s_gen) continue; /* cancellation during amplifier settle */
        for (size_t i = 0; i < n; i++) {
            block[i] = (int16_t)(((int32_t)block[i] * s_gain_q15) >> 15);
        }
        if (n < BLOCK) {
            memset(block + n, 0, (BLOCK - n) * sizeof(int16_t));
        }
        int peak = 0;
        for (size_t i = 0; i < BLOCK; i++) {
            int a = block[i] < 0 ? -block[i] : block[i];
            peak = a > peak ? a : peak;
        }
        tail_rms[tail_at] = (uint16_t)gadget_pcm_rms(block, BLOCK);
        tail_peak[tail_at] = (uint16_t)peak;
        tail_at = (tail_at + 1) % 10;
        played = true;
        if (gen != s_gen) continue;
        int result = plat_audio_write(block, BLOCK);
        xSemaphoreTake(s_lock,portMAX_DELAY);
        if (gen==s_gen && result>=0) {
            s_started=true;s_play.played_samples+=(uint32_t)n;
            if (!s_play.first_write_ms) s_play.first_write_ms=plat_uptime_ms();
            s_play.last_write_ms=plat_uptime_ms();
            impo_arcs_receipts_update(s_receipts,gen,IMPO_PLAYBACK_PLAYING,NULL,plat_uptime_ms());
        }
        if(gen==s_gen && result<0) {
            s_head=s_tail=s_count=0;s_input_done=true;s_buffering=false;s_state=GADGET_SOUND_FAILED;
            strcpy(s_error,"audio output failed");
            impo_arcs_receipts_update(s_receipts,gen,IMPO_PLAYBACK_FAILED,s_error,plat_uptime_ms());
        }
        xSemaphoreGive(s_lock);
        if (gen == s_gen && gen != written_gen) {
            written_gen = gen;
            /* Driver acceptance is not a DMA callback or acoustic first sound. */
            LISA_LOGI(TAG, "sound_first_write gen=%u mono_ms=%llu result=%d", (unsigned)gen,
                      (unsigned long long)plat_uptime_ms(), result);
        }
    }
}

int gadget_sound_start(void (*set_amp)(bool on))
{
    s_set_amp = set_amp;
    int v = DEFAULT_VOLUME;
    if (lisa_kv_get_int(KV_VOLUME, &v) != 0 || v < 0 || v > 100) {
        v = DEFAULT_VOLUME;
    }
    apply_volume(v);
    s_receipts=calloc(1,sizeof(*s_receipts)>1024?sizeof(*s_receipts):1025);
    uint32_t nonce[2]={0};
    if(plat_random(nonce,sizeof(nonce))!=0)return -1;
    snprintf(s_boot_id,sizeof(s_boot_id),"%08x%08x",(unsigned)nonce[0],(unsigned)nonce[1]);
    s_ring = malloc(RING_SAMPLES * sizeof(int16_t));
    s_lock = xSemaphoreCreateMutex();
    if (s_ring == NULL || s_lock == NULL || s_receipts == NULL) {
        LISA_LOGE(TAG, "no memory for the sound ring");
        return -1;
    }
    if (plat_audio_start() != 0) {
        return -1;
    }
    if (xTaskCreate(out_task, "gadget_snd", 3072 / sizeof(StackType_t), NULL, 7, &s_task) != pdPASS) {
        return -1;
    }
    LISA_LOGI(TAG, "speaker ready, volume %d%%", s_volume);
    return 0;
}

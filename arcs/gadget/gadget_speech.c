/* Official /tts, one active request, immutable-text segments and a bounded
 * ingress. Link callbacks only copy; the speech task owns WAV/resampling. */
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "semphr.h"
#include "task.h"
#include "cJSON.h"
#include "gadget_pcm.h"
#include "gadget_sound.h"
#include "gadget_speech.h"
#include "impo_link.h"
#include "platform_arcs.h"
#define TAG "gadget_speech"
#include "lisa_log.h"
#define INGRESS 65536u
#define TEXT_MAX 16384u
#define CHUNK 2048u
static SemaphoreHandle_t s_lock;
static uint8_t *s_ingress, *s_chunk;
static char *s_pending;
#define STREAM_QUEUE 8u
static char *s_text_queue[STREAM_QUEUE];
static unsigned s_text_head,s_text_count;
static size_t s_text_bytes;
static bool s_stream_mode,s_stream_finished;
static uint64_t s_text_progress;
static void clear_text_locked(void) {
    for(unsigned i=0;i<STREAM_QUEUE;i++){free(s_text_queue[i]);s_text_queue[i]=NULL;}
    s_text_head=s_text_count=0;s_text_bytes=0;
}
static uint32_t s_epoch, s_token;
static int s_handle=-1;
static bool s_active, s_net_done, s_abort;
static size_t s_head,s_tail,s_count;
static char s_error[48];
static impo_arcs_playback_config_t s_config={false,800,false};
static impo_arcs_playback_snapshot_t s_stats;
static void save_sound_locked(void);
static uint32_t s_sound_gen, s_learned_prefill=800, s_clean;
static bool live(uint32_t epoch) {
    xSemaphoreTake(s_lock,portMAX_DELAY);bool ok=s_active && s_epoch==epoch && !s_abort;
    xSemaphoreGive(s_lock);return ok;
}
static void body_status(void *ctx,int status) {
    xSemaphoreTake(s_lock,portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx==s_token && s_active && !s_stats.first_status_ms)
        s_stats.first_status_ms=plat_uptime_ms();
    if ((uint32_t)(uintptr_t)ctx==s_token && s_active && status!=200) {
        s_abort=true;strcpy(s_error,"TTS status");
    }
    xSemaphoreGive(s_lock);
}
static void body_data(void *ctx,const unsigned char *data,size_t len) {
    xSemaphoreTake(s_lock,portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx==s_token && s_active && !s_abort) {
        if (!s_stats.first_body_ms) s_stats.first_body_ms=plat_uptime_ms();
        if (len>INGRESS-s_count) {
            s_stats.ingress_overflows++;s_abort=true;strcpy(s_error,"TTS ingress full");
        } else {
            size_t first=INGRESS-s_head;if(first>len)first=len;
            memcpy(s_ingress+s_head,data,first);memcpy(s_ingress,data+first,len-first);
            s_head=(s_head+len)%INGRESS;s_count+=len;s_stats.received_bytes+=(uint32_t)len;
            if(s_count>s_stats.ingress_high_water)s_stats.ingress_high_water=(uint32_t)s_count;
        }
    }
    xSemaphoreGive(s_lock);
}
static void body_end(void *ctx,const char *error) {
    xSemaphoreTake(s_lock,portMAX_DELAY);
    if ((uint32_t)(uintptr_t)ctx==s_token && s_active) {
        s_net_done=true;
        if(error){s_abort=true;snprintf(s_error,sizeof(s_error),"%s",error);}
    }
    xSemaphoreGive(s_lock);
}
static const impo_link_stream_sink_ctx_t sink={NULL,body_status,body_data,body_end};
typedef struct { uint32_t epoch,gen,samples; } emit_ctx;
static int emit(void *ctx,const int16_t *pcm,size_t n) {
    emit_ctx *e=ctx;
    if (!live(e->epoch))return -1;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    if(s_epoch==e->epoch && !s_stats.first_pcm_ms && n){
        s_stats.first_pcm_ms=plat_uptime_ms();
        LISA_LOGI(TAG,"speech_timing gen=%u stage=first_pcm mono_ms=%llu",(unsigned)e->gen,(unsigned long long)s_stats.first_pcm_ms);
    }
    xSemaphoreGive(s_lock);
    /* Short retry slices preserve cancellation and keep the Link task independent. */
    size_t total=n;
    while(n) {
        if(!live(e->epoch))return -1;
        size_t room=gadget_sound_room(),take=n<room?n:room;
        if(take){if(gadget_sound_write(e->gen,pcm,take,0))return -1;pcm+=take;n-=take;}
        else vTaskDelay(pdMS_TO_TICKS(5));
    }
    e->samples+=(uint32_t)total;
    return 0;
}
/* Bound every immutable TTS span, including the final suffix of an incremental
 * reply. Preserve all bytes. Prefer sentences/words, but never let missing
 * punctuation produce an unbounded request. This is a text bound, not an
 * audio-duration guarantee; the ingress still fails explicitly on overflow. */
#define SEGMENT_CODEPOINTS 120u
static size_t segment_len(const char *text,size_t off,bool sentence) {
    size_t length=strlen(text+off);
    size_t min=off?180:48,max=off?600:240,last=0,word=0,chars=0,last_chars=0,word_chars=0;
    for(size_t i=0;i<length;) {
        unsigned char c=(unsigned char)text[off+i];size_t k=c<0x80?1:(c<0xe0?2:(c<0xf0?3:4));
        if(k>length-i)return length;
        bool stop=c=='!'||c=='?'||c=='\n'||(k==3 && (!memcmp(text+off+i,"。",3)||!memcmp(text+off+i,"！",3)||!memcmp(text+off+i,"？",3)));
        i+=k;chars++;
        if(stop){last=i;last_chars=chars;if(sentence && i>=min)return i;}
        if(c==' '||c=='\t'||c=='\n'){word=i;word_chars=chars;}
        if(sentence && i>=max && last)return last;
        if(chars>=SEGMENT_CODEPOINTS) {
            if(last_chars>=SEGMENT_CODEPOINTS/2)return last;
            if(word_chars>=SEGMENT_CODEPOINTS/2)return word;
            return i;
        }
    }
    return length;
}
static void speech_task(void *arg) {
    (void)arg;
    uint32_t owned=0;char *text=NULL;size_t offset=0;
    gadget_wav_t wav;emit_ctx e={0};bool request=false,body_logged=false;uint32_t deadline=0;
    for(;;) {
        xSemaphoreTake(s_lock,portMAX_DELAY);
        if(owned!=s_epoch) {
            free(text);text=s_pending;s_pending=NULL;owned=s_epoch;offset=0;request=false;body_logged=false;
            e.epoch=owned;e.gen=s_sound_gen;
        }
        bool active=s_active,abort=s_abort;
        bool streaming=s_stream_mode,finished=s_stream_finished;
        if(active && !text && s_text_count) {
            text=s_text_queue[s_text_head];s_text_queue[s_text_head]=NULL;
            s_text_head=(s_text_head+1)%STREAM_QUEUE;s_text_count--;s_text_bytes-=strlen(text);
        }
        uint64_t progress=s_text_progress;
        unsigned requested=s_stats.segments_requested;
        impo_arcs_playback_config_t config=s_config;
        xSemaphoreGive(s_lock);
        if(active && abort)goto failed;
        if(active && streaming && !text) {
            if(finished) {
                if(live(owned))gadget_sound_end(e.gen,NULL);
                xSemaphoreTake(s_lock,portMAX_DELAY);
                bool current=s_epoch==owned;unsigned segments=s_stats.segments_decoded;
                if(current){s_active=false;s_stats.active=false;}
                xSemaphoreGive(s_lock);
                if(current)LISA_LOGI(TAG,"speech decoded gen=%u segments=%u",(unsigned)e.gen,segments);
            } else if(plat_uptime_ms()-progress>45000)goto failed;
            vTaskDelay(pdMS_TO_TICKS(5));continue;
        }
        if(!active||!text){vTaskDelay(pdMS_TO_TICKS(5));continue;}
        if(!request) {
            /* Leave ample PCM room before prefetching another segment. */
            if((offset || (streaming && requested)) && gadget_sound_room()<GADGET_SOUND_RATE*24u){
                /* Complete mode otherwise waits for 25 s of prefill while we
                 * wait for 24 s of room in a 30 s ring: a segmented deadlock. */
                gadget_sound_release_buffer(e.gen);
                vTaskDelay(pdMS_TO_TICKS(5));continue;
            }
            size_t n=segment_len(text,offset,config.sentence_tts);
            char save=text[offset+n];text[offset+n]=0;
            cJSON *body=cJSON_CreateObject();if(body)cJSON_AddStringToObject(body,"text",text+offset);
            char *json=body?cJSON_PrintUnformatted(body):NULL;cJSON_Delete(body);text[offset+n]=save;
            if(!json)goto failed;
            xSemaphoreTake(s_lock,portMAX_DELAY);
            bool current=s_epoch==owned && s_active && !s_abort;
            uint32_t token=++s_token;
            if(current){s_net_done=false;s_head=s_tail=s_count=0;s_handle=-1;s_stats.segments_requested++;
                if(!s_stats.first_submit_ms)s_stats.first_submit_ms=plat_uptime_ms();}
            xSemaphoreGive(s_lock);
            if(!current){cJSON_free(json);continue;}
            e.samples=0;
            gadget_wav_init(&wav,GADGET_SOUND_RATE,emit,&e);
            int h=impo_link_stream_open_ctx("/tts","application/json","audio/wav",json,strlen(json),false,&sink,(void *)(uintptr_t)token);
            cJSON_free(json);
            xSemaphoreTake(s_lock,portMAX_DELAY);
            current=s_epoch==owned && s_active;
            if(current)s_handle=h;
            xSemaphoreGive(s_lock);
            if(!current){impo_link_stream_cancel(h);continue;}
            if(h<0)goto failed;
            offset+=n;request=true;deadline=(uint32_t)plat_uptime_ms();
        }
        xSemaphoreTake(s_lock,portMAX_DELAY);
        if(s_epoch!=owned){xSemaphoreGive(s_lock);continue;}
        size_t n=s_count<CHUNK?s_count:CHUNK;
        size_t first=INGRESS-s_tail;if(first>n)first=n;
        memcpy(s_chunk,s_ingress+s_tail,first);memcpy(s_chunk+first,s_ingress,n-first);
        s_tail=(s_tail+n)%INGRESS;s_count-=n;
        bool end=s_net_done && !s_count;abort=s_abort;
        uint64_t first_body=s_stats.first_body_ms;
        s_stats.worker_stack_free=(uint32_t)uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t);
        xSemaphoreGive(s_lock);
        if(abort)goto failed;
        if(n && !body_logged){body_logged=true;LISA_LOGI(TAG,"speech_timing gen=%u stage=first_byte mono_ms=%llu",(unsigned)e.gen,(unsigned long long)first_body);}
        if(n)deadline=(uint32_t)plat_uptime_ms();
        if(!n && !end && (uint32_t)(plat_uptime_ms()-deadline)>45000)goto failed;
        if(n && gadget_wav_feed(&wav,s_chunk,n)!=GADGET_WAV_OK)goto failed;
        if(end) {
            if(!wav.in_data || !e.samples || wav.carry_len || (wav.data_size && wav.data_size!=UINT32_MAX && wav.pcm_bytes<wav.data_size))goto failed;
            xSemaphoreTake(s_lock,portMAX_DELAY);
            if(s_epoch==owned){s_stats.segments_decoded++;s_handle=-1;}
            xSemaphoreGive(s_lock);
            if(!text[offset] && streaming) {
                free(text);text=NULL;offset=0;request=false;body_logged=false;
                continue; /* wait for append/finish, preserving this sound generation */
            }
            if(!text[offset]) {
                if(live(owned))gadget_sound_end(e.gen,NULL);
                xSemaphoreTake(s_lock,portMAX_DELAY);
                bool completed=s_epoch==owned;
                unsigned segments=s_stats.segments_decoded;
                if(completed){s_active=false;s_stats.active=false;}
                xSemaphoreGive(s_lock);
                if(completed)LISA_LOGI(TAG,"speech decoded gen=%u segments=%u",(unsigned)e.gen,segments);
                free(text);text=NULL;
            }
            request=false;
        } else if(!n) {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        continue;
failed:
        xSemaphoreTake(s_lock,portMAX_DELAY);
        int h=-1;bool current=s_epoch==owned;
        if(current){h=s_handle;s_handle=-1;s_active=false;s_stats.active=false;s_stats.failed=true;s_token++;}
        xSemaphoreGive(s_lock);
        if(current){impo_link_stream_cancel(h);gadget_sound_end(e.gen,s_error[0]?s_error:"TTS decode failed");}
        free(text);text=NULL;request=false;
    }
}
int gadget_speech_start(void) {
    if(s_lock)return 0;
    s_ingress=malloc(INGRESS);s_chunk=malloc(CHUNK);s_lock=xSemaphoreCreateMutex();
    if(!s_ingress||!s_chunk||!s_lock)return -1;
    return xTaskCreate(speech_task,"speech_decode",4096/sizeof(StackType_t),NULL,6,NULL)==pdPASS?0:-1;
}
int gadget_speech_configure(const impo_arcs_playback_config_t *c) {
    if(!c||c->prefill_ms<600||c->prefill_ms>2000)return -1;
    if(s_lock)xSemaphoreTake(s_lock,portMAX_DELAY);
    bool idle=!s_active && (!s_lock||gadget_sound_state()==GADGET_SOUND_IDLE||gadget_sound_state()==GADGET_SOUND_FAILED);
    if(idle){s_config=*c;s_learned_prefill=c->prefill_ms;s_clean=0;}
    if(s_lock)xSemaphoreGive(s_lock);
    return idle?0:-1;
}
static int speech_begin(const char *text,bool streaming,uint32_t *playback_id) {
    if(!s_lock||!text||!*text||strlen(text)>TEXT_MAX)return -1;
    char *copy=malloc(strlen(text)+1);if(!copy)return -1;strcpy(copy,text);
    xSemaphoreTake(s_lock,portMAX_DELAY);
    int old=s_handle;s_handle=-1;s_token++;s_epoch++;
    impo_link_stream_cancel(old);
    impo_arcs_playback_snapshot_t previous={0};gadget_sound_playback_snapshot(&previous);
    if(!s_active && gadget_sound_state()==GADGET_SOUND_IDLE && !s_stats.failed && !s_stats.cancelled && previous.generation==s_stats.generation && previous.played_samples) {
        if(previous.underruns){s_learned_prefill=previous.prefill_ms;s_clean=0;}
        else if(++s_clean>=3){s_clean=0;if(s_learned_prefill>s_config.prefill_ms)s_learned_prefill-=100;}
    }
    if(s_learned_prefill<s_config.prefill_ms)s_learned_prefill=s_config.prefill_ms;
    clear_text_locked();s_stream_mode=streaming;s_stream_finished=!streaming;
    s_text_progress=plat_uptime_ms();
    free(s_pending);s_pending=copy;s_head=s_tail=s_count=0;s_net_done=false;s_abort=false;s_error[0]=0;
    memset(&s_stats,0,sizeof(s_stats));s_stats.active=s_active=true;s_stats.request_ms=plat_uptime_ms();
    s_sound_gen=s_config.adaptive?gadget_sound_begin_adaptive("speech",s_learned_prefill):gadget_sound_begin_buffered("speech");
    s_stats.generation=s_sound_gen;
    if(playback_id)*playback_id=s_sound_gen;
    xSemaphoreGive(s_lock);return 0;
}
int gadget_speech_say(const char *text) { return speech_begin(text,false,NULL); }
int gadget_speech_say_tracked(const char *text,uint32_t *playback_id) { return speech_begin(text,false,playback_id); }
int gadget_speech_stream_begin(const char *text) { return speech_begin(text,true,NULL); }
int gadget_speech_stream_append(const char *text) {
    if(!s_lock||!text||!*text)return -1;
    size_t n=strlen(text);if(n>=TEXT_MAX)return -1;
    char *copy=malloc(n+1);if(!copy)return -1;memcpy(copy,text,n+1);
    xSemaphoreTake(s_lock,portMAX_DELAY);
    bool ok=s_active && s_stream_mode && !s_stream_finished && !s_abort &&
        s_text_count<STREAM_QUEUE && s_text_bytes+n<TEXT_MAX;
    if(ok){s_text_queue[(s_text_head+s_text_count)%STREAM_QUEUE]=copy;s_text_count++;
        s_text_bytes+=n;s_text_progress=plat_uptime_ms();}
    xSemaphoreGive(s_lock);if(!ok)free(copy);return ok?0:-1;
}
int gadget_speech_stream_finish(void) {
    if(!s_lock)return -1;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    bool ok=s_active && s_stream_mode && !s_abort;
    if(ok){s_stream_finished=true;s_text_progress=plat_uptime_ms();}
    xSemaphoreGive(s_lock);return ok?0:-1;
}
void gadget_speech_cancel(void) {
    if(!s_lock){gadget_sound_stop();return;}
    xSemaphoreTake(s_lock,portMAX_DELAY);
    save_sound_locked();
    impo_arcs_playback_snapshot_t sound={0};gadget_sound_playback_snapshot(&sound);
    gadget_sound_state_t state=gadget_sound_state();
    bool unfinished=s_active || (sound.generation==s_stats.generation &&
        (state==GADGET_SOUND_PLAYING || state==GADGET_SOUND_FETCHING));
    int old=s_handle;s_handle=-1;s_epoch++;s_token++;s_active=false;s_abort=true;s_stats.active=false;
    s_stats.cancelled|=unfinished;s_stats.queued_samples=0;s_stats.rebuffering=false;
    clear_text_locked();s_stream_mode=false;s_stream_finished=true;
    free(s_pending);s_pending=NULL;s_head=s_tail=s_count=0;
    gadget_sound_stop();xSemaphoreGive(s_lock);impo_link_stream_cancel(old);
}
/* Keep the last utterance's counters after stop invalidates the sound ring. */
static void save_sound_locked(void)
{
    impo_arcs_playback_snapshot_t sound={0};gadget_sound_playback_snapshot(&sound);
    if(sound.generation!=s_stats.generation)return;
    s_stats.queued_samples=sound.queued_samples;s_stats.played_samples=sound.played_samples;
    s_stats.underruns=sound.underruns;s_stats.underrun_ms=sound.underrun_ms;
    s_stats.prefill_ms=sound.prefill_ms;s_stats.first_write_ms=sound.first_write_ms;
    s_stats.last_write_ms=sound.last_write_ms;s_stats.rebuffering=sound.rebuffering;
}
void gadget_speech_snapshot(impo_arcs_playback_snapshot_t *out)
{
    if(!out)return;
    memset(out,0,sizeof(*out));if(!s_lock)return;
    xSemaphoreTake(s_lock,portMAX_DELAY);
    save_sound_locked();*out=s_stats;
    out->adaptive=s_config.adaptive;out->sentence_tts=s_config.sentence_tts;
    xSemaphoreGive(s_lock);
}
bool gadget_speech_started(void) {
    impo_arcs_playback_snapshot_t snapshot;gadget_speech_snapshot(&snapshot);return snapshot.played_samples>0;
}

/*
 * Voice turns, as in impo-gadget-sdk (impo_voice.c, impo_chat_session.cpp):
 * the trigger (the board's AUX button) starts listening; the gadget ends the
 * turn itself after a pause (gadget_voice_logic), uploads the speech as a WAV
 * voice note in POST /chat/stream, and speaks the agent's reply that arrives
 * on the long-lived POST /chat/subscribe stream (via /tts, gadget_speech).
 *
 * Tasks: the mic callback (audio driver) fills a stream buffer; the voice
 * task listens, uploads and speaks; the link task runs the stream sinks,
 * which hand replies to the voice task through a queue.
 */
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "stream_buffer.h"
#include "task.h"

#include "platform_arcs.h"
#include "impo_link.h"
#include "gadget_pcm.h"
#include "gadget_sound.h"
#include "gadget_speech.h"
#include "gadget_voice.h"
#include "gadget_voice_logic.h"

#define TAG "gadget_voice"
#include "lisa_log.h"

#define FRAME             320                 /* 20 ms at 16 kHz */
#define FRAME_MS          20
#define MIC_BUFFER_MS     1000                /* no network waits while the mic is running */
#define STAGE_BYTES       6144                /* PCM per upload chunk: 8192 base64 chars */
#define UPLOAD_WAIT_MS    120000
#define REPLY_WAIT_MS     120000
#define TURN_QUIET_MS     3000                /* after the last reply is spoken */
#define LINE_MAX          (16 * 1024)

static const char NOTE_HEAD[] =
    "{\"message\":\"\",\"output_modality\":\"text\",\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\","
    "\"filename\":\"voice_note.wav\",\"data_base64\":\"";
static const char NOTE_TAIL[] = "\"}]}";

/* A streaming recorder's header: 16 kHz mono 16-bit, sizes unknown. */
static const uint8_t WAV_HEAD[44] = {
    'R', 'I', 'F', 'F', 0xff, 0xff, 0xff, 0xff, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
    16, 0, 0, 0, 1, 0, 1, 0, 0x80, 0x3e, 0, 0, 0, 0x7d, 0, 0, 2, 0, 16, 0,
    'd', 'a', 't', 'a', 0xff, 0xff, 0xff, 0xff,
};

static TaskHandle_t s_task;
static StreamBufferHandle_t s_mic;
static QueueHandle_t s_replies;              /* char *, from the link task */
static _Atomic gadget_voice_state_t s_state = GADGET_VOICE_IDLE;
static _Atomic bool s_touch;
static _Atomic bool s_continuous, s_session, s_stop, s_wake, s_wakeup_available;
static bool s_followup;
static _Atomic bool s_interrupt;
static _Atomic uint32_t s_mic_dropped;
static _Atomic uint32_t s_turns, s_replies_spoken;
static _Atomic(char *) s_test_text;           /* loopback test: speak this into our own mic */

/* Published recording positions, request ownership and diagnostics are protected
 * by s_lock. Never hold it across a network wait or audio operation. The note
 * is append-only until the uploader has relinquished it. */
static SemaphoreHandle_t s_lock;
static impo_arcs_voice_config_t s_config = { false, 1200 };
static uint32_t s_tail_keep_ms; /* opt-in, batch only; never edit published overlap data */
static bool s_reply_incremental;
static impo_arcs_voice_snapshot_t s_stats;
static uint8_t *s_recording;
static char *s_encoded, *s_ack_buf;
static size_t s_published, s_uploaded, s_ack_len, s_reply_bytes;
static bool s_sealed, s_final_sending, s_heard, s_active, s_finished, s_upload_pending, s_upload_running;
static bool s_queued, s_note_done, s_acked;
static _Atomic bool s_note_failed;
static gadget_chat_ack_t s_ack;
static int s_note_status, s_note = -1;
static uint32_t s_epoch, s_session_epoch;
static _Atomic bool s_sub_open;
static bool s_sub_ready;
static gadget_lines_t s_lines;
static gadget_chat_t s_chat;

typedef struct {
    char *text;
    char parent[GADGET_CHAT_ID_MAX];
    uint32_t epoch, session_epoch;
    uint64_t received_ms;
} reply_t;

static void mark_locked(impo_arcs_voice_stage_t stage)
{
    uint32_t bit = 1u << stage;
    if (!(s_stats.valid_stages & bit)) {
        s_stats.stage_ms[stage] = plat_uptime_ms();
        s_stats.valid_stages |= bit;
    }
}
static bool live_locked(uint32_t epoch)
{
    return s_active && s_epoch == epoch && s_stats.session_epoch == s_session_epoch;
}
static void fail_locked(void)
{
    s_note_failed = true;
    s_stats.failed = true;
    s_stats.phase = IMPO_VOICE_FAILED;
}

/* ---- mic: no encoding, logging or networking in this callback ---- */
static void mic_cb(const int16_t *pcm, size_t n)
{
    size_t want = n * sizeof(int16_t);
    size_t sent = xStreamBufferSend(s_mic, pcm, want, 0);
    if (sent < want) s_mic_dropped += (uint32_t)(want - sent);
}

/* ---- upload callbacks: epoch remains meaningful after cancellation ---- */
static void note_status(void *ctx, int status)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (live_locked((uint32_t)(uintptr_t)ctx)) s_note_status = status;
    xSemaphoreGive(s_lock);
}
static void note_data(void *ctx, const unsigned char *d, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (live_locked((uint32_t)(uintptr_t)ctx)) {
        if (s_ack_len + len < 4096) {
            memcpy(s_ack_buf + s_ack_len, d, len);
            s_ack_len += len;
        } else fail_locked();
    }
    xSemaphoreGive(s_lock);
}
static void note_end(void *ctx, const char *error)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (live_locked((uint32_t)(uintptr_t)ctx)) {
        s_note_done = true;
        s_note = -1;
        s_ack_buf[s_ack_len] = 0;
        if (error || !s_sealed || !s_final_sending || s_note_status != 200 || s_note_failed ||
            !gadget_chat_parse_ack(s_ack_buf, &s_ack)) fail_locked();
        else {
            s_acked = true;
            mark_locked(IMPO_VOICE_SERVER_ACK);
            if (s_stats.phase == IMPO_VOICE_UPLOADING) s_stats.phase = IMPO_VOICE_WAITING;
        }
    }
    xSemaphoreGive(s_lock);
}
static const impo_link_stream_sink_ctx_t s_note_sink = { NULL, note_status, note_data, note_end };

/* ---- subscription: buffer bounded, parent-tagged replies before ACK ---- */
static void on_line(void *ctx, char *line)
{
    (void)ctx;
    reply_t reply = {0};
    uint32_t missing = s_chat.missing_parent, not_ready = s_chat.not_ready, duplicates = s_chat.duplicates;
    reply.text = gadget_chat_feed(&s_chat, line, reply.parent);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) {
        impo_arcs_reply_probe_observe(line, plat_uptime_ms(),
            s_acked ? s_ack.message_id : NULL, s_acked ? s_ack.reply_to_message_id : NULL, &s_stats.reply_probe);
        s_stats.subscription_lines++;
        s_stats.missing_parent += s_chat.missing_parent - missing;
        s_stats.text_not_ready += s_chat.not_ready - not_ready;
        s_stats.duplicate_replies += s_chat.duplicates - duplicates;
    }
    if (!reply.text) { xSemaphoreGive(s_lock); return; }
    if (s_active) s_stats.complete_replies++;
    bool accept = s_active && !s_interrupt && !s_note_failed && reply.parent[0] &&
        s_stats.session_epoch == s_session_epoch &&
        (!s_acked || gadget_chat_reply_is_ours(reply.parent, &s_ack));
    if (s_active && !accept) {
        if (s_acked && reply.parent[0] && !gadget_chat_reply_is_ours(reply.parent, &s_ack)) s_stats.rejected_parent++;
        else s_stats.rejected_state++;
    }
    reply.epoch = s_epoch;
    reply.session_epoch = s_session_epoch;
    reply.received_ms = plat_uptime_ms();
    size_t bytes = strlen(reply.text) + 1;
    if (accept && s_reply_incremental) {
        /* The append consumer owns this message. Never queue its final text a second time. */
        free(reply.text);xSemaphoreGive(s_lock);return;
    }
    if (accept && (bytes > LINE_MAX - s_reply_bytes || xQueueSend(s_replies, &reply, 0) != pdTRUE)) {
        fail_locked(); /* do not silently truncate an answer on queue exhaustion */
        accept = false;
    }
    if (accept) s_reply_bytes += bytes;
    xSemaphoreGive(s_lock);
    if (!accept) free(reply.text);
}
static void sub_begin(void)
{
    static char *buf;
    if (!buf) buf = malloc(LINE_MAX);
    gadget_lines_init(&s_lines, buf, buf ? LINE_MAX : 0, on_line, NULL);
    gadget_chat_init(&s_chat);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_session_epoch++;
    s_sub_ready = false;
    xSemaphoreGive(s_lock);
}
static void sub_status(int status)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_sub_ready = status == 200;
    xSemaphoreGive(s_lock);
    if (status != 200) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_active) fail_locked();
        xSemaphoreGive(s_lock);
    }
}
static void sub_data(const unsigned char *d, size_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) s_stats.subscription_bytes += (uint32_t)len;
    xSemaphoreGive(s_lock);
    uint32_t dropped = s_lines.dropped;
    if (s_lines.cap > 0) gadget_lines_feed(&s_lines, d, len);
    if (s_lines.overflow || s_lines.dropped != dropped) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_active) fail_locked();
        xSemaphoreGive(s_lock);
    }
}
static void sub_end(const char *error)
{
    (void)error;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_session_epoch++;
    s_sub_ready = false;
    if (s_active) fail_locked(); /* no replay/cursor contract: terminate this turn */
    s_sub_open = false;
    xSemaphoreGive(s_lock);
}
static const impo_link_stream_sink_t s_sub_sink = { sub_begin, sub_status, sub_data, sub_end };

static void free_replies(void)
{
    reply_t r;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    while (xQueueReceive(s_replies, &r, 0) == pdTRUE) free(r.text);
    s_reply_bytes = 0;
    xSemaphoreGive(s_lock);
}
static void end_turn(bool stop_sound)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active && !s_finished && !s_stats.failed) mark_locked(IMPO_VOICE_CANCELLED);
    s_active = false; /* callbacks and uploader lose ownership before local stop */
    s_upload_pending = false;
    int handle = s_note;
    s_note = -1;
    if (s_upload_running) s_stats.phase = IMPO_VOICE_CANCELLING;
    xSemaphoreGive(s_lock);
    if (stop_sound) gadget_speech_cancel();
    impo_link_stream_cancel(handle);
    /* The uploader may still own a source pointer; never reuse it early. The
     * link adapter checks cancellation every 20 ms while queueing. */
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool busy = s_upload_running;
        xSemaphoreGive(s_lock);
        if (!busy) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    free_replies();
    s_state = GADGET_VOICE_IDLE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_stats.phase = s_stats.failed ? IMPO_VOICE_FAILED : IMPO_VOICE_IDLE;
    xSemaphoreGive(s_lock);
}

/* Only this worker encodes/uploads. The capture task publishes complete
 * frames under a short mutex. Full chunks are divisible by 3; padding is
 * emitted exactly once, with the final JSON terminator. */
static void upload_turn(uint32_t epoch)
{
    uint64_t started = plat_uptime_ms();
    int handle = impo_link_stream_open_ctx("/chat/stream", "application/json", NULL,
        NULL, 0, true, &s_note_sink, (void *)(uintptr_t)epoch);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool live = live_locked(epoch) && !s_note_failed;
    if (live && handle >= 0 && !s_note_done) s_note = handle;
    if (handle < 0 && live) fail_locked();
    xSemaphoreGive(s_lock);
    if (!live || handle < 0) { impo_link_stream_cancel(handle); return; }
    if (impo_link_stream_send(handle, NOTE_HEAD, strlen(NOTE_HEAD), false) != 0) {
        impo_link_stream_cancel(handle);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (live_locked(epoch)) { s_note = -1; fail_locked(); }
        xSemaphoreGive(s_lock);
        return;
    }
    size_t off = 0;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        live = live_locked(epoch) && !s_note_failed && !s_interrupt && !s_stop && !s_touch;
        size_t available = s_published - off;
        bool sealed = s_sealed;
        xSemaphoreGive(s_lock);
        if (!live || plat_uptime_ms() - started >= UPLOAD_WAIT_MS) break;
        if (!sealed && available < STAGE_BYTES) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t n = available < STAGE_BYTES ? available : STAGE_BYTES;
        bool last = sealed && n == available;
        size_t e = gadget_base64(s_recording + off, n, s_encoded);
        if (last) {
            memcpy(s_encoded + e, NOTE_TAIL, sizeof(NOTE_TAIL)-1);
            e += sizeof(NOTE_TAIL)-1;
        }
        if (last) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_final_sending = true;
            xSemaphoreGive(s_lock);
        }
        if (impo_link_stream_send(handle, s_encoded, e, last) != 0) break;
        off += n;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (live_locked(epoch)) {
            s_uploaded = off;
            s_stats.queued_bytes = (uint32_t)off;
            if (last) {
                s_queued = true;
                mark_locked(IMPO_VOICE_UPLOAD_QUEUED);
            }
        }
        xSemaphoreGive(s_lock);
        if (last) return; /* retain handle until ACK or explicit cancellation */
    }
    impo_link_stream_cancel(handle);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (live_locked(epoch)) {
        s_note = -1;
        if (s_stop || s_touch || s_interrupt) mark_locked(IMPO_VOICE_CANCELLED);
        else fail_locked();
    }
    xSemaphoreGive(s_lock);
}
static void upload_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool run = s_upload_pending && s_active;
        uint32_t epoch = s_epoch;
        if (run) {
            s_upload_pending = false;
            s_upload_running = true;
            mark_locked(IMPO_VOICE_UPLOAD_START);
        }
        xSemaphoreGive(s_lock);
        if (run) {
            upload_turn(epoch);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_stats.upload_stack_free_bytes = (uint32_t)uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
            s_upload_running = false;
            xSemaphoreGive(s_lock);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void wait_sound_done(uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 20) {
        gadget_sound_state_t st = gadget_sound_state();
        if (st != GADGET_SOUND_PLAYING && st != GADGET_SOUND_FETCHING) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* A complete bounded recording is retained even when the network falls behind. */
static bool listen(const char *test_text)
{
    const size_t capacity = sizeof(WAV_HEAD) + GADGET_SOUND_RATE * 2u * GADGET_VAD_MAX_MS / 1000u;
    if (!s_recording) s_recording = malloc(capacity);
    if (!s_encoded) s_encoded = malloc(STAGE_BYTES / 3 * 4 + sizeof(NOTE_TAIL) + 4);
    if (!s_ack_buf) s_ack_buf = malloc(4096);
    if (!s_recording || !s_encoded || !s_ack_buf || impo_link_state() != IMPO_LINK_ONLINE) {
        gadget_sound_beep_down();
        return false;
    }
    size_t recorded = sizeof(WAV_HEAD);
    memcpy(s_recording, WAV_HEAD, sizeof(WAV_HEAD));
    if (test_text == NULL) {
        gadget_sound_beep();
        wait_sound_done(1000);
        vTaskDelay(pdMS_TO_TICKS(150));
    } else {
        gadget_speech_say(test_text);
        for (int i = 0; i < 1200 && gadget_sound_state() != GADGET_SOUND_PLAYING; i++) {
            if (gadget_sound_state() == GADGET_SOUND_FAILED) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        if (gadget_sound_state() != GADGET_SOUND_PLAYING) {
            LISA_LOGW(TAG, "self-test speech did not become ready; recording skipped");
            end_turn(true);
            return false;
        }
    }
    xStreamBufferReset(s_mic);
    s_mic_dropped = 0;
    s_touch = false;
    s_state = GADGET_VOICE_LISTENING;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t boot_id = s_stats.boot_id;
    memset(&s_stats, 0, sizeof(s_stats));
    impo_arcs_reply_probe_reset();
    s_stats.reply_incremental=s_reply_incremental;
    s_stats.boot_id = boot_id;
    s_stats.turn_epoch = ++s_epoch;
    s_stats.session_epoch = s_session_epoch;
    s_stats.upload_overlap = s_config.upload_overlap;
    s_stats.tail_keep_ms = s_tail_keep_ms;
    s_stats.phase = IMPO_VOICE_LISTENING;
    s_active = true;
    s_finished = false;
    s_published = recorded;
    s_uploaded = s_ack_len = 0;
    s_sealed = s_final_sending = s_heard = s_queued = s_acked = s_note_done = s_note_failed = false;
    s_note_status = 0;
    memset(&s_ack, 0, sizeof(s_ack));
    xSemaphoreGive(s_lock);
    if (plat_audio_mic_start(mic_cb) != 0) {
        end_turn(true);
        return false;
    }
    LISA_LOGI(TAG, "listening");
    s_turns++;

    gadget_vad_t vad;
    gadget_vad_init_pause(&vad, s_config.endpoint_pause_ms);
    gadget_vad_result_t vr = GADGET_VAD_LISTENING;
    int16_t frame[FRAME];
    size_t have = 0;
    uint64_t wall0 = plat_uptime_ms();
    const char *why = NULL;
    while (vr == GADGET_VAD_LISTENING) {
        have += xStreamBufferReceive(s_mic, (uint8_t *)frame + have, sizeof(frame) - have, pdMS_TO_TICKS(200));
        if (s_touch || s_stop || s_interrupt || s_note_failed) {
            why = "touched";
            break;
        }
        if (have < sizeof(frame)) {
            if (plat_uptime_ms() - wall0 >= GADGET_VAD_MAX_MS + 2000u) {
                why = "mic timeout";
                break;
            }
            continue;
        }
        have = 0;
        vr = gadget_vad_frame(&vad, gadget_pcm_rms(frame, FRAME), FRAME_MS);
        if (recorded + sizeof(frame) > capacity) {
            why = "record limit";
            break;
        }
        memcpy(s_recording + recorded, frame, sizeof(frame));
        recorded += sizeof(frame);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_published = recorded;
        if (vad.heard && !s_heard) {
            s_heard = true;
            if (s_config.upload_overlap) s_upload_pending = true;
        }
        if (vad.heard && vad.quiet_ms == 0) {
            s_stats.stage_ms[IMPO_VOICE_LAST_VOICE] = wall0 + vad.t_ms;
            s_stats.valid_stages |= 1u << IMPO_VOICE_LAST_VOICE;
        }
        xSemaphoreGive(s_lock);
    }
    plat_audio_mic_stop();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    mark_locked(IMPO_VOICE_CAPTURE_END);
    s_stats.pcm_bytes = (uint32_t)(recorded - sizeof(WAV_HEAD));
    s_stats.captured_pcm_bytes = s_stats.pcm_bytes;
    s_stats.mic_dropped_bytes = s_mic_dropped;
    s_stats.capture_end_backlog_bytes = (uint32_t)(recorded - s_uploaded);
    xSemaphoreGive(s_lock);
    s_touch = false;
    if (why == NULL) {
        why = vr == GADGET_VAD_PAUSE ? "pause" : vr == GADGET_VAD_NO_SPEECH ? "no speech" : "max length";
    }
    LISA_LOGI(TAG, "listened %u ms in %u ms (floor %u, threshold %u), ended by %s; mic dropped %u bytes",
              (unsigned)vad.t_ms, (unsigned)(plat_uptime_ms() - wall0), (unsigned)vad.floor_min,
              (unsigned)vad.threshold, why, (unsigned)s_mic_dropped);
    if (s_stop || s_interrupt || s_note_failed || strcmp(why, "touched") == 0 || !vad.heard || s_mic_dropped != 0 || strcmp(why, "mic timeout") == 0) {
        if (s_mic_dropped || strcmp(why, "mic timeout") == 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            fail_locked();
            xSemaphoreGive(s_lock);
        }
        end_turn(test_text != NULL);
        gadget_sound_beep_down();
        return false;
    }
    if (test_text == NULL) {
        gadget_sound_beep_down();
    } else {
        wait_sound_done(15000);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_config.upload_overlap) {
        /* Only a normal silence endpoint is trimmable. Keep all pre-roll,
         * internal pauses and the configured margin after the last loud frame.
         * No uploader owns the buffer before batch seals it below. */
        if (vr == GADGET_VAD_PAUSE && s_tail_keep_ms && vad.quiet_ms > s_tail_keep_ms) {
            size_t trim = (size_t)(vad.quiet_ms - s_tail_keep_ms) * GADGET_SOUND_RATE / 1000u * sizeof(int16_t);
            if (trim < recorded - sizeof(WAV_HEAD)) recorded -= trim;
        }
        s_published = recorded;
        s_stats.captured_pcm_bytes = s_stats.pcm_bytes;
        s_stats.pcm_bytes = (uint32_t)(recorded - sizeof(WAV_HEAD));
        s_stats.trimmed_pcm_bytes = s_stats.captured_pcm_bytes - s_stats.pcm_bytes;
        s_stats.capture_end_backlog_bytes = (uint32_t)(recorded - s_uploaded);
        uint32_t pcm_size = (uint32_t)(recorded - sizeof(WAV_HEAD));
        for (unsigned i = 0; i < 4; i++) {
            s_recording[4+i] = (uint8_t)((pcm_size+36u) >> (8u*i));
            s_recording[40+i] = (uint8_t)(pcm_size >> (8u*i));
        }
        s_upload_pending = true;
    }
    s_sealed = true;
    s_stats.phase = IMPO_VOICE_UPLOADING;
    xSemaphoreGive(s_lock);
    s_state = GADGET_VOICE_THINKING;
    uint64_t upload0 = plat_uptime_ms();
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool queued = s_queued, failed = s_note_failed;
        xSemaphoreGive(s_lock);
        if (queued) return true;
        if (failed || s_touch || s_stop || s_interrupt || plat_uptime_ms()-upload0 >= UPLOAD_WAIT_MS) {
            end_turn(true);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* Speaks replies in order until a quiet spell; a touch ends it early. */
static bool incremental_failed(void)
{
    xSemaphoreTake(s_lock,portMAX_DELAY);fail_locked();xSemaphoreGive(s_lock);
    gadget_speech_cancel();return false;
}
static bool await_replies(void)
{
    s_state = GADGET_VOICE_THINKING;
    uint32_t waited = 0, quiet = 0;
    bool spoke = false, completed = false;
    char *current = NULL;      /* the reply being spoken, kept for one retry */
    bool retried = false;
    bool stream_open = false;
    for (;;) {
        if (s_touch || s_stop || s_interrupt || s_note_failed) {
            free(current);
            return false;   /* caller handles cancellation */
        }
        gadget_sound_state_t st = gadget_sound_state();
        bool busy = st == GADGET_SOUND_FETCHING || st == GADGET_SOUND_PLAYING;
        if(s_reply_incremental && st==GADGET_SOUND_FAILED && spoke) {
            return incremental_failed(); /* no partial answer replay */
        }
        /* The link dropped while fetching the speech (a router reset): say it again once it is back. */
        if (current != NULL && st == GADGET_SOUND_FAILED && !retried && !gadget_speech_started() && impo_link_state() == IMPO_LINK_ONLINE) {
            LISA_LOGW(TAG, "speech failed (%s); saying the reply again", gadget_sound_error());
            retried = true;
            gadget_speech_say(current);
            busy = true;
        }
        if(s_reply_incremental) {
            char *segment=NULL;bool last=false;int take=0;
            xSemaphoreTake(s_lock,portMAX_DELAY);
            if(s_active && s_acked && (stream_open || !busy)) {
                impo_arcs_reply_probe_refresh(s_ack.message_id,s_ack.reply_to_message_id,&s_stats.reply_probe);
                take=impo_arcs_reply_probe_take(s_ack.message_id,s_ack.reply_to_message_id,&segment,&last,plat_uptime_ms());
                if(take<0){s_stats.reply_mismatches++;fail_locked();}
                if(s_stats.reply_probe.final_ms && !(s_stats.valid_stages&(1u<<IMPO_VOICE_MESSAGE_DONE))) {
                    s_stats.stage_ms[IMPO_VOICE_MESSAGE_DONE]=s_stats.reply_probe.final_ms;
                    s_stats.valid_stages|=1u<<IMPO_VOICE_MESSAGE_DONE;
                }
                if(segment){mark_locked(IMPO_VOICE_TTS_REQUEST);s_stats.reply_segments++;}
            }
            xSemaphoreGive(s_lock);
            if(take<0)return incremental_failed();
            if(segment) {
                int rc=stream_open?gadget_speech_stream_append(segment):gadget_speech_stream_begin(segment);
                free(segment);
                if(rc)return incremental_failed();
                if(!stream_open){s_replies_spoken++;spoke=true;s_state=GADGET_VOICE_SPEAKING;}
                stream_open=true;busy=true;
            }
            if(last && stream_open) {
                if(gadget_speech_stream_finish())return incremental_failed();
                stream_open=false;busy=true;
            }
        }
        char *text = NULL;
        reply_t reply;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool acked = s_acked;
        if (s_active && spoke) s_stats.phase = busy ?
            (st == GADGET_SOUND_PLAYING ? IMPO_VOICE_PLAYING : IMPO_VOICE_PREPARING) : IMPO_VOICE_WAITING;
        if (!s_reply_incremental && acked && !busy && xQueueReceive(s_replies, &reply, 0) == pdTRUE) {
            s_reply_bytes -= strlen(reply.text) + 1;
            if (live_locked(reply.epoch) && reply.session_epoch == s_session_epoch &&
                reply.parent[0] && gadget_chat_reply_is_ours(reply.parent, &s_ack)) {
                text = reply.text;
                if (!(s_stats.valid_stages & (1u << IMPO_VOICE_MESSAGE_DONE))) {
                    s_stats.stage_ms[IMPO_VOICE_MESSAGE_DONE] = reply.received_ms;
                    s_stats.valid_stages |= 1u << IMPO_VOICE_MESSAGE_DONE;
                }
                mark_locked(IMPO_VOICE_TTS_REQUEST);
                s_stats.phase = IMPO_VOICE_PREPARING;
            } else free(reply.text);
        }
        xSemaphoreGive(s_lock);
        if (text != NULL) {
            if (gadget_speech_say(text) != 0) {
                free(text); free(current);
                s_state = GADGET_VOICE_IDLE;
                return false;
            }
            free(current);
            current = text;
            retried = false;
            s_state = GADGET_VOICE_SPEAKING;
            s_replies_spoken++;
            spoke = true;
            busy = true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
        quiet = busy ? 0 : quiet + 100;
        if (spoke && quiet >= TURN_QUIET_MS && uxQueueMessagesWaiting(s_replies) == 0) {
            completed = st != GADGET_SOUND_FAILED && impo_link_state() == IMPO_LINK_ONLINE;
            break;
        }
        if (!spoke && s_note_failed) {
            LISA_LOGW(TAG, "Impo did not take the voice note");
            gadget_sound_beep_down();
            break;
        }
        if (!spoke && waited >= REPLY_WAIT_MS) {
            LISA_LOGW(TAG, "no reply from Impo");
            gadget_sound_beep_down();
            break;
        }
        if (spoke && waited >= REPLY_WAIT_MS * 2) {
            break;   /* a failed retry must not hold the turn forever */
        }
    }
    free(current);
    s_state = GADGET_VOICE_IDLE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_finished = completed;
    if (!completed && !s_stop && !s_touch && !s_interrupt) fail_locked();
    xSemaphoreGive(s_lock);
    return completed;
}

static void run_requested_turn(void)
{
    char *test = atomic_exchange(&s_test_text, NULL);
    s_touch = s_wake = false;
    bool interrupted = s_interrupt;
    s_interrupt = false;
    bool followup = s_followup;
    s_followup = false;
    s_session = test == NULL && s_continuous;
    end_turn(true);
    if (followup || interrupted) vTaskDelay(pdMS_TO_TICKS(300)); /* queued DAC / speaker tail */
    bool complete = !s_stop && listen(test) && await_replies();
    impo_arcs_voice_snapshot_t stats;
    gadget_voice_snapshot(&stats);
    LISA_LOGI(TAG, "voice_turn boot=%08x epoch=%u session=%u overlap=%u valid=%x pcm=%u queued=%u backlog=%u dropped=%u failed=%u capture=%llu upload=%llu ack=%llu text=%llu tts=%llu",
        (unsigned)stats.boot_id, (unsigned)stats.turn_epoch, (unsigned)stats.session_epoch,
        (unsigned)stats.upload_overlap, (unsigned)stats.valid_stages, (unsigned)stats.pcm_bytes,
        (unsigned)stats.queued_bytes, (unsigned)stats.capture_end_backlog_bytes,
        (unsigned)stats.mic_dropped_bytes, (unsigned)(stats.failed || !complete),
        (unsigned long long)stats.stage_ms[IMPO_VOICE_CAPTURE_END],
        (unsigned long long)stats.stage_ms[IMPO_VOICE_UPLOAD_QUEUED],
        (unsigned long long)stats.stage_ms[IMPO_VOICE_SERVER_ACK],
        (unsigned long long)stats.stage_ms[IMPO_VOICE_MESSAGE_DONE],
        (unsigned long long)stats.stage_ms[IMPO_VOICE_TTS_REQUEST]);
    /* Emit the same snapshot before the automatic next capture resets it. */
    LISA_LOGI(TAG, "voice_sub_turn epoch=%u ready=%u bytes=%u lines=%u complete=%u",
        (unsigned)stats.turn_epoch, (unsigned)stats.subscription_ready,
        (unsigned)stats.subscription_bytes, (unsigned)stats.subscription_lines, (unsigned)stats.complete_replies);
    LISA_LOGI(TAG, "voice_filter_turn epoch=%u missing=%u not_ready=%u duplicate=%u parent=%u state=%u",
        (unsigned)stats.turn_epoch, (unsigned)stats.missing_parent, (unsigned)stats.text_not_ready,
        (unsigned)stats.duplicate_replies, (unsigned)stats.rejected_parent, (unsigned)stats.rejected_state);
    LISA_LOGI(TAG,"voice_reply_mode epoch=%u incremental=%u segments=%u mismatches=%u",
        (unsigned)stats.turn_epoch,stats.reply_incremental,(unsigned)stats.reply_segments,(unsigned)stats.reply_mismatches);
    const impo_arcs_reply_probe_snapshot_t *p = &stats.reply_probe;
    LISA_LOGI(TAG, "voice_delta epoch=%u start=%u append=%u done=%u full=%u other=%u",
        (unsigned)stats.turn_epoch, (unsigned)p->starts, (unsigned)p->appends,
        (unsigned)p->dones, (unsigned)p->fulls, (unsigned)p->other_deltas);
    LISA_LOGI(TAG, "voice_delta_time epoch=%u first=%llu sentence=%llu final=%llu",
        (unsigned)stats.turn_epoch, (unsigned long long)p->first_append_ms,
        (unsigned long long)p->first_sentence_ms, (unsigned long long)p->final_ms);
    LISA_LOGI(TAG, "voice_delta_match epoch=%u bytes=%u sentence=%u prefix=%u equal=%u errors=%u",
        (unsigned)stats.turn_epoch, (unsigned)p->append_bytes, (unsigned)p->sentence_bytes,
        p->final_prefix_matches, p->final_equals_appends, (unsigned)p->errors);
    LISA_LOGI(TAG, "voice_capture_turn epoch=%u last_voice=%llu",
        (unsigned)stats.turn_epoch, (unsigned long long)stats.stage_ms[IMPO_VOICE_LAST_VOICE]);
    LISA_LOGI(TAG, "voice_tail epoch=%u keep_ms=%u captured=%u trimmed=%u",
        (unsigned)stats.turn_epoch, (unsigned)stats.tail_keep_ms,
        (unsigned)stats.captured_pcm_bytes, (unsigned)stats.trimmed_pcm_bytes);
    s_followup = test == NULL && s_session && complete && !s_stop && !s_interrupt;
    if (!s_followup) {
        end_turn(true);
        s_session = false;
        /* A click while in a continuous session exits, never starts another turn. */
        if (s_stop) s_touch = false;
        s_stop = false;
    }
    free(test);
}

static void voice_task(void *arg)
{
    (void)arg;
    uint32_t sub_retry_ms = 0;
    for (;;) {
        /* Keep the reply subscription open while online. */
        if (!s_sub_open && impo_link_state() == IMPO_LINK_ONLINE && sub_retry_ms == 0) {
            s_sub_open = impo_link_stream_open("/chat/subscribe", "application/json", "application/x-ndjson", "{}",
                                               2, false, &s_sub_sink) >= 0;
            sub_retry_ms = 5000;
        }
        if (s_stop) {
            end_turn(true);
            s_session = s_followup = s_wake = s_touch = s_stop = s_interrupt = false;
        }
        if (s_touch || s_wake || s_interrupt || s_followup || s_test_text != NULL) {
            run_requested_turn();
            continue;
        }
        /* Plain sleep: the mic stream buffer uses this task's notification. */
        vTaskDelay(pdMS_TO_TICKS(50));
        sub_retry_ms = sub_retry_ms > 50 ? sub_retry_ms - 50 : 0;
    }
}

/* ---- public ---- */

void gadget_voice_trigger(void)
{
    if (s_session) s_stop = true;
    s_touch = true;
}
bool gadget_voice_interrupt(void)
{
    if (impo_link_state() != IMPO_LINK_ONLINE || s_state == GADGET_VOICE_LISTENING || s_stop) return false;
    s_interrupt = true;
    gadget_sound_stop(); /* Stop locally now; the voice task cancels TTS and starts a fresh turn. */
    return true;
}
void gadget_voice_set_continuous(bool enabled) { s_continuous = enabled; }
bool gadget_voice_continuous_active(void) { return s_session; }
void gadget_voice_set_wakeup_available(bool available) { s_wakeup_available = available; }
bool gadget_voice_wakeup_available(void) { return s_wakeup_available; }
void gadget_voice_wake(void)
{
    if (s_state == GADGET_VOICE_IDLE && !s_session && !s_test_text) s_wake = true;
}

int gadget_voice_test(const char *text)
{
    if (s_state != GADGET_VOICE_IDLE || s_session || s_test_text != NULL) {
        return -1;
    }
    char *copy = strdup(text);
    char *expected = NULL;
    if (!copy || !atomic_compare_exchange_strong(&s_test_text, &expected, copy)) {
        free(copy);
        return -1;
    }
    return 0;
}

gadget_voice_state_t gadget_voice_state(void)
{
    return s_state;
}

void gadget_voice_counts(uint32_t *turns, uint32_t *replies)
{
    *turns = s_turns;
    *replies = s_replies_spoken;
}

int gadget_voice_start(void)
{
    s_mic = xStreamBufferCreate(GADGET_SOUND_RATE * 2 * MIC_BUFFER_MS / 1000, sizeof(int16_t) * FRAME);
    s_replies = xQueueCreate(4, sizeof(reply_t));
    s_lock = xSemaphoreCreateMutex();
    plat_random(&s_stats.boot_id, sizeof(s_stats.boot_id));
    if (s_mic == NULL || s_replies == NULL || s_lock == NULL) {
        LISA_LOGE(TAG, "no memory for the voice buffers");
        return -1;
    }
    if (xTaskCreate(upload_task, "voice_upload", 4096 / sizeof(StackType_t), NULL, 2, NULL) != pdPASS) return -1;
    if (xTaskCreate(voice_task, "gadget_voice", 8192 / sizeof(StackType_t), NULL, 3, &s_task) != pdPASS) {
        return -1;
    }
    LISA_LOGI(TAG, "voice ready: touch to talk");
    return 0;
}

int gadget_voice_configure(const impo_arcs_voice_config_t *config)
{
    if (!config || config->endpoint_pause_ms < 600 || config->endpoint_pause_ms > 2000) return -1;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_state != GADGET_VOICE_IDLE || s_active || s_upload_running || s_upload_pending || s_session;
    busy |= config->upload_overlap && s_tail_keep_ms != 0;
    if (!busy) s_config = *config;
    if (s_lock) xSemaphoreGive(s_lock);
    return busy ? -1 : 0;
}
int gadget_voice_tail_configure(uint32_t keep_ms)
{
    if (keep_ms && (keep_ms < 200 || keep_ms > 1000)) return -1;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_state != GADGET_VOICE_IDLE || s_active || s_upload_running || s_upload_pending || s_session;
    busy |= keep_ms && s_config.upload_overlap;
    if (!busy) s_tail_keep_ms = keep_ms;
    if (s_lock) xSemaphoreGive(s_lock);
    return busy ? -1 : 0;
}
int gadget_voice_reply_configure(bool incremental)
{
    if(s_lock)xSemaphoreTake(s_lock,portMAX_DELAY);
    bool busy=s_state!=GADGET_VOICE_IDLE || s_active || s_session || s_upload_running || s_upload_pending;
    if(!busy){s_reply_incremental=incremental;s_stats.reply_incremental=incremental;}
    if(s_lock)xSemaphoreGive(s_lock);
    return busy?-1:0;
}
void gadget_voice_snapshot(impo_arcs_voice_snapshot_t *out)
{
    if (!out) return;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_stats;
    out->subscription_ready = s_sub_ready;
    if (s_active && s_stats.phase == IMPO_VOICE_PREPARING && gadget_sound_state() == GADGET_SOUND_PLAYING)
        out->phase = IMPO_VOICE_PLAYING;
    if (s_lock) xSemaphoreGive(s_lock);
}

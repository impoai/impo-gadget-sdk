/* Voice turns: trigger, listen until a pause, send to Impo, speak the reply. */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "impo_arcs_voice.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GADGET_VOICE_IDLE,
    GADGET_VOICE_LISTENING,
    GADGET_VOICE_THINKING,    /* sent, waiting for the agent */
    GADGET_VOICE_SPEAKING,
} gadget_voice_state_t;

int gadget_voice_start(void);
int gadget_voice_reply_configure(bool incremental);
int gadget_voice_tail_configure(uint32_t keep_ms);
int gadget_voice_configure(const impo_arcs_voice_config_t *config);
void gadget_voice_snapshot(impo_arcs_voice_snapshot_t *out);
/* Idle: start listening. Listening: stop now. Replying: interrupt and listen again. Any task. */
void gadget_voice_trigger(void);
/* Board opt-in. A successful answer starts another turn; silence or a click exits. */
void gadget_voice_set_continuous(bool enabled);
bool gadget_voice_continuous_active(void);
void gadget_voice_wake(void);
/* Task context: stop the old reply and schedule fresh capture, never a click-to-exit. */
bool gadget_voice_interrupt(void);
void gadget_voice_set_wakeup_available(bool available);
bool gadget_voice_wakeup_available(void);
gadget_voice_state_t gadget_voice_state(void);

/* Self-test: one turn in which the gadget speaks `text` (via /tts) into its own microphone. */
int gadget_voice_test(const char *text);
void gadget_voice_counts(uint32_t *turns, uint32_t *replies_spoken);

#ifdef __cplusplus
}
#endif

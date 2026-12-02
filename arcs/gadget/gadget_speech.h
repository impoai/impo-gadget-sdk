#pragma once
#include <stdbool.h>
#include "impo_arcs_playback.h"
#ifdef __cplusplus
extern "C" {
#endif
int gadget_speech_start(void);
int gadget_speech_configure(const impo_arcs_playback_config_t *config);
void gadget_speech_snapshot(impo_arcs_playback_snapshot_t *out);
bool gadget_speech_started(void);
int gadget_speech_say(const char *text);
int gadget_speech_say_tracked(const char *text, uint32_t *playback_id);
int gadget_speech_stream_begin(const char *first);
int gadget_speech_stream_append(const char *text);
int gadget_speech_stream_finish(void);
void gadget_speech_cancel(void);
#ifdef __cplusplus
}
#endif

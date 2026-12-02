#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
: "${ARCS_BASE:?Set ARCS_BASE to the ListenAI ARCS SDK 0.1.6 directory}"
output=$(mktemp -d)
trap 'rm -rf "$output"' EXIT
J=$ARCS_BASE/modules/cjson
G=gadget
"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
  -pthread -Icomponents/impo_arcs_mini/include -Itests/mini2/voice_stubs -I"$J" -Itests/mini2/audio_stubs -I"$G" -Ilink \
  tests/mini2/test_voice_capture.c components/impo_arcs_mini/src/impo_arcs_reply_probe.c "$G/gadget_voice_logic.c" "$G/gadget_pcm.c" "$J/cJSON.c" -lm -o "$output/voice"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$J" -I"$G" \
  tests/mini2/test_voice_reply_association.c "$G/gadget_voice_logic.c" "$J/cJSON.c" -lm -o "$output/association"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$J" -Icomponents/impo_arcs_mini/include \
  tests/mini2/test_reply_probe.c components/impo_arcs_mini/src/impo_arcs_reply_probe.c "$J/cJSON.c" -lm -o "$output/reply-probe"
"$output/reply-probe"
"$output/association"
"$output/voice"
"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -pthread -Wall -Wextra -Werror \
  -Itests/mini2/voice_stubs -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs -Itests/mini2/cloud_stubs -Ilink \
  tests/mini2/test_link_streams.c -o "$output/streams"
"$output/streams"
B=boards/arcs_mini2/gadget
M=$ARCS_BASE/soc/arcs/hal/chip/arcs/mbedtls/mbedtls-2.28.9
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Itests/mini2 -DMBEDTLS_CONFIG_FILE='"host_sha256_config.h"' -I"$J" -Icomponents/impo_arcs_mini/include -I"$M/include" \
  tests/mini2/test_wake_resources.c components/impo_arcs_mini/src/impo_arcs_wake_resources.c "$J/cJSON.c" "$M/library/sha256.c" \
  "$M/library/platform_util.c" -lm -o "$output/wake"
if [ -n "${WAKE_FLASH_BACKUP:-}" ]; then
    "$output/wake" "$WAKE_FLASH_BACKUP"
else
    "$output/wake"
fi
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs \
  tests/mini2/test_mic_ownership.c -o "$output/mic"
"$output/mic"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -DCONFIG_LISA_AUDIO_RECORD_INDIVIDUAL_GAIN \
  -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs tests/mini2/test_mic_ownership.c -o "$output/mic-reference"
"$output/mic-reference"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include -I"$B" -I"$G" \
  tests/mini2/test_wake_policy.c -o "$output/wake-policy"
"$output/wake-policy"
"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -pthread -Wall -Wextra -Werror -I"$J" -Icomponents/impo_arcs_mini/include -Itests/mini2/voice_stubs -Itests/mini2/audio_stubs -I"$G" \
  -Ilink tests/mini2/test_playback_pipeline.c "$G/gadget_sound.c" "$G/gadget_pcm.c" components/impo_arcs_mini/src/impo_arcs_receipt.c \
  "$J/cJSON.c" -lm -o "$output/playback"
"$output/playback"

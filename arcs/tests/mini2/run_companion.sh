#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
: "${ARCS_BASE:?Set ARCS_BASE for the real cJSON implementation}"
output=$(mktemp -d)
trap 'rm -rf "$output"' EXIT
J=$ARCS_BASE/modules/cjson
B=boards/arcs_mini2/gadget
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include tests/mini2/test_receipt.c components/impo_arcs_mini/src/impo_arcs_receipt.c -o "$output/receipt"
"$output/receipt"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$J" -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs -Igadget -Ilink -I"$B" -Iproducts/yunbao \
 -I../esp32/components/impo -DIMPO_PIXEL_DYNAMIC_BUFFERS=1 \
 tests/mini2/test_companion.c components/impo_arcs_mini/src/impo_arcs_companion.c components/impo_arcs_mini/src/impo_arcs_receipt.c "$B/yunbao_screen_ui.c" components/impo_arcs_mini/src/impo_arcs_avatar.c ../esp32/avatar/impo_pixel.c "$J/cJSON.c" -lm -o "$output/companion"
"$output/companion"

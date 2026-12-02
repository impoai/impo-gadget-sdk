#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
output=$(mktemp -d)
trap 'rm -rf "$output"' EXIT
board=boards/arcs_mini2/gadget
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$board" tests/mini2/test_yunbao_button.c "$board/yunbao_button.c" -o "$output/button"
"$output/button"
for profile in products/yunbao.json products/arcs-mini2.json products/arcs-mini2-xiaoling.json products/arcs-mini2-playback.json; do
 python3 tools/product.py --product "$profile" --output "products/$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["id"])' "$profile")"
done
python3 tests/mini2/test_ws_coalescing.py
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Itests/mini2/crash_stubs -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs \
  tests/mini2/test_crash_record.c -o "$output/crash"
"$output/crash"
gadget=gadget
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs -I"$gadget" -I"$board" -Iproducts/yunbao \
  -I../esp32/components/impo -DIMPO_PIXEL_DYNAMIC_BUFFERS=1 \
  tests/mini2/test_yunbao_screen.c "$board/yunbao_screen_ui.c" components/impo_arcs_mini/src/impo_arcs_avatar.c \
  ../esp32/avatar/impo_pixel.c -lm -o "$output/screen"
"$output/screen"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include -I../esp32/components/impo \
  -DIMPO_PIXEL_DYNAMIC_BUFFERS=1 -Dmalloc=avatar_alloc tests/mini2/test_avatar.c \
  components/impo_arcs_mini/src/impo_arcs_avatar.c ../esp32/avatar/impo_pixel.c -lm -o "$output/avatar"
"$output/avatar"
# Expose the SDK's M_PI constant from glibc in the C11 host audio build.
"${CC:-cc}" -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs -I"$gadget" \
  tests/mini2/test_sound_buffer.c "$gadget/gadget_sound.c" "$gadget/gadget_pcm.c" components/impo_arcs_mini/src/impo_arcs_receipt.c -lm -o "$output/sound"
"$output/sound"
sh tests/mini2/run_wifi.sh
sh tests/mini2/run_cloud.sh
sh tests/mini2/run_image.sh
python3 -m py_compile tools/product.py tools/check_image.py tools/gen_screen_font.py
if [ -n "${ARCS_BASE:-}" ]; then
    sh tests/mini2/run_camera_control.sh
    sh tests/mini2/run_camera_cloud.sh
    sh tests/mini2/run_tls.sh
    sh tests/mini2/run_voice.sh
    sh tests/mini2/run_companion.sh
fi

if [ -z "${ARCS_BASE:-}" ]; then
    echo "SKIP: licensed SDK camera/TLS/voice/companion checks require ARCS_BASE"
fi

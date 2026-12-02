#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
output=$(mktemp -d)
trap 'rm -rf "$output"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -g \
 -Icomponents/impo_arcs_mini/include -Itests/mini2/audio_stubs -Iplatform/arcs \
 tests/mini2/test_image.c components/impo_arcs_mini/src/impo_arcs_image.c components/impo_arcs_mini/src/impo_arcs_image_decode.c \
 -o "$output/image"
"$output/image" tests/mini2/fixtures/image-alpha.png tests/mini2/fixtures/image-fit.jpg \
 tests/mini2/fixtures/image-512.png tests/mini2/fixtures/image-513.png

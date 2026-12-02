#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
output=$(mktemp -d)
trap 'rm -rf "$output"' EXIT
"${CC:-cc}" -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror \
  -Itests/mini2/wifi_stubs -Itests/mini2/audio_stubs tests/mini2/test_wifi_preference.c -o "$output/wifi"
"$output/wifi"

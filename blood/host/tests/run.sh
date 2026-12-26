#!/bin/sh
# Builds and runs the checks of the sound's sums and of the song signature.
set -e
cd "$(dirname "$0")"
bin="$(mktemp -d)"; trap 'rm -r "$bin"' EXIT
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Werror sound.c ../dsp.c -o "$bin/sound" -lm
"$bin/sound"
# shellcheck disable=SC2046
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Werror $(pkg-config --cflags libcurl libcrypto) signature.c ../shazam.c -o "$bin/signature" $(pkg-config --libs libcurl libcrypto) -lm
"$bin/signature"

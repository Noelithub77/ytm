#!/bin/sh
# Builds and runs the checks of the sound's sums, the song signature and that one copy runs.
set -e
cd "$(dirname "$0")"
bin="$(mktemp -d)"; trap 'rm -r "$bin"' EXIT
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Werror sound.c ../dsp.c -o "$bin/sound" -lm
"$bin/sound"
# shellcheck disable=SC2046
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Werror $(pkg-config --cflags libcurl libcrypto) signature.c ../shazam.c -o "$bin/signature" $(pkg-config --libs libcurl libcrypto) -lm
"$bin/signature"
# shellcheck disable=SC2046
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Werror $(pkg-config --cflags libcurl libcrypto) single.c ../single.c -o "$bin/single"
env -u YTM_NO_DESKTOP XDG_RUNTIME_DIR="$bin" timeout 20 "$bin/single"

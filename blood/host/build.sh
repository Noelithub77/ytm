#!/bin/sh
# Builds libytmhost.so. Only needed when a file here changes; `./ops blood` calls it then.
set -e
cd "$(dirname "$0")"
out="${1:-$HOME/.local/lib/ytm-blood}"
mkdir -p "$out"
new="$out/libytmhost.so"
if [ -z "$(find . -name '*.[ch]' -newer "$new" 2>/dev/null)" ] && [ -f "$new" ]; then exit 0; fi
pkgs="libcurl mpv gdk-pixbuf-2.0 libsecret-1 libsystemd sqlite3 libcrypto"
# shellcheck disable=SC2046
clang -std=gnu23 -D_GNU_SOURCE -O2 -g1 -fPIC -shared -fvisibility=default -Wall -Wextra -Wno-missing-field-initializers -Werror \
    $(pkg-config --cflags $pkgs) ./*.c -o "$new.tmp" $(pkg-config --libs $pkgs) -lpthread -lm
mv "$new.tmp" "$new"

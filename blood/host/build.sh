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
# The sign-in window, the only part with a browser in it.
# shellcheck disable=SC2046
clang -std=gnu23 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror $(pkg-config --cflags webkit2gtk-4.1) login/login.c \
    -o "$out/ytm-login.tmp" $(pkg-config --libs webkit2gtk-4.1)
mv "$out/ytm-login.tmp" "$out/ytm-login"
mv "$new.tmp" "$new"

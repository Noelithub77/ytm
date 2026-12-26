#!/bin/sh
# Builds the app into target/. Pass --dev for the quickest build.
set -e
here=$(cd "$(dirname "$0")" && pwd)
"$here/host/build.sh"
cd "$here/app"
mkdir -p "$here/target"
cc="$HOME/.local/wgpu-native/bin/ytm-clang"
mkdir -p "${cc%/*}"
cmp -s "$here/cc" "$cc" || install -m755 "$here/cc" "$cc"
fonts="$HOME/.local/lib/ytm-blood/fonts"
mkdir -p "$fonts"
for f in Regular Medium SemiBold ExtraBold; do cp -u "$here/../assets/fonts/Inter-$f.ttf" "$fonts/"; done
cp -u "$here/icons/icons.ttf" "$fonts/"
BLOOD_CC="$cc" exec ~/.blood/bin/blood build --lto=thin "$@" ytm.main -o "$here/target/ytm-blood"

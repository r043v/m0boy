#!/bin/sh
set -eu
if [ "$#" -ne 4 ]; then
    echo "Usage: $0 cart.zip neogeo.zip coverage.bin OUTPUT_DIR" >&2
    exit 2
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
rt="$root/targets/neogeo/runtime"
md="$root/targets/megadrive/runtime"
sg="$root/targets/sg1000/runtime"
mkdir -p -- "$4"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CC:-cc}" -O2 -ffunction-sections -fdata-sections -I"$rt" -I"$md" -I"$sg" \
    -c "$rt/neogeo_rom.c" -o "$tmp/rom.o"
"${CC:-cc}" -O2 -ffunction-sections -fdata-sections -c "$sg/z80.c" -o "$tmp/z80.o"
"${CXX:-c++}" -std=c++17 -O2 -Wl,--gc-sections -I"$rt" -I"$md" -I"$sg" \
    "$root/tools/neogeo/emit.cpp" "$root/recompiler/src/system/megadrive/emitter.cpp" \
    "$tmp/rom.o" "$tmp/z80.o" -larchive -lz -o "$tmp/emit"
"$tmp/emit" "$1" "$2" "$3" "$tmp/main.c" "$tmp/sound.c"
{
    printf 'set(NEOGEO_NATIVE_SOURCES\n'
    for source in "$tmp/main.c" "$tmp"/main.c-*.c "$tmp/sound.c" "$tmp"/sound.c-*.c; do
        printf '    "${CMAKE_CURRENT_LIST_DIR}/%s"\n' "${source##*/}"
    done
    printf ')\n'
} >"$tmp/sources.cmake"
mv -- "$tmp/main.c" "$tmp"/main.c-*.c "$tmp/sound.c" "$tmp"/sound.c-*.c "$4/"
mv -- "$tmp/sources.cmake" "$4/"

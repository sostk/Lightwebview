#!/bin/sh
# SPDX-License-Identifier: MIT
# Damaged fonts through src/render/webfont.cpp under the sanitizers: run.sh [seed] [rounds per font]
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
out="$root/build/fuzz"
mkdir -p "$out"
t="$root/third_party"
san="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all"
if [ ! -f "$out/brotli.o" ]; then
    for f in "$t"/brotli/c/common/*.c "$t"/brotli/c/dec/*.c; do cc $san -w -I"$t/brotli/c/include" -c "$f" -o "$out/$(basename "$f" .c).b.o"; done
    ld -r -o "$out/brotli.o" "$out"/*.b.o
fi
c++ -std=c++20 $san -w -I"$root/src" -I"$t/woff2/include" -I"$t/brotli/c/include" -I"$t/kit/render/include" -I"$t/kit/core/include" -I"$t/kit/third_party/stb" \
    $(find "$t/kit" -name stb_truetype.h -printf '-I%h ' | head -1) \
    "$root/tests/fuzz/webfont.cpp" "$root/src/render/webfont.cpp" "$t/kit/render/src/font.cpp" \
    "$t"/woff2/src/table_tags.cc "$t"/woff2/src/variable_length.cc "$t"/woff2/src/woff2_common.cc "$t"/woff2/src/woff2_dec.cc "$t"/woff2/src/woff2_out.cc \
    "$out/brotli.o" -o "$out/webfont"
"$out/webfont" "${1:-1}" "${2:-300}" "$root/tests/render/fonts/comfortaa.woff2" "$root/tests/render/fonts/source-code-pro.woff2" "$t/liberation/LiberationMono-Italic.ttf"

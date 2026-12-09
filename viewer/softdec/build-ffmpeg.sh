#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds the static FFmpeg that liblwv-softdec.so hides inside it: the H.264, HEVC and VP9 decoders and
# swscale, for host builds of the viewer only (the TV decodes in hardware). LGPL components only.
# The source is the release the native app kit pins (same tarball and SHA-256, shared cache).
#   build-ffmpeg.sh PREFIX
set -euo pipefail
VERSION=9.0
SHA256=7f607a00dd0d28a729d5a4811205812eef01cf6ef6155025febb6f36a9062d52
PREFIX="${1:?usage: build-ffmpeg.sh PREFIX}"
CACHE="${WNK_BUILD_CACHE:-$HOME/.cache/wnk}/ffmpeg"
mkdir -p "$CACHE" "$PREFIX"
PREFIX=$(cd "$PREFIX" && pwd)

ARGS=(--disable-everything --disable-autodetect --enable-pthreads
      --enable-decoder=h264,hevc,vp9 --enable-parser=h264,hevc,vp9
      --disable-avformat --disable-avfilter --disable-avdevice --disable-swresample --enable-swscale
      --enable-static --disable-shared --enable-pic --disable-programs --disable-doc --disable-network
      --disable-debug --extra-cflags=-fvisibility=hidden)
command -v nasm >/dev/null || ARGS+=(--disable-x86asm)
KEY=$(printf '%s|%s|%s' "$VERSION" "$(cc --version | head -1)" "${ARGS[*]}" | sha256sum | cut -c1-16)
STAMP="$PREFIX/.lwv-softdec-ffmpeg"
if [[ -f "$STAMP" && "$(cat "$STAMP")" == "$KEY" && -f "$PREFIX/lib/libavcodec.a" ]]; then
  echo "softdec ffmpeg up to date in $PREFIX"
  exit 0
fi
TAR="$CACHE/ffmpeg-$VERSION.tar.xz"
verified() { [[ -f "$1" ]] && [[ "$(sha256sum "$1" | cut -d' ' -f1)" == "$SHA256" ]]; }
if ! verified "$TAR"; then
  curl -fsSL "https://ffmpeg.org/releases/ffmpeg-$VERSION.tar.xz" -o "$TAR.part"
  verified "$TAR.part" || { echo "ffmpeg tarball SHA-256 mismatch" >&2; exit 1; }
  mv "$TAR.part" "$TAR"
fi
WORK="$PREFIX/work-$KEY"
if [[ ! -f "$WORK/ffmpeg-$VERSION/configure" ]]; then
  rm -rf "$WORK"; mkdir -p "$WORK"; tar xf "$TAR" -C "$WORK"
fi
cd "$WORK/ffmpeg-$VERSION"
echo "building the softdec ffmpeg (a few minutes the first time)"
./configure --prefix="$PREFIX" "${ARGS[@]}" > "$WORK/configure.log" 2>&1 || { tail -20 "$WORK/configure.log" >&2; exit 1; }
make -j"$(nproc)" > "$WORK/build.log" 2>&1 || { tail -20 "$WORK/build.log" >&2; exit 1; }
make install > "$WORK/install.log" 2>&1
printf '%s' "$KEY" > "$STAMP"
echo "softdec ffmpeg installed in $PREFIX"

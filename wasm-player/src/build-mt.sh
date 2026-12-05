#!/bin/bash
# Reproducible build of the multithreaded (pthread) MPEG-2/AAC WebAssembly core.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
EMSDK="${EMSDK:-$ROOT/.build/emsdk}"
FFSRC="${FFSRC:-$ROOT/.build/ffmpeg-6.1.2-mt}"
if [ ! -d "$EMSDK" ]; then
  echo "Emscripten SDK not found at $EMSDK. Set EMSDK=/path/to/emsdk (3.1.61)." >&2
  exit 1
fi
FFMPEG_TARBALL="$ROOT/.build/ffmpeg-6.1.2.tar.xz"
FFMPEG_SHA256="3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38"
fetch_ffmpeg() {
  mkdir -p "$ROOT/.build"
  if [ ! -f "$FFMPEG_TARBALL" ]; then
    # FFmpeg is not vendored in this repository (see NOTICE at the repo
    # root). Use a local vendor/ copy when present, else fetch the
    # official release tarball. The hash is verified either way.
    if [ -f "$ROOT/vendor/ffmpeg-6.1.2.tar.xz" ]; then
      cp "$ROOT/vendor/ffmpeg-6.1.2.tar.xz" "$FFMPEG_TARBALL"
    else
      curl -fL "https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz" -o "$FFMPEG_TARBALL"
    fi
  fi
  echo "$FFMPEG_SHA256  $FFMPEG_TARBALL" | sha256sum -c - >/dev/null
}
if [ ! -d "$FFSRC" ]; then
  fetch_ffmpeg
  mkdir -p "$FFSRC"
  tar xf "$FFMPEG_TARBALL" -C "$FFSRC" --strip-components=1
fi
source "$EMSDK/emsdk_env.sh" >/dev/null 2>&1
export PATH="$EMSDK/upstream/bin:$PATH"
JOBS="$(nproc)"
if [ "$JOBS" -gt 4 ]; then
  JOBS=4
fi
cd "$FFSRC"
if [ ! -f config.h ]; then
  nice -n 10 emconfigure ./configure \
    --cc=emcc --cxx=em++ --ar=emar --ranlib=emranlib --nm=llvm-nm \
    --enable-cross-compile --target-os=none --arch=x86_32 --cpu=generic \
    --disable-everything --disable-programs --disable-doc --disable-network \
    --disable-autodetect --disable-asm --disable-x86asm --disable-inline-asm \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale \
    --disable-swresample --disable-postproc --disable-debug \
    --enable-pthreads \
    --enable-decoder=mpeg2video,aac \
    --enable-parser=mpegvideo,aac \
    --enable-static --disable-shared \
    --extra-cflags="-O3 -msimd128 -pthread -ffast-math -fno-math-errno" \
    --extra-ldflags="-O3 -msimd128 -pthread"
fi
nice -n 10 make -j"$JOBS" libavcodec/libavcodec.a libavutil/libavutil.a
mkdir -p "$ROOT/vendor"
nice -n 10 emcc -O3 -msimd128 -pthread -ffast-math -fno-math-errno \
  -I"$FFSRC" \
  "$HERE/wasm_decode.c" \
  "$FFSRC/libavcodec/libavcodec.a" "$FFSRC/libavutil/libavutil.a" \
  -lm \
  -o "$ROOT/vendor/mpeg2core-mt.js" \
  -sMODULARIZE=1 -sEXPORT_NAME=createMpeg2Core \
  -sENVIRONMENT=web,worker,node \
  -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=67108864 -sMAXIMUM_MEMORY=536870912 \
  -sPTHREAD_POOL_SIZE=4 \
  -sSTACK_SIZE=1048576 -sFILESYSTEM=0 -sASSERTIONS=0 \
  -sEXPORTED_FUNCTIONS='["_malloc","_free","_w_init_video","_w_init_video_ex","_w_send_video","_w_receive_video","_w_drain_video","_w_video_width","_w_video_height","_w_video_format","_w_video_pts","_w_video_interlaced","_w_video_plane","_w_video_stride","_w_init_audio","_w_send_audio","_w_receive_audio","_w_drain_audio","_w_audio_data","_w_audio_samples","_w_audio_channels","_w_audio_rate","_w_audio_pts","_w_close"]' \
  -sEXPORTED_RUNTIME_METHODS='["ccall","cwrap","HEAPU8","HEAPF32"]'
echo "built: $ROOT/vendor/mpeg2core-mt.js $ROOT/vendor/mpeg2core-mt.wasm"
ls -l "$ROOT/vendor/mpeg2core-mt."*

#!/bin/sh
# Cross-compiles the minimal FFmpeg ReiPan needs for its movies (the MPEG-2
# video decoder and swscale) for the Vita, into deps/ffmpeg.  Run inside the
# vitasdk/vitasdk container (see build.cmd).  The vitasdk package's libavcodec
# has no MPEG-2 decoder, which is why this exists.
#
# Same configuration as ReiPan's cmake/ffmpeg.cmake, plus the Vita target and
# -fno-short-enums: the game is compiled with 4-byte enums, and AVFrame /
# AVCodecContext carry enum members, so both sides must agree.
set -e
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
SRC="$ROOT/deps/ffmpeg-src"
PREFIX="$ROOT/deps/ffmpeg"

if [ -f "$PREFIX/lib/libavcodec.a" ]; then
    echo "FFmpeg already built in $PREFIX"
    exit 0
fi

if [ ! -d "$SRC" ]; then
    git clone --depth 1 --branch n8.1 https://github.com/FFmpeg/FFmpeg.git "$SRC"
fi

mkdir -p "$ROOT/deps/ffmpeg-build"
cd "$ROOT/deps/ffmpeg-build"
"$SRC/configure" \
    --prefix="$PREFIX" \
    --enable-cross-compile --cross-prefix=arm-vita-eabi- \
    --target-os=none --arch=arm --cpu=cortex-a9 --enable-neon \
    --extra-cflags="-mfloat-abi=hard -mfpu=neon -fno-short-enums -O2" \
    --disable-shared --enable-static \
    --disable-programs --disable-doc --disable-debug \
    --disable-autodetect --disable-everything \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample \
    --disable-network --disable-pthreads --disable-runtime-cpudetect \
    --enable-avcodec --enable-avutil --enable-swscale \
    --enable-decoder=mpeg2video --enable-parser=mpegvideo
make -j"$(nproc)"
make install
echo "FFmpeg installed to $PREFIX"

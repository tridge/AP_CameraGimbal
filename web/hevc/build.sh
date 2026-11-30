#!/bin/sh
# Rebuild the checked-in browser decoder using Emscripten 3.1.69.
set -eu
repo=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
src="$repo/build/deps/thermal-codecs/ffmpeg-8.0.1"
if [ ! -f "$src/configure" ]; then sh "$repo/tools/build_thermal_codecs.sh" host; fi
build="$repo/build/hevc-wasm"
mkdir -p "$build"
cd "$build"
if [ ! -f ffbuild/config.mak ] || [ "$repo/web/hevc/build.sh" -nt ffbuild/config.mak ]; then
    "$src/configure" --cc=emcc --cxx=em++ --ar=emar --ranlib=emranlib --nm="${LLVM_NM:-llvm-nm-19}" \
      --enable-cross-compile --arch=wasm32 --target-os=none --disable-everything \
      --disable-autodetect --disable-programs --disable-doc --disable-debug --disable-avformat \
      --disable-avdevice --disable-avfilter --disable-swresample --disable-network \
      --disable-pthreads --disable-asm --enable-decoder=hevc --enable-small --extra-cflags='-O3 -msimd128'
fi
make -j"${JOBS:-6}" libavcodec/libavcodec.a libavutil/libavutil.a libswscale/libswscale.a
emcc -O3 -msimd128 -I. -I"$src" "$repo/web/hevc/decoder.c" libavcodec/libavcodec.a \
    libswscale/libswscale.a libavutil/libavutil.a -sMODULARIZE -sEXPORT_NAME=HevcDecoder \
    -sENVIRONMENT=worker -sFILESYSTEM=0 -sDYNAMIC_EXECUTION=0 -sALLOW_MEMORY_GROWTH=1 \
    -sMAXIMUM_MEMORY=268435456 -sEXPORTED_FUNCTIONS='["_malloc","_free"]' -o hevc-codec.js
sed 's/[[:blank:]]*$//' hevc-codec.js > "$repo/web/webroot/hevc-codec.js"
gzip -9nc hevc-codec.wasm > "$repo/web/webroot/hevc-codec.wasm.gz"

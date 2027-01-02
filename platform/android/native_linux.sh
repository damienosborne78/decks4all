#!/bin/sh
# Linux x86_64 build of native SDL2 + app sources -> libmain.so. Personal build.
set -eu
ROOT=$PWD
WORK=$ROOT/build/android
export TMPDIR="$WORK/tmp"
CM="build/android/cmake-3.30.5-linux-x86_64/bin/cmake"
NDK="$WORK/android-ndk-r27d"
SDL="$WORK/SDL2-2.32.10"
# Idempotent: the shipped AAudio driver ignores SDL_AudioSpec.samples, so the
# app's buffer/latency setting never reaches the stream (Android uses a fixed
# ~20-40 ms default). Apply our buffer+perf-mode patch once before building.
if [ -f "$SDL/src/audio/aaudio/SDL_aaudio.c" ] && ! grep -q "od2_low_latency_audio" "$SDL/src/audio/aaudio/SDL_aaudio.c"; then
    ( cd "$SDL" && patch -p1 --ignore-whitespace < "$ROOT/platform/android/sdl-2.32.10-aaudio-buffer-latency.patch" )
fi
abi=${1:-arm64-v8a}
dir="$WORK/native-$abi"
"$CM" -S "$SDL" -B "$dir" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
 -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release \
 -DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DCMAKE_POLICY_VERSION_MINIMUM=3.5
"$CM" --build "$dir" --target SDL2 -j4
bin="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
case $abi in
 arm64-v8a) cpu=aarch64;;
 x86_64) cpu=x86_64;;
 *) exit 2;;
esac
lib="$WORK/apk/lib/$abi"
mkdir -p "$lib"
cp "$dir/libSDL2.so" "$lib"
"$bin/${cpu}-linux-android26-clang" -O3 -std=gnu11 -fPIC -shared -fno-math-errno \
 -Wl,--no-undefined,-z,max-page-size=16384  -I"$dir/include-config-release/SDL2" -I"$dir/include" -I"$dir/include/SDL2" \
 $(make -s print-src) -L"$lib" -lSDL2 -llog -landroid -lm -o "$lib/libmain.so"
"$bin/llvm-strip" --strip-unneeded "$lib"/*.so
echo "native $abi OK"
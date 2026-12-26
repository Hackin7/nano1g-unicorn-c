#!/usr/bin/env bash
# Cross-compile Unicorn and the emulator for the Android app.
# Usage: ANDROID_HOME=... android/build_native.sh [abi...]
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
sdk="${ANDROID_HOME:-$HOME/android-sdk}"
ndk="${ANDROID_NDK:-$sdk/ndk/26.3.11579264}"
work="$root/build-android"
unicorn_tag=2.1.4
[ $# -gt 0 ] || set -- arm64-v8a x86_64

# Unicorn's configure step needs it, and otherwise fails without stopping CMake.
command -v pkg-config >/dev/null || { echo "pkg-config is required" >&2; exit 1; }
[ -d "$ndk" ] || { echo "Android NDK not found at $ndk" >&2; exit 1; }

src="$work/unicorn-$unicorn_tag"
[ -d "$src" ] || git clone --quiet --depth 1 --branch "$unicorn_tag" \
  https://github.com/unicorn-engine/unicorn "$src"

# The loader that starts Apple's firmware is ARM code for the emulated iPod, whatever the ABI.
llvm=("$ndk"/toolchains/llvm/prebuilt/*/bin)
assets="$root/android/app/src/main/assets"
mkdir -p "$assets"
"${llvm[0]}/clang" --target=armv4t-none-eabi -mcpu=arm7tdmi -c \
  -o "$work/apple-loader.o" "$root/tests/stage0_sysinfo_osos_probe.S"
"${llvm[0]}/ld.lld" -Ttext=0x40000000 -o "$work/apple-loader.elf" "$work/apple-loader.o"
"${llvm[0]}/llvm-objcopy" -O binary -j .text "$work/apple-loader.elf" "$assets/apple-loader.bin"

for abi in "$@"; do
  toolchain=(
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake"
    -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release
  )
  cmake -S "$src" -B "$work/$abi/unicorn" "${toolchain[@]}" \
    -DUNICORN_ARCH=arm -DBUILD_SHARED_LIBS=OFF -DUNICORN_BUILD_TESTS=OFF -DUNICORN_INSTALL=OFF
  cmake --build "$work/$abi/unicorn" -j"$(nproc)"
  cmake -S "$root" -B "$work/$abi/nano1g" "${toolchain[@]}" -DBUILD_TESTING=OFF \
    -DCMAKE_EXE_LINKER_FLAGS=-Wl,-z,max-page-size=16384 \
    -DUNICORN_INCLUDE_DIR="$src/include" \
    -DUNICORN_LIBRARY="$work/$abi/unicorn/libunicorn.a"
  cmake --build "$work/$abi/nano1g" -j"$(nproc)" --target nano1g
  # Android only extracts and allows executing files named lib*.so.
  install -D "$work/$abi/nano1g/nano1g" "$root/android/app/src/main/jniLibs/$abi/libnano1g.so"
done

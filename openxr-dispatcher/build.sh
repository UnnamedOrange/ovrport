#!/bin/sh
# SPDX-License-Identifier: MIT
# Gradle supplies an ignored build directory. Standalone builds stay under this project.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=${1:-"$here"}
case "$(uname -s)" in
  Darwin) host=darwin-x86_64; default_sdk="$HOME/Library/Android/sdk" ;;
  Linux) host=linux-x86_64; default_sdk="$HOME/Android/Sdk" ;;
  *) echo "Use a macOS or Linux Android NDK toolchain" >&2; exit 1 ;;
esac
sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-"$default_sdk"}}
ndk=${NDK:-${ANDROID_NDK_HOME:-}}
if [ -z "$ndk" ]; then
  for candidate in "$HOME/sdk/android-ndk-r27c" "$sdk"/ndk/27.*; do
    if [ -f "$candidate/build/cmake/android.toolchain.cmake" ]; then
      ndk=$candidate
      break
    fi
  done
fi
[ -f "$ndk/build/cmake/android.toolchain.cmake" ] || { echo "Set NDK to an installed Android NDK (r27 recommended)" >&2; exit 1; }
bin="$ndk/toolchains/llvm/prebuilt/$host/bin"
if [ -x "$sdk/cmake/3.22.1/bin/cmake" ]; then
  PATH="$sdk/cmake/3.22.1/bin:$PATH"
  export PATH
fi
for abi in arm64-v8a armeabi-v7a; do
  cmake -S "$here" -B "$out/build-android-$abi" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=$abi -DANDROID_PLATFORM=android-29 -DCMAKE_BUILD_TYPE=Release > /dev/null
  cmake --build "$out/build-android-$abi"
  mkdir -p "$out/prebuilt/$abi"
  so="$out/prebuilt/$abi/libopenxr_loader.so"
  cp "$out/build-android-$abi/libopenxr_loader.so" "$so"
  echo "== $abi: $(wc -c < "$so") bytes"
  "$bin/llvm-readelf" -d "$so" | grep -E 'SONAME|NEEDED'
  echo "imports: $("$bin/llvm-nm" -D --undefined-only "$so" | awk '{print $2}' | sed 's/@.*//' | sort -u | tr '\n' ' ')"
  NM="$bin/llvm-nm" sh "$here/tests/check_exports.sh" "$so"
done

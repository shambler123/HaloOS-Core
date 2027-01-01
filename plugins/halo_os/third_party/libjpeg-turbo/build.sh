#!/usr/bin/env bash
# build.sh CC_DIR_UNUSED - build libjpeg-turbo 3.0.4 (static, NEON, TurboJPEG API) for the goggles into .build/.
# Prints the include dirs and the library path for the caller (sync_to_apps.sh): "INC1 INC2 LIB".
# Needs the Android NDK (ANDROID_NDK_HOME or the Homebrew 25b default) and cmake; fetches once, checks the SHA-256.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
B="$HERE/.build"
VER=3.0.4
SHA=99130559e7d62e8d695f2c0eaeef912c5828d5b84a0537dcb24c9678c9d5b76b
NDK=${ANDROID_NDK_HOME:-/opt/homebrew/Caskroom/android-ndk/25b/AndroidNDK8937393.app/Contents/NDK}
SRC="$B/libjpeg-turbo-$VER"
LIB="$B/build/libturbojpeg.a"
if [ ! -f "$LIB" ]; then
    mkdir -p "$B"
    if [ ! -d "$SRC" ]; then
        curl -sSfL -o "$B/src.tar.gz" "https://github.com/libjpeg-turbo/libjpeg-turbo/releases/download/$VER/libjpeg-turbo-$VER.tar.gz"
        got=$(shasum -a 256 "$B/src.tar.gz" | cut -d' ' -f1)
        [ "$got" = "$SHA" ] || { echo "libjpeg-turbo: SHA-256 mismatch ($got)" >&2; rm -f "$B/src.tar.gz"; exit 1; }
        tar xzf "$B/src.tar.gz" -C "$B" && rm -f "$B/src.tar.gz"
    fi
    mkdir -p "$B/build"
    (cd "$B/build" && cmake "$SRC" -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
        -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-28 -DENABLE_SHARED=OFF -DENABLE_STATIC=ON \
        -DWITH_TURBOJPEG=ON -DREQUIRE_SIMD=ON -DCMAKE_BUILD_TYPE=Release >/dev/null \
        && make -j8 turbojpeg-static >/dev/null) >&2
fi
echo "$SRC $B/build $LIB"

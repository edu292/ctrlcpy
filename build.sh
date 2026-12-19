#!/usr/bin/env bash
set -euo pipefail

CC="${CC:-gcc}"
API="${ANDROID_API:-31}"
NDK_CLANG="aarch64-linux-android${API}-clang"

if command -v "$NDK_CLANG" >/dev/null 2>&1; then
    NDK_CC="$NDK_CLANG"
else
    NDK_DIR="${ANDROID_NDK_HOME:-/opt/android-ndk}"
    NDK_CC="${NDK_DIR}/toolchains/llvm/prebuilt/linux-x86_64/bin/${NDK_CLANG}"
fi

echo "Building grabber (Android arm64, API ${API})..."
"$NDK_CC" -std=c23 -O3 -s grabber.c -o grabber -lbinder_ndk -ldl

echo "Building ctrlcpy (Linux host)..."
"$CC" -std=c23 -O3 -s ctrlcpy.c -o ctrlcpy

#!/usr/bin/env bash
# Builds classes.dex + libanbridge_producer.so + anbridge_test_c for One UI.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
. "$REPO/build/env.sh"

# Try Windows Android SDK if Linux NDK isn't set
if [ ! -d "${NDK:-/none}" ]; then
    WIN_NDK=$(ls -d /mnt/c/Users/alezz/AppData/Local/Android/Sdk/ndk/* 2>/dev/null | tail -n1 || true)
    [ -n "$WIN_NDK" ] && NDK="$WIN_NDK"
fi

"$HERE/build_dex.sh"

echo "== NDK build =="
T_LIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
if [ -x "$T_LIN/aarch64-linux-android34-clang++" ]; then
    CXX="$T_LIN/aarch64-linux-android34-clang++"
    STRIP="$T_LIN/llvm-strip"
else
    CXX="$T_LIN/aarch64-linux-android31-clang++"
    STRIP="$T_LIN/llvm-strip"
fi

"$CXX" -O2 -Wall -Wextra -shared -fPIC -std=c++17 -static-libstdc++ \
    -o "$HERE/out/libanbridge_producer.so" \
    "$HERE/anbridge_jni.cpp" -landroid -llog
"$STRIP" "$HERE/out/libanbridge_producer.so"

"$CXX" -O2 -Wall -Wextra -std=c++17 -static-libstdc++ \
    -o "$HERE/out/anbridge_test_c" \
    "$HERE/test_consumer.cpp"
"$STRIP" "$HERE/out/anbridge_test_c"

ls -la "$HERE/out/classes.dex" "$HERE/out/libanbridge_producer.so" "$HERE/out/anbridge_test_c"

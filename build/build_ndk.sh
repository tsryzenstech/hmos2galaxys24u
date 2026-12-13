#!/bin/bash
# Programs that run on One UI's side and link against the phone's /system libraries: hmos-audio (AAudio).
# Needs: the Android NDK ($NDK, r28 tested).
set -e
. "$(dirname "$0")/env.sh"
T="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -x "$T/aarch64-linux-android31-clang" ] || { echo "no NDK at $NDK (set NDK=...)"; exit 1; }
mkdir -p "$REPO/prebuilt/runtime/bin"
"$T/aarch64-linux-android31-clang" -O2 -Wall -Wextra -o "$REPO/prebuilt/runtime/bin/hmos-audio" \
  "$REPO/src/audio-bridge/hmos-audio.c" -laaudio -ldl
"$T/aarch64-linux-android31-clang" -O2 -Wall -Wextra -o "$REPO/prebuilt/runtime/bin/hmos-nfc" \
  "$REPO/src/nfc-bridge/hmos-nfc.c" -lbinder_ndk -ldl
"$T/aarch64-linux-android31-clang" -O2 -Wall -Wextra -o "$REPO/prebuilt/runtime/bin/hmos-fp" \
  "$REPO/src/fp-bridge/hmos-fp.c" -lbinder_ndk -ldl
"$T/llvm-strip" "$REPO/prebuilt/runtime/bin/hmos-audio" \
  "$REPO/prebuilt/runtime/bin/hmos-nfc" \
  "$REPO/prebuilt/runtime/bin/hmos-fp"
echo "NDK bridges rebuilt (hmos-audio, hmos-nfc, hmos-fp)"

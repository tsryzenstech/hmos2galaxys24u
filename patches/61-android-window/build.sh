#!/usr/bin/env bash
# Builds the guest-side binaries of patch 61 into files/:
#   files/lib64/libhmos_fusion_manager_napi.z.so  DroiTong's fusion NAPI, reimplemented
#   files/bin/hmos-anbridge-relay                 abstract-socket relay (static)
#
# The NAPI is built with the OpenHarmony native toolchain of the DevEco SDK (its
# clang + sysroot give the same NEEDED as the stock module: libace_napi.z.so,
# libc.so, plus libhilog_ndk.z.so for the log). Set OHOS_NATIVE to the SDK's
# .../openharmony/native directory if it is not in the default DevEco location.
# The relay is a static aarch64 binary (glibc, aarch64-linux-gnu-gcc), so it does
# not depend on the guest's libc.
#
# Runs from Git Bash on Windows (DevEco SDK clang.exe) or from WSL (it then calls
# the same clang.exe through /mnt/c and builds the relay with the WSL cross gcc).
# The producer (One UI side) is built by producer/build_producer.sh, AnbridgeHost
# (the window host HAP) in DevEco Studio.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"

case "$(uname -s)" in
    MINGW*|MSYS*) DEF_NATIVE="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"; WIN=1 ;;
    *)            DEF_NATIVE="/mnt/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"; WIN=0 ;;
esac
NATIVE="${OHOS_NATIVE:-$DEF_NATIVE}"
CLANG="$NATIVE/llvm/bin/clang.exe"; [ -x "$CLANG" ] || CLANG="$NATIVE/llvm/bin/clang"
READELF="$NATIVE/llvm/bin/llvm-readelf.exe"; [ -x "$READELF" ] || READELF="$NATIVE/llvm/bin/llvm-readelf"
[ -x "$CLANG" ] || { echo "no OpenHarmony clang under $NATIVE (set OHOS_NATIVE)"; exit 1; }

# clang.exe wants Windows paths
winpath() {
    if command -v cygpath >/dev/null 2>&1; then cygpath -m "$1"
    elif command -v wslpath >/dev/null 2>&1 && [ "$WIN" = 0 ]; then wslpath -m "$1"
    else echo "$1"; fi
}
SYSROOT="$(winpath "$NATIVE/sysroot")"

mkdir -p "$HERE/files/lib64" "$HERE/files/bin"

echo "== fusion NAPI =="
"$CLANG" --target=aarch64-linux-ohos --sysroot="$SYSROOT" -O2 -fPIC -shared \
    -Wall -Wextra -Wno-unused-parameter -std=gnu11 \
    -Wl,-soname,libhmos_fusion_manager_napi.z.so -Wl,--no-undefined -Wl,-z,relro -Wl,-z,now \
    -o "$(winpath "$HERE/files/lib64/libhmos_fusion_manager_napi.z.so")" \
    "$(winpath "$HERE/fusion_napi/hmos_fusion_manager_napi.c")" \
    -lace_napi.z -lhilog_ndk.z
"$READELF" -d "$(winpath "$HERE/files/lib64/libhmos_fusion_manager_napi.z.so")" | grep -E "NEEDED|SONAME"

echo "== relay =="
RELAY_SRC="$HERE/relay/hmos_anbridge_relay.c"
RELAY_OUT="$HERE/files/bin/hmos-anbridge-relay"
if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -o "$RELAY_OUT" "$RELAY_SRC"
    aarch64-linux-gnu-strip "$RELAY_OUT"
elif [ "$WIN" = 1 ] && command -v wsl.exe >/dev/null 2>&1; then
    W_SRC="$(wsl.exe -e wslpath -u "$(cygpath -w "$RELAY_SRC")" | tr -d '\r')"
    W_OUT="$(wsl.exe -e wslpath -u "$(cygpath -w "$RELAY_OUT")" | tr -d '\r')"
    wsl.exe -e bash -c "aarch64-linux-gnu-gcc -O2 -static -Wall -Wextra -o '$W_OUT' '$W_SRC' && aarch64-linux-gnu-strip '$W_OUT'"
else
    echo "no aarch64-linux-gnu-gcc: relay not rebuilt"; exit 1
fi
ls -la "$HERE/files/lib64/libhmos_fusion_manager_napi.z.so" "$RELAY_OUT"

#!/bin/bash
# hmos-camera: the One UI side of the camera bridge (src/camera-bridge), a client of Samsung's camera provider
# HAL over binder. Its parcels come from AOSP's frozen AIDL (camera provider V2, device V2 and what they use:
# the versions the S24 Ultra's provider links), turned into NDK C++ by the SDK's aidl tool; the libbinder_ndk
# C++ helpers (header-only) come from AOSP frameworks/native. Both are fetched once into $WORK/camera-aidl.
# Needs: the Android NDK ($NDK, r28 tested), an SDK build-tools aidl ($AIDL; 35.0.0 tested), curl.
set -e
. "$(dirname "$0")/env.sh"
T="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -x "$T/aarch64-linux-android35-clang++" ] || { echo "no NDK at $NDK (set NDK=...)"; exit 1; }
: "${AIDL:=$(ls -d "$HOME"/Android/Sdk/build-tools/*/aidl 2>/dev/null | tail -1)}"
[ -x "$AIDL" ] || { echo "no aidl tool (set AIDL=.../build-tools/<v>/aidl)"; exit 1; }
: "${AOSP_REF:=refs/heads/main}"
A=$WORK/camera-aidl
HI=https://android.googlesource.com/platform/hardware/interfaces/+archive/$AOSP_REF
FN=https://android.googlesource.com/platform/frameworks/native/+archive/$AOSP_REF/libs/binder/ndk
fetch() { [ -d "$A/$2" ] && return; mkdir -p "$A/$2.tmp"; curl -sfL "$1.tar.gz" | tar xz -C "$A/$2.tmp"; mv "$A/$2.tmp" "$A/$2"; }
fetch "$HI/camera/provider/aidl/aidl_api/android.hardware.camera.provider/2" provider
fetch "$HI/camera/device/aidl/aidl_api/android.hardware.camera.device/2" device
fetch "$HI/camera/common/aidl/aidl_api/android.hardware.camera.common/1" common
fetch "$HI/camera/metadata/aidl/aidl_api/android.hardware.camera.metadata/2" metadata
fetch "$HI/common/aidl/aidl_api/android.hardware.common/2" hwcommon
fetch "$HI/common/fmq/aidl/aidl_api/android.hardware.common.fmq/1" fmq
fetch "$HI/graphics/common/aidl/aidl_api/android.hardware.graphics.common/4" graphics
fetch "$FN/include_cpp" binder_cpp
fetch "$FN/include_platform" binder_platform
D="provider device common metadata hwcommon fmq graphics"
if [ ! -f "$A/gen/.done" ]; then
  rm -rf "$A/gen"
  "$AIDL" --lang=ndk --structured --stability=vintf $(for d in $D; do echo "-I$A/$d"; done) \
    -o "$A/gen/src" -h "$A/gen/include" $(for d in $D; do find "$A/$d" -name '*.aidl'; done)
  touch "$A/gen/.done"
fi
O=$WORK/camera-host; mkdir -p "$O"
CXX="$T/aarch64-linux-android35-clang++"
FL="-O2 -std=c++17 -fPIE -I$A/gen/include -I$A/binder_cpp -I$A/binder_platform -I$REPO/src/camera-bridge -Wno-deprecated-declarations"
# Our callbacks (ICameraDeviceCallback) must be VINTF binders, or the vendor HAL may not call them
# ("Cannot do a user transaction on a system stability binder ... in a vendor stability context"): the stubs
# mark them so only with BINDER_STABILITY_SUPPORT (platform builds). AIBinder_markVintfStability comes from
# platform_shim.cpp (dlsym: the NDK's libbinder_ndk stub does not export it).
FL="$FL -DBINDER_STABILITY_SUPPORT -include android/binder_stability.h"
objs=""
for f in $(find "$A/gen/src" -name '*.cpp') "$REPO"/src/camera-bridge/*.cpp; do
  o="$O/$(echo "${f#$A/gen/src/}" | sed "s#^$REPO/##; s#/#_#g").o"
  [ "$o" -nt "$f" ] && [ "$o" -nt "$REPO/src/camera-bridge/hal_camera.h" ] && [ "$o" -nt "$0" ] || $CXX $FL -c "$f" -o "$o" &
  objs="$objs $o"
  while [ "$(jobs -r | wc -l)" -ge "$(nproc)" ]; do sleep 0.1; done
done
wait
mkdir -p "$REPO/prebuilt/runtime/bin"
$CXX -static-libstdc++ -pie -o "$REPO/prebuilt/runtime/bin/hmos-camera" $objs -lbinder_ndk -lnativewindow -ldl -llog
"$T/llvm-strip" "$REPO/prebuilt/runtime/bin/hmos-camera"
echo "hmos-camera rebuilt"

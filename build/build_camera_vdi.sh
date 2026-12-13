#!/bin/bash
# build_camera_vdi.sh: HarmonyOS' camera VDI (src/camera/hmos_camera_vdi.cpp), the guest end of the camera
# bridge. Goes into patches/47-camera as lib64/libcamera_external_usb_camera.so, the VDI camera_host loads
# (vdiLibList of /vendor/etc/hdfconfig/camera_host_config.hcb).
#
# Needs: OH_SRC (fetch_oh_sources.sh: drivers_peripheral, drivers_interface, graphic_graphic_surface, hdf_core,
# commonlibrary_c_utils, communication_ipc, hiviewdfx_hilog), SYSROOT (make_sysroot.sh), and HarmonyOS 7's own
# libsurface/libutils/libbuffer_producer_sequenceable from the image (H7_LIBS, a system/lib64 tree): the
# Surface classes changed shape after OpenHarmony 5, so the link is against the real ones. No RTTI: HarmonyOS 7's
# libutils exports no typeinfo (OHOS::RefBase's would be an unresolved import).
set -e
. "$(dirname "$0")/env.sh"
O=$OH_SRC; S=$REPO/src
: "${H7_LIBS:=$HOME/hmos-build/work-img7/system_tree/system/system/lib64}"
B=$WORK/camera-vdi; mkdir -p "$B"
L=$B/libs; mkdir -p "$L"
for f in libsurface.z.so libutils.z.so libbuffer_producer_sequenceable_1.0.z.so libipc_core.z.so libhilog.so libsync_fence.z.so; do
  p=""  # the chipset SDK copies (libutils also exists as an ArkTS module of the same name)
  for d in chipset-sdk-sp chipset-sdk chipset-pub-sdk platformsdk ndk .; do
    [ -f "$H7_LIBS/$d/$f" ] && { p=$H7_LIBS/$d/$f; break; }
  done
  [ -n "$p" ] && cp -f "$p" "$L/"
done
for f in libsurface.z.so libutils.z.so libbuffer_producer_sequenceable_1.0.z.so libhilog.so; do
  [ -f "$L/$f" ] || { echo "missing $f under H7_LIBS=$H7_LIBS" >&2; exit 1; }
done

INC="-I$S/camera -I$S/camera-bridge \
 -I$O/drivers_peripheral/camera/vdi_base/interfaces \
 -I$O/drivers_interface/camera/sequenceable/buffer_producer \
 -I$O/graphic_graphic_surface/interfaces/inner_api/surface \
 -I$O/graphic_graphic_surface/interfaces/inner_api/utils \
 -I$O/graphic_graphic_surface/interfaces/inner_api/common \
 -I$O/graphic_graphic_surface/interfaces/inner_api \
 -I$O/commonlibrary_c_utils/base/include \
 -I$O/communication_ipc/interfaces/innerkits/ipc_core/include \
 -I$O/hdf_core/interfaces/inner_api/hdi -I$O/hdf_core/interfaces/inner_api/hdi/base \
 -I$O/hdf_core/interfaces/inner_api/host/uhdf -I$O/hdf_core/interfaces/inner_api/utils \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/core -I$O/hdf_core/interfaces/inner_api/ipc \
 -I$O/hiviewdfx_hilog/interfaces/native/innerkits/include \
 -I$O/third_party_bounds_checking_function/include"
# graphic_surface's headers want a few more directories in some versions; add whichever exist
for d in $(find "$O/graphic_graphic_surface" -path '*/interfaces/inner_api/*' -type d 2>/dev/null); do INC="$INC -I$d"; done

ohos-clang++ -std=c++17 -O2 -fPIC -fvisibility=hidden -fno-rtti -Wno-everything $INC \
  -c "$S/camera/hmos_camera_vdi.cpp" -o "$B/vdi.o"
ohos-clang++ -shared -o "$B/libcamera_external_usb_camera.so" "$B/vdi.o" \
  -Wl,-soname,libcamera_external_usb_camera.so -L"$L" \
  -l:libsurface.z.so -l:libutils.z.so -l:libbuffer_producer_sequenceable_1.0.z.so -l:libhilog.so -lc++ -lc
llvm-strip "$B/libcamera_external_usb_camera.so"
mkdir -p "$REPO/patches/47-camera/files/lib64"
cp "$B/libcamera_external_usb_camera.so" "$REPO/patches/47-camera/files/lib64/"
echo "camera VDI: $REPO/patches/47-camera/files/lib64/libcamera_external_usb_camera.so"

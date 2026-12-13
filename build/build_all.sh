#!/bin/bash
# Rebuild every binary of the repository from src/.
#   build/build_all.sh <hmos2galaxys24u work folder>     (for the sysroot libraries: <work>/ota/*.img)
set -e
D=$(dirname "$0")
bash "$D/build_static.sh"
bash "$D/build_ndk.sh"
bash "$D/fetch_oh_sources.sh"
bash "$D/make_sysroot.sh" "${1:?usage: build_all.sh <hmos2galaxys24u work folder>}"
bash "$D/build_ohos.sh"
[ -n "$IAMLIBS" ] && bash "$D/build_iam.sh" || echo "IAMLIBS not set: PIN lock libraries (patch 46) kept as built by hmos2sweet"
[ -d "${MESA_SRC:-$D/work/mesa}" ] && bash "$D/build_mesa.sh" || echo "MESA_SRC not set: Mesa prebuilt kept"
[ -n "$S24U_KERNEL" ] && bash "$D/build_kmod.sh" || echo "S24U_KERNEL not set: build hmos_compat.ko with build/build_kmod.sh"

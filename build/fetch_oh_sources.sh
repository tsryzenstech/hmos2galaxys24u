#!/bin/bash
# OpenHarmony sources needed by the userspace components (headers + HUKS core).
#   REPOS="..." limits the list (the HUKS and OpenSSL trees are only needed to rebuild patch 21).
set -e
. "$(dirname "$0")/env.sh"
# HarmonyOS 5.x implements the VDI interfaces of OpenHarmony 5.0.x (5.1 changed the composer VDI: FastPresent,
# UpdateHardwareCursor), so the headers come from 5.0.3 (TAG= to override)
: "${TAG:=OpenHarmony-v5.0.3-Release}"
: "${REPOS:=drivers_interface drivers_peripheral hdf_core graphic_graphic_surface commonlibrary_c_utils \
communication_ipc hiviewdfx_hilog hiviewdfx_hitrace third_party_libdrm third_party_bounds_checking_function \
security_huks third_party_openssl}"
mkdir -p "$OH_SRC"; cd "$OH_SRC"
for r in $REPOS; do
  [ -d "$r/.git" ] && continue
  rm -rf "$r"
  # GitHub's mirror first (gitee often breaks shallow clones: "invalid index-pack output"); on GitHub
  # hdf_core is called drivers_hdf_core
  gh=$r; [ "$r" = hdf_core ] && gh=drivers_hdf_core
  git clone -q --depth 1 -b "$TAG" "https://github.com/openharmony/$gh.git" "$r" ||
    git clone -q --depth 1 -b "$TAG" "https://gitee.com/openharmony/$r.git" "$r"
done
echo "OpenHarmony sources in $OH_SRC"

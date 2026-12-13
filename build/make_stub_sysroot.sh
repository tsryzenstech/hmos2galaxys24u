#!/bin/bash
# A HarmonyOS sysroot without a HarmonyOS OTA: the headers and crt objects of build/sysroot-base.tar.xz plus
# EMPTY stub libraries with the sonames of the real ones (libc.so, libc++.so, libhilog.so, libutils.z.so, ...).
# Libraries linked against it get the right DT_NEEDED entries; their imports are resolved on the phone by
# the real libraries. ohos-clang then allows undefined symbols (HMOS_STUB_SYSROOT=1), and build_ohos.sh
# compares every library's imports with hmos2sweet's builds made against the real libraries
# (build/check_imports.py) instead of build/check_syms.sh.
#
#   build/make_stub_sysroot.sh && HMOS_STUB_SYSROOT=1 build/build_ohos.sh
#
# With an OTA at hand, build/make_sysroot.sh <work> is the real thing; relink with it before a release.
set -e
. "$(dirname "$0")/env.sh"
LIBS="ld-musl-aarch64.so.1 libc.so libc++.so libbegetutil.z.so libcrypto_openssl.z.so libdisplay_buffer_hdi_impl.z.so
 libdisplay_composer_hdi_impl_1.2.z.so libdmabufheap.z.so libdrm.so libgraphic_utils.z.so libhdf_ipc_adapter.z.so
 libhdf_utils.z.so libhdi.z.so libhilog.so libhitrace_meter.so libipc_core.z.so libipc_single.z.so libnative_window.so
 libsamgr_proxy.z.so libsec_shared.z.so libshared_libz.z.so libsurface.z.so libsync_fence.z.so libutils.z.so
 libhdf_host.z.so"
rm -rf "$SYSROOT"; mkdir -p "$SYSROOT"
tar -xJf "$REPO/build/sysroot-base.tar.xz" -C "$SYSROOT"
for l in $LIBS; do
  clang --target=aarch64-linux-ohos -shared -nostdlib -fuse-ld=lld -Wl,-soname,"$l" -o "$SYSROOT/usr/lib/$l" -x c /dev/null
done
for l in libz.so libm.so libdl.so libpthread.so librt.so; do
  [ -e "$SYSROOT/usr/lib/$l" ] || ln -sf libc.so "$SYSROOT/usr/lib/$l"
done
touch "$SYSROOT/.stub"
echo "stub sysroot ready: $SYSROOT (export HMOS_STUB_SYSROOT=1 for build_ohos.sh)"

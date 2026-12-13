#!/bin/bash
# Mesa 26.1 (gallium freedreno on kgsl, OHOS EGL platform) -> patches/11-gpu-mesa/files.
# MESA_SRC: github.com/lfdevs/mesa-for-android-container, branch dev/adreno-main at 409cc471f2a3 (26.1.0-devel,
# the last 26.1 commit there): the only tree with the gallium KGSL backend (src/freedreno/drm/kgsl).
# src/mesa/0001-*.patch adds the OHOS EGL platform and drops the VPC_UNKNOWN_CNTL write that the A7xx KGSL
# protects (docs/BUILDING.md).
# Needs: meson >= 1.4, ninja, python3-mako, python3-yaml, glslang (host), bison, flex.
# --wrap-mode=nofallback: no libarchive/libxml2 subprojects (they serve the freedreno debug tools only)
set -e
. "$(dirname "$0")/env.sh"
O=$OH_SRC; M=$WORK/mesa-build; mkdir -p "$M/pc"
cd "$MESA_SRC"
[ -f src/egl/drivers/dri2/platform_ohos.c ] || patch -p1 -N --no-backup-if-mismatch < "$REPO/src/mesa/0001-mesa-ohos-platform-for-sweet.patch"
pc() { printf 'Name: %s\nDescription: %s\nVersion: %s\nLibs: -L%s -l%s\nCflags: %s\n' "$1" "$1" "$2" "$SYSROOT/usr/lib" "$3" "$4" > "$M/pc/$1.pc"; }
pc libdrm 2.4.120 drm "-I$O/third_party_libdrm -I$O/third_party_libdrm/include/drm"
pc libhilog 1.0 hilog "-I$O/hiviewdfx_hilog/interfaces/native/innerkits/include"
pc libsurface 1.0 surface.z "-I$O/graphic_graphic_surface/interfaces/inner_api/surface -I$O/graphic_graphic_surface/interfaces/inner_api/utils -I$O/drivers_peripheral/display/interfaces/include -I$O/graphic_graphic_surface/interfaces/inner_api/common"
pc zlib 1.2.13 shared_libz.z "-I$SYSROOT/usr/include"
cat > "$M/cross.ini" <<EOC
[binaries]
c = '$REPO/build/ohos-clang'
cpp = '$REPO/build/ohos-clang++'
ar = 'llvm-ar'
strip = 'llvm-strip'
pkgconfig = 'pkg-config'
[built-in options]
c_args = ['-O2', '-fno-emulated-tls', '-Wno-error', '-Wno-int-conversion', '-Wno-incompatible-function-pointer-types']
cpp_args = ['-O2', '-fno-emulated-tls', '-Wno-error']
c_link_args = ['-Wl,--no-undefined', '-Wl,--undefined-version', '$SYSROOT/usr/lib/libc.so']
cpp_link_args = ['-Wl,--no-undefined', '-Wl,--undefined-version', '$SYSROOT/usr/lib/libc++.so', '$SYSROOT/usr/lib/libc.so']
[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$M/pc'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
EOC
# HarmonyOS 7 kills app processes that call kcmp (seccomp SIGSYS, seen in SceneBoard): -Dallow-kcmp=disabled
# switches os_same_file_description to the epoll fallback without touching Mesa sources
meson setup "$M/b" --cross-file "$M/cross.ini" --buildtype=release --wrap-mode=nofallback -Dplatforms=ohos -Degl-native-platform=ohos \
  -Dandroid-stub=false -Dgallium-drivers=freedreno,softpipe -Dvulkan-drivers= -Dfreedreno-kmds=kgsl \
  -Dgles1=enabled -Dgles2=enabled -Dopengl=false -Dgbm=disabled -Dglx=disabled -Degl=enabled -Dllvm=disabled -Dallow-kcmp=disabled \
  --reconfigure 2>/dev/null || meson setup "$M/b" --cross-file "$M/cross.ini" --buildtype=release --wrap-mode=nofallback -Dplatforms=ohos \
  -Degl-native-platform=ohos -Dandroid-stub=false -Dgallium-drivers=freedreno,softpipe -Dvulkan-drivers= \
  -Dfreedreno-kmds=kgsl -Dgles1=enabled -Dgles2=enabled -Dopengl=false -Dgbm=disabled -Dglx=disabled -Degl=enabled -Dllvm=disabled -Dallow-kcmp=disabled
ninja -C "$M/b"
F=$REPO/patches/11-gpu-mesa/files/lib64/chipsetsdk
llvm-strip -o "$F/libEGL_impl.so" "$(find "$M/b" -name 'libEGL.so*' -type f | head -1)"
llvm-strip -o "$F/libGLESv1_impl.so" "$(find "$M/b" -name 'libGLESv1_CM.so*' -type f | head -1)"
llvm-strip -o "$F/libGLESv2_impl.so" "$(find "$M/b" -name 'libGLESv2.so*' -type f | head -1)"
cp "$F/libGLESv2_impl.so" "$F/libGLESv3_impl.so"
G=$(find "$M/b" -name 'libgallium-*.so' -type f | head -1)
# libEGL needs the gallium library by its versioned name (libgallium-<version>.so): keep only this build's
rm -f "$F"/libgallium-*.so
llvm-strip -o "$F/$(basename "$G")" "$G"
python3 - "$REPO/patches/11-gpu-mesa/patch.json" "$(basename "$G")" <<'PY'
import json, re, sys
p, name = sys.argv[1], sys.argv[2]
j = json.load(open(p))
for f in j["vendor_files"]:
    for k in ("src", "dst"):
        f[k] = re.sub(r"libgallium-[^/]*\.so$", name, f[k])
open(p, "w", newline="\n").write(json.dumps(j, indent=2) + "\n")
PY
echo "Mesa -> $F ($(basename "$G"))"

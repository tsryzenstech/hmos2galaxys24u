#!/bin/bash
# hmos_compat.ko for the phone's kernel (the bootloader stays locked: One UI's kernel is not replaced, the
# module is loaded by hmos-host at the switch). docs/BUILDING.md, "Il modulo kernel".
#
#   S24U_KERNEL   a built kernel tree with Module.symvers: AOSP kernel/common android14-6.1 (gki_defconfig)
#                 is enough, the KMI symbols have the same CRCs as Samsung's GKI kernel; or Samsung's source
#   KOUT          its output folder (default: the tree itself)
#   KRELEASE      the phone's `uname -r` (default: S928BXXU6EZIF's, from OneOS' notes)
#
# After the build: every imported symbol must be in GKI's symbol lists (android/abi_gki_aarch64*) and every
# function hooked or looked up must be in System.map, or the module would not load / not work.
# The kernel tree must be configured like the phone's (adb shell su -c "cat /proc/config.gz" | zcat > .config,
# then olddefconfig with TRIM_UNUSED_KSYMS off) and built with pahole in PATH: with BTF off, struct module
# is 64 bytes smaller than Samsung's, the CRC of module_layout differs and forcing it crashes the kernel in
# mod_sysfs_setup (seen on the phone, 2026-11-20).
set -e
. "$(dirname "$0")/env.sh"
KOUT=${KOUT:-$S24U_KERNEL}
KRELEASE=${KRELEASE:-6.1.162-android14-11-34343818-abS928BXXU6EZIF}
[ -f "$KOUT/Module.symvers" ] || { echo "no Module.symvers in $KOUT: build the kernel first (docs/BUILDING.md)"; exit 1; }
M="$WORK/hmos_compat"; rm -rf "$M"; cp -r "$REPO/src/kmod/hmos_compat" "$M"
U="$KOUT/include/generated/utsrelease.h"
cp "$U" "$U.hmos-orig"
trap 'mv -f "$U.hmos-orig" "$U"' EXIT
echo "#define UTS_RELEASE \"$KRELEASE\"" > "$U"   # vermagic = the phone's kernel release
make -s -C "$S24U_KERNEL" O="$KOUT" ARCH=arm64 LLVM=1 HOSTCC=gcc HOSTCXX=g++ W=1 M="$M" modules

bad=0
if ls "$S24U_KERNEL"/android/abi_gki_aarch64* >/dev/null 2>&1; then
  cat "$S24U_KERNEL"/android/abi_gki_aarch64 "$S24U_KERNEL"/android/abi_gki_aarch64_* 2>/dev/null |
    sed 's/^ *//' | grep -v '^\[' | grep -v '^#' | sort -u > "$M/kmi.txt"
  llvm-nm -u "$M/hmos_compat.ko" | awk '{print $2}' | sort > "$M/imports.txt"
  out=$(comm -23 "$M/imports.txt" "$M/kmi.txt")
  [ -z "$out" ] || { echo "imports not in GKI's KMI (they would not resolve on the phone):"; echo "$out"; bad=1; }
  echo "imports: $(wc -l < "$M/imports.txt"), all checked against the KMI symbol lists"
fi
if [ -f "$KOUT/System.map" ]; then
  awk '{print $3}' "$KOUT/System.map" | sort -u > "$M/sysmap.txt"
  for s in $(grep -oE 'lookup\("[A-Za-z0-9_]+"\)|RESOLVE\([a-z_]+, "[A-Za-z0-9_]+"\)|symbol_name = "[A-Za-z0-9_]+"' \
             "$M/hmos_compat.c" | grep -oE '"[A-Za-z0-9_]+"' | tr -d '"' | sort -u); do
    grep -qx "$s" "$M/sysmap.txt" || { echo "not in System.map: $s"; bad=1; }
  done
fi
if [ -n "$PHONE_KMODS" ]; then
  # the phone's own modules carry its CRCs: every symbol both import must agree (module_layout above all)
  python3 - "$M/hmos_compat.ko" "$PHONE_KMODS" <<'PY' || bad=1
import importlib.util, os, sys
spec = importlib.util.spec_from_file_location("fm", os.path.join(os.environ["REPO"], "build/fix_modversions.py"))
fm = importlib.util.module_from_spec(spec); spec.loader.exec_module(fm)
ours = {n: c for _, c, n in fm.versions(open(sys.argv[1], "rb").read())}
phone = {}
for f in os.listdir(sys.argv[2]):
    if f.endswith(".ko"):
        for _, c, n in fm.versions(open(os.path.join(sys.argv[2], f), "rb").read()):
            phone[n] = c
diff = [n for n in ours if n in phone and phone[n] != ours[n]]
print("CRCs checked against the phone's modules: %d equal, %d different %s" % (
    sum(1 for n in ours if n in phone) - len(diff), len(diff), " ".join(diff)))
sys.exit(1 if diff else 0)
PY
fi
[ $bad = 0 ] || { echo "hmos_compat.ko NOT installed"; exit 1; }
mkdir -p "$REPO/prebuilt/runtime/lib/modules"
llvm-strip --strip-debug -o "$REPO/prebuilt/runtime/lib/modules/hmos_compat.ko" "$M/hmos_compat.ko"
echo "hmos_compat.ko built for $KRELEASE"

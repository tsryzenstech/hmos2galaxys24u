#!/usr/bin/env python3
"""Check the imports of libraries linked against the stub sysroot (build/make_stub_sysroot.sh).

Every undefined dynamic symbol must exist on the phone. The reference is hmos2sweet's build of the same
library, made against the real HarmonyOS libraries ($REF_PATCHES, default ~/hmos2sweet/patches): what it
imported exists. A symbol that only the new build imports must be a musl/libc function (declared in the
sysroot's C headers); a new C++ or HarmonyOS symbol is reported as an error.

  build/check_imports.py <patches folder>
"""
import os
import re
import subprocess
import sys

P = sys.argv[1]
REF = os.environ.get("REF_PATCHES", os.path.expanduser("~/hmos2sweet/patches"))
SYSROOT = os.environ.get("SYSROOT", "")
LIBS = {
    "10-display/files/lib64/libdisplay_composer_vdi_impl.z.so": None,
    "10-display/files/lib64/libdisplay_buffer_vdi_impl.z.so": None,
    "31-audio/files/lib64/libaudio_primary_impl.z.so": None,
    "35-bluetooth/files/lib64/libbt_vendor.z.so": None,
    "39-sensors-hal/files/lib64/libhdi_sensor_impl.z.so": None,
    "42-ril/files/lib64/libril_msgtransfer.z.so": None,
    "44-gnss/files/lib64/vendorGnssAdapter.so": None,
}


def nm(path, *args):
    out = subprocess.run(["llvm-nm", "-D", *args, path], capture_output=True, text=True, check=True).stdout
    return {l.split()[-1] for l in out.splitlines() if l.strip()}


def needed(path):
    out = subprocess.run(["llvm-readelf", "-d", path], capture_output=True, text=True, check=True).stdout
    return re.findall(r"Shared library: \[(.+?)\]", out)


headers = ""
inc = os.path.join(SYSROOT, "usr/include")
if os.path.isdir(inc):
    chunks = []
    for root, _, files in os.walk(inc):
        if "/c++" in root:
            continue
        for f in files:
            if f.endswith(".h"):
                with open(os.path.join(root, f), errors="replace") as fh:
                    chunks.append(fh.read())
    headers = "\n".join(chunks)

errors = 0
for rel in LIBS:
    path = os.path.join(P, rel)
    if not os.path.isfile(path):
        continue
    und = nm(path, "--undefined-only")
    ref_path = os.path.join(REF, rel.replace("/libbt_vendor", "/libbt_vendor"))
    ref = set()
    if os.path.isfile(ref_path):
        ref = nm(ref_path, "--undefined-only") | nm(ref_path, "--defined-only")
    new = sorted(und - ref)
    bad = [s for s in new if s.startswith("_Z") or not re.search(r"\b%s\s*\(" % re.escape(s), headers)]
    status = "ok" if not bad else "CHECK"
    print("%-60s %3d imports, %2d new (%s), NEEDED %s" % (rel, len(und), len(new), status, ",".join(needed(path))))
    for s in new:
        print("    %s %s" % ("!" if s in bad else " ", s))
    errors += len(bad)
if errors:
    print("%d imports not seen in hmos2sweet's builds and not libc: check them against the real libraries" % errors)
    sys.exit(1)

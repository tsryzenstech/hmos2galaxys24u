#!/usr/bin/env python3
"""Give hmos_compat.ko the symbol CRCs of the phone's own kernel.

Samsung's kernel is a GKI android14-6.1, but its CRCs are not all Google's: the first load on the phone
failed with "disagrees about version of symbol module_layout". The kernel modules already on the phone
(/vendor_dlkm, /system_dlkm, /vendor/lib/modules) carry, in their __versions sections, the CRC of every
kernel symbol they import, as this kernel computed it. This script collects them and rewrites the
__versions section of the module in place:

  - a symbol with a known phone CRC gets that CRC;
  - a symbol no phone module imports gets its name blanked: the kernel then finds no version for it, logs
    "no symbol version for ..." once and loads the module anyway (kernel/module/version.c);
  - module_layout must be known, or the module cannot load at all.

  build/fix_modversions.py <module.ko> <folder with the phone's .ko files>
"""
import os
import struct
import sys

ENTRY = 64  # struct modversion_info: unsigned long crc; char name[MODULE_NAME_LEN (56)]


def sections(data):
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError("not a little-endian ELF64 file")
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    hdrs = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]
    stroff = hdrs[shstrndx][4]
    out = {}
    for h in hdrs:
        end = data.index(b"\0", stroff + h[0])
        out[data[stroff + h[0]:end].decode()] = (h[4], h[5])  # offset, size
    return out


def versions(data):
    sec = sections(data).get("__versions")
    if not sec:
        return []
    off, size = sec
    res = []
    for i in range(size // ENTRY):
        crc, = struct.unpack_from("<Q", data, off + i * ENTRY)
        name = data[off + i * ENTRY + 8:off + (i + 1) * ENTRY].split(b"\0", 1)[0].decode()
        res.append((off + i * ENTRY, crc, name))
    return res


def main():
    mod, folder = sys.argv[1], sys.argv[2]
    phone = {}
    conflicts = set()
    for f in sorted(os.listdir(folder)):
        if not f.endswith(".ko"):
            continue
        with open(os.path.join(folder, f), "rb") as fh:
            try:
                for _, crc, name in versions(fh.read()):
                    if name in phone and phone[name] != crc:
                        conflicts.add(name)
                    phone[name] = crc
            except ValueError:
                continue
    if "module_layout" not in phone:
        sys.exit("no phone module carries module_layout's CRC: cannot fix")
    data = bytearray(open(mod, "rb").read())
    known = blanked = 0
    for off, crc, name in versions(bytes(data)):
        if name in phone and name not in conflicts:
            struct.pack_into("<Q", data, off, phone[name])
            known += 1
        else:
            # unknown to the phone's modules: no version check for it
            data[off + 8:off + ENTRY] = b"\0" * (ENTRY - 8)
            blanked += 1
            print("  no phone CRC for %s: left unversioned" % name)
    open(mod, "wb").write(bytes(data))
    print("%s: %d CRCs from the phone's %d modules' symbols, %d left unversioned%s" % (
        os.path.basename(mod), known, len(phone), blanked,
        (", %d conflicting ignored" % len(conflicts)) if conflicts else ""))


if __name__ == "__main__":
    main()

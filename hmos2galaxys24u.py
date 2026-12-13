#!/usr/bin/env python3
"""hmos2galaxys24u: HarmonyOS (from a full OTA) for the Samsung Galaxy S24 Ultra (SM-S928B), started by OneOS.

  python3 hmos2galaxys24u.py --ota update_full_base.zip --runtime --display-helper ~/OneOS/runtime/display/build/android

The S24 Ultra's bootloader stays locked: nothing is flashed. The output is what the OneOS fork imports for a
takeover session (session ABI 1): an image set (the patched HarmonyOS partitions) and a runtime package
(hmos-host, the kernel module and the bridges). Without --patches an interactive list lets you pick the
patches. See README.md. Fork of hmos2sweet (Redmi Note 10 Pro).
"""
import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from lib import builder, hwota, package, patches as patchlib  # noqa: E402
from lib.util import Fatal, step, info, warn, tool, human, rmtree  # noqa: E402

VERSION = "0.1"


def parse_args():
    ap = argparse.ArgumentParser(description="HarmonyOS full OTA -> Galaxy S24 Ultra image set for OneOS")
    ap.add_argument("--ota", help="HarmonyOS full OTA package (update_full_base.zip or update.bin)")
    ap.add_argument("--out", default="out", help="output folder (default: out)")
    ap.add_argument("--work", help="work folder for extracted images (default: <out>/../work)")
    ap.add_argument("--patches", help="comma separated patch list instead of the menu: 'defaults', 'all', "
                                      "'none' or ids/numbers, e.g. defaults,-50 or 10,11,12")
    ap.add_argument("--no-setup-wizard", action="store_true",
                    help="force the 'remove setup wizard' patch on")
    ap.add_argument("--keep-setup-wizard", action="store_true", help="force the 'remove setup wizard' patch off")
    ap.add_argument("--runtime", action="store_true",
                    help="also write the runtime package (hmos-runtime-*.tar.zst) for the OneOS fork")
    ap.add_argument("--display-helper", metavar="DIR",
                    help="folder with OneOS' display helper build (oneios-display, liboneios-display.so, "
                         "oneios-display.dex), put into the runtime package")
    ap.add_argument("--kmod", metavar="FILE", help="hmos_compat.ko built for your phone's kernel "
                                                   "(default: prebuilt/runtime/lib/modules/hmos_compat.ko)")
    ap.add_argument("--zstd-level", type=int, default=10, help="compression of the image set (default 10)")
    ap.add_argument("--no-pack", action="store_true", help="leave the image set as a folder (out/image)")
    ap.add_argument("--list", action="store_true", help="list the patches and exit")
    ap.add_argument("--keep-work", action="store_true", help="do not delete the work folder at the end")
    return ap.parse_args()


def pick(all_patches, spec):
    toggle = [p for p in all_patches if not p.required]
    sel = set()
    for tok in [t.strip() for t in spec.split(",") if t.strip()]:
        neg = tok.startswith("-")
        tok = tok.lstrip("-+")
        if tok == "defaults":
            ids = {p.id for p in toggle if p.default}
        elif tok == "all":
            ids = {p.id for p in toggle}
        elif tok == "none":
            sel = set()
            continue
        else:
            ids = {patchlib.match(all_patches, tok).id}
        sel = sel - ids if neg else sel | ids
    return sel


def main():
    a = parse_args()
    all_patches = patchlib.load()
    wizard = next((p for p in all_patches if p.id.endswith("remove-setup-wizard")), None)

    if a.list:
        for p in all_patches:
            flag = "required" if p.required else ("on " if p.default else "off")
            print("%-28s [%s] %s" % (p.id, flag, p.name))
        return 0
    if not a.ota and not a.runtime:
        print("--ota and/or --runtime is required (see --help)")
        return 2

    print("hmos2galaxys24u %s - HarmonyOS -> Galaxy S24 Ultra (SM-S928B), started by OneOS" % VERSION)
    out = os.path.abspath(a.out)
    if os.path.isdir(out) and os.listdir(out):
        out = out.rstrip("/\\") + "_" + time.strftime("%Y%m%d_%H%M%S")
        warn("output folder not empty, writing to %s" % out)
    os.makedirs(out, exist_ok=True)
    t0 = time.time()

    if a.runtime:
        step("Writing the runtime package")
        tool("zstd")
        package.runtime(out, a.display_helper, a.kmod)

    if a.ota:
        for t in ("extract.erofs", "mkfs.erofs", "fsck.erofs", "dump.erofs", "zstd"):
            tool(t)
        ota = hwota.HwOta(a.ota)
        info("OTA: %s, %d components" % (ota.version or "unknown version", len(ota.components)))
        if a.patches:
            selected = pick(all_patches, a.patches)
        elif sys.stdin.isatty():
            selected = patchlib.menu(all_patches, {p.id for p in all_patches if p.default and not p.required})
        else:
            selected = {p.id for p in all_patches if p.default and not p.required}
        if wizard and a.no_setup_wizard:
            selected.add(wizard.id)
        if wizard and a.keep_setup_wizard:
            selected.discard(wizard.id)
        chosen, added = patchlib.resolve(all_patches, selected)
        for pid in sorted(added):
            warn("%s switched on: needed by another selected patch" % pid)
        work = os.path.abspath(a.work or os.path.join(os.path.dirname(out), "work"))

        b = builder.Build(ota, work, out, chosen)
        b.check_built()
        b.extract_ota()
        b.build_vendor()
        b.build_system()
        b.build_sys_prod()
        b.copy_untouched()
        b.write_conf()

        summary = ["hmos2galaxys24u %s" % VERSION, "OTA: %s (%s)" % (os.path.basename(a.ota), ota.version or "?"),
                   "built: %s" % time.strftime("%Y-%m-%d %H:%M"), "", "patches:"]
        summary += ["  [%s] %s - %s" % ("x" if p in chosen else " ", p.id, p.name) for p in all_patches]
        with open(os.path.join(out, "BUILD_INFO.txt"), "w", newline="\n") as fh:
            fh.write("\n".join(summary) + "\n")
        if not a.no_pack:
            step("Packing the image set for OneOS")
            package.image_set(b.image_dir, out, ota.version, a.zstd_level)
            rmtree(b.image_dir)
        package.copy_tools(out)

        if a.keep_work:
            info("work folder kept as is: %s" % work)
        else:
            for d in ("vendor_tree", "system_tree", "sys_prod_tree", "tmp", "_one"):
                rmtree(os.path.join(work, d))
            info("extracted OTA images kept in %s/ota for the next run (delete it to free space)" % work)

    step("Done in %d min: %s" % ((time.time() - t0) / 60, out))
    info("In the OneOS fork: import the runtime and the image set ('I have the file'), then switch.")
    info("Back to One UI: Volume Up + Volume Down for 3 s, or power HarmonyOS off.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Fatal as e:
        print("\nERROR: %s" % e, file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        sys.exit(130)

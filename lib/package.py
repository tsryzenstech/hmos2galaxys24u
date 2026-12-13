"""The two files the OneOS fork imports (session ABI 1, OneOS oneos/interface.md):

  hmos-image-<version>.tar.zst     image set:  manifest.json + system.img, vendor.img, ... + hmos.conf
  hmos-runtime-<version>-arm64.tar.zst (+ .sha256)   runtime:  runtime.json + bin/hmos-host, bin/hmos-audio,
                                                     lib/modules/hmos_compat.ko (+ the display helper)

Plain tar (pax), regular files only, zstd with a window of at most 2^27 (--long=27), manifest first.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import tarfile
import time

from . import device
from .util import REPO, die, info, tool, human

SEGMENT = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._+-]*$")
RUNTIME_VERSION = "0.1.0"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 22), b""):
            h.update(chunk)
    return h.hexdigest()


def _check_name(rel):
    for seg in rel.split("/"):
        if not SEGMENT.match(seg):
            die("%s: not a name the OneOS fork accepts (segments [A-Za-z0-9_][A-Za-z0-9._+-]*)" % rel)


def _tar_zst(out, members, level):
    """members: [(name, bytes or path, mode)], written in order to a zstd-compressed pax tar."""
    zstd = tool("zstd")
    with open(out, "wb") as dst:
        proc = subprocess.Popen([zstd, "-q", "-T0", "-%d" % level, "--long=27", "-c"], stdin=subprocess.PIPE,
                                stdout=dst)
        with tarfile.open(fileobj=proc.stdin, mode="w|", format=tarfile.PAX_FORMAT) as tar:
            for name, src, mode in members:
                ti = tarfile.TarInfo(name)
                ti.mode = mode
                ti.mtime = int(time.time())
                ti.uid = ti.gid = 0
                ti.uname = ti.gname = "root"
                if isinstance(src, bytes):
                    import io
                    ti.size = len(src)
                    tar.addfile(ti, io.BytesIO(src))
                else:
                    ti.size = os.path.getsize(src)
                    with open(src, "rb") as fh:
                        tar.addfile(ti, fh)
        proc.stdin.close()
        if proc.wait() != 0:
            die("zstd failed writing %s" % out)


def image_set(image_dir, out_dir, ota_version, level=10):
    """Pack <image_dir> (images + hmos.conf) as the image set the fork imports."""
    files = []
    for name in sorted(os.listdir(image_dir)):
        p = os.path.join(image_dir, name)
        if os.path.isfile(p):
            _check_name(name)
            if os.path.getsize(p) > 16 << 30:
                die("%s is larger than 16 GiB, the fork's limit for one file" % name)
            info("sha256 %s (%s)" % (name, human(os.path.getsize(p))))
            files.append({"path": name, "size": os.path.getsize(p), "sha256": sha256(p)})
    version = re.sub(r"[^0-9A-Za-z._-]", "_", ota_version or "unknown")
    # no "name": the OneOS fork accepts a missing one, but refuses any value other than "oneios-image"
    # (Oneios.kt, OneiosManifests.parse); "os" is what hmos-host checks
    manifest = {
        "format": 1,
        "os": "HarmonyOS",
        "version": version,
        "build": version,
        "device": device.MODEL,
        "hmos2galaxys24u": {"codename": device.CODENAME, "runtime_min": RUNTIME_VERSION},
        "files": files,
    }
    out = os.path.join(out_dir, "hmos-image-%s.tar.zst" % version)
    members = [("manifest.json", (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)]
    members += [(f["path"], os.path.join(image_dir, f["path"]), 0o644) for f in files]
    info("packing %s (zstd -%d --long=27)" % (os.path.basename(out), level))
    _tar_zst(out, members, level)
    info("image set: %s, %s" % (out, human(os.path.getsize(out))))
    return out


RUNTIME_FILES = [
    # (published path, source relative to the repo, mode, required)
    ("bin/hmos-host", "prebuilt/runtime/bin/hmos-host", "0755", True),
    ("bin/hmos-audio", "prebuilt/runtime/bin/hmos-audio", "0755", False),
    ("bin/hmos-nfc", "prebuilt/runtime/bin/hmos-nfc", "0755", False),
    ("bin/hmos-fp", "prebuilt/runtime/bin/hmos-fp", "0755", False),
    # the camera bridge's host end (src/camera-bridge, build/build_camera_host.sh)
    ("bin/hmos-camera", "prebuilt/runtime/bin/hmos-camera", "0755", False),
    ("lib/modules/hmos_compat.ko", "prebuilt/runtime/lib/modules/hmos_compat.ko", "0644", True),
    # getpid() == 1 for HarmonyOS' init (One UI's kernel has no PID namespaces; src/host/hmos-pid1.c)
    ("lib/libhmos_pid1.so", "prebuilt/runtime/lib/libhmos_pid1.so", "0644", True),
]
# the OneOS fork starts runtime/bin/oneios-display as the display helper; it is OneOS' (runtime/display),
# not part of this repository: pass --display-helper with the folder of its build
DISPLAY_HELPER = [
    ("bin/oneios-display", "oneios-display", "0755"),
    ("bin/liboneios-display.so", "liboneios-display.so", "0755"),
    ("lib/oneios-display.dex", "oneios-display.dex", "0644"),
]


def runtime(out_dir, display_helper=None, kmod=None):
    members = []
    for rel, src, mode, required in RUNTIME_FILES:
        path = os.path.join(REPO, src)
        if rel.endswith(".ko") and kmod:
            path = kmod
        if not os.path.isfile(path):
            if required:
                die("%s is missing: %s (docs/BUILDING.md: %s)" % (
                    rel, path, "build/build_kmod.sh with the phone's kernel source" if rel.endswith(".ko")
                    else "build/build_static.sh"))
            info("not in this runtime: %s" % rel)
            continue
        members.append((rel, path, mode))
    if display_helper:
        for rel, name, mode in DISPLAY_HELPER:
            path = os.path.join(display_helper, name)
            if not os.path.isfile(path):
                die("display helper: %s not in %s" % (name, display_helper))
            members.append((rel, path, mode))
    else:
        info("no display helper (--display-helper): the session runs with a dark screen")
    files = []
    for rel, path, mode in members:
        _check_name(rel)
        files.append({"path": rel, "size": os.path.getsize(path), "sha256": sha256(path), "mode": mode})
    # no "name" (the fork refuses any value but "oneios-runtime"); the guest is told by "hmos2galaxys24u"
    manifest = {
        "format": 1,
        "hmos2galaxys24u": {"guest": "HarmonyOS", "device": device.MODEL},
        "version": RUNTIME_VERSION,
        "arch": "arm64",
        "session_abi": 1,
        "image_formats": [1],
        "xnuhost": "bin/hmos-host",
        "files": files,
    }
    name = "hmos-runtime-%s-arm64.tar.zst" % RUNTIME_VERSION
    out = os.path.join(out_dir, name)
    tar_members = [("runtime.json", (json.dumps(manifest, indent=2) + "\n").encode(), 0o644)]
    tar_members += [(rel, path, int(mode, 8)) for rel, path, mode in members]
    _tar_zst(out, tar_members, 19)
    if os.path.getsize(out) > 512 << 20:
        die("the runtime package is larger than 512 MiB")
    with open(out + ".sha256", "w", newline="\n") as fh:
        fh.write("%s  %s\n" % (sha256(out), name))
    info("runtime: %s (%s) and .sha256" % (out, human(os.path.getsize(out))))
    return out


def copy_tools(out_dir):
    for f in ("get_logs.sh", "get_logs.bat"):
        src = os.path.join(REPO, "flash", f)
        if os.path.isfile(src):
            shutil.copyfile(src, os.path.join(out_dir, f))
            if f.endswith(".sh"):
                os.chmod(os.path.join(out_dir, f), 0o755)

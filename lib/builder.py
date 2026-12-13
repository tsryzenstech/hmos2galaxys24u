"""Apply the selected patches to the OTA images and write the image set for the Galaxy S24 Ultra."""
import glob
import importlib.util
import json
import os
import shutil

from . import device, erofs
from .util import REPO, step, info, warn, die, mkdirs, human

PREBUILT = os.path.join(REPO, "prebuilt")
SUPER_PARTS = ["system", "vendor", "chip_prod", "sys_prod", "cust", "patch", "version", "preload"]
INIT_CFG = "etc/init/hmos2galaxys24u.cfg"


class Context:
    """What a patch hook gets: the trees being edited plus helpers."""

    def __init__(self, build, patch):
        self._b = build
        self.patch = patch
        self.device = device
        self.vendor = build.vendor
        self.work = build.work
        self.out = build.out
        self.images = build.images
        self.info = info
        self.warn = warn

    def system(self):
        return self._b.system_tree()

    def sys_prod(self):
        return self._b.sys_prod_tree()

    def image_file(self, part, path):
        """Read one file from an untouched OTA partition image (bytes or None)."""
        if part not in self.images:
            return None
        return erofs.read_file(self.images[part], path, os.path.join(self.work, "tmp"))

    def list_image_dir(self, part, path):
        """[(name, is_dir)] of a directory in an untouched OTA partition image."""
        if part not in self.images:
            return []
        return erofs.list_dir(self.images[part], path)

    def cat_image_file(self, part, path):
        """Small file from an untouched OTA partition image, read without extracting (bytes or None)."""
        if part not in self.images:
            return None
        return erofs.cat_file(self.images[part], path)

    def save_removed(self, rel_name, data):
        p = os.path.join(self.out, "removed", rel_name)
        mkdirs(os.path.dirname(p))
        with open(p, "wb") as fh:
            fh.write(data)

    def host_conf(self, key, value):
        """Set a key of the image set's hmos.conf (what hmos-host reads at the switch)."""
        self._b.add_conf(key, value)


class Build:
    def __init__(self, ota, work, out, patches):
        self.ota = ota
        self.work = mkdirs(work)
        self.out = mkdirs(out)
        self.image_dir = mkdirs(os.path.join(out, "image"))
        self.patches = patches
        self.images = {}
        self.vendor = None
        self._system = None
        self._sys_prod = None
        self.conf = {
            "hardware": device.CODENAME,
            "cmdline": device.CMDLINE,
            "data_size_mb": str(device.DATA_SIZE_MB),
            "netns": "own",
            "wifi": "0",
            "hdc_tcp": "0",
            "kmod_params": "vibrator=0",
            "host_binds": "",
            "init": "/bin/init --second-stage",
        }

    def add_conf(self, key, value):
        # list-like keys collect the values of every patch that sets them
        if key in ("host_binds", "sys_rw") and self.conf.get(key):
            self.conf[key] = (self.conf[key] + " " + value).strip()
        elif key == "kmod_params":
            params = dict(p.split("=", 1) for p in self.conf.get(key, "").split() if "=" in p)
            params.update(dict(p.split("=", 1) for p in value.split() if "=" in p))
            self.conf[key] = " ".join("%s=%s" % kv for kv in sorted(params.items()))
        else:
            self.conf[key] = value

    # ------------------------------------------------------------- checks
    def check_built(self):
        """Every file a patch installs must exist: some are built from src/ by build/*.sh."""
        missing = []
        for p in self.patches:
            for f in p["vendor_files"] or []:
                if f.get("optional"):
                    continue  # user-built / proprietary input: _apply_patch warns & skips if absent
                if not os.path.isfile(p.file(f["src"])):
                    missing.append("%s: %s" % (p.id, f["src"]))
        if missing:
            die("files not built yet (run build/build_ohos.sh, see docs/BUILDING.md):\n      "
                + "\n      ".join(missing))

    # ------------------------------------------------------------- inputs
    def extract_ota(self):
        step("Extracting the HarmonyOS OTA (%s)" % (self.ota.version or os.path.basename(self.ota.path)))
        names = [n for n in SUPER_PARTS if self.ota.has(n)]
        for need in ("system", "vendor"):
            if need not in names:
                die("the OTA has no %s image: not a full HarmonyOS phone package?" % need)
        self.images = self.ota.extract(names, mkdirs(os.path.join(self.work, "ota")))

    # ------------------------------------------------------------ vendor
    def build_vendor(self):
        step("Building vendor.img")
        self.vendor = erofs.Tree(self.images["vendor"], os.path.join(self.work, "vendor_tree"), "vendor")
        self.vendor.extract()
        init = {"jobs": [], "services": []}
        ueventd = []
        for p in self.patches:
            info("[%s] %s" % (p.id, p.name))
            self._apply_patch(p, init, ueventd)
        self._write_init(init)
        self._write_ueventd(ueventd)
        return self.vendor.build(os.path.join(self.image_dir, "vendor.img"))

    def _passthrough_twins(self, dst):
        """Same-named copies of a lib64/ library in lib64/passthrough and lib64/passthrough/indirect."""
        dst = dst.strip("/")
        if not dst.startswith("lib64/") or dst.startswith("lib64/passthrough/"):
            return []
        name = os.path.basename(dst)
        out = []
        for d in ("lib64/passthrough", "lib64/passthrough/indirect"):
            rel = d + "/" + name
            if rel != dst and self.vendor.exists(rel):
                out.append(rel)
        return out

    def _apply_patch(self, p, init, ueventd):
        v = self.vendor
        for d in p["vendor_dirs"] or []:
            v.add_dir(d["dst"], d.get("mode", "0755"), label_from=d.get("label_from", "firmware"))
        for f in p["vendor_files"] or []:
            if f.get("optional") and not os.path.isfile(p.file(f["src"])):
                warn("  skip %s (optional input %s not present - build it, see the patch README)"
                     % (f["dst"], f["src"]))
                continue
            if f.get("only_if_exists") and not v.exists(f["dst"]):
                info("  skip %s (not in this OTA)" % f["dst"])
                continue
            if f.get("if_vendor_has") and not glob.glob(v.path(f["if_vendor_has"])):
                continue
            if f.get("unless_vendor_has") and glob.glob(v.path(f["unless_vendor_has"])):
                continue
            v.add_file(p.file(f["src"]), f["dst"], f.get("mode", "0644"), label_from=f.get("label_from"),
                       uid=f.get("uid", 0), gid=f.get("gid", 2000))
            for twin in self._passthrough_twins(f["dst"]):
                # HarmonyOS 7 loads some HDI/GL libraries from lib64/passthrough[/indirect]
                # by absolute path: a copy left there would bypass the replacement
                v.add_file(p.file(f["src"]), twin, f.get("mode", "0644"), label_from=f.get("label_from"),
                           uid=f.get("uid", 0), gid=f.get("gid", 2000))
                info("  also replaced /vendor/%s" % twin)
        for l in p["vendor_symlinks"] or []:
            v.add_symlink(l["dst"], l["target"])
        for rel in p["vendor_remove"] or []:
            if v.remove(rel):
                info("  removed /vendor/%s" % rel)
        for rel, text in (p["vendor_text"] or {}).items():
            v.write(rel, text.encode("utf-8"))
        for m in p["markers"] or []:
            v.write(m, b"")
        for k, val in (p["host_conf"] or {}).items():
            self.add_conf(k, val)
        frag = p["init"] or {}
        for job in frag.get("jobs", []):
            init["jobs"].append(dict(job))
        init["services"] += frag.get("services", [])
        ueventd += p["ueventd"] or []
        if p["hook"]:
            spec = importlib.util.spec_from_file_location("hook_" + p.id.replace("-", "_"), p.file(p["hook"]))
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            mod.apply(Context(self, p))
        for rel in p["system_remove"] or []:
            s = self.system_tree()
            data_dir = os.path.join(self.out, "removed", "system", rel)  # removed/<partition>/<path>
            src = s.path(rel)
            if os.path.lexists(src):
                if os.path.isdir(src):
                    shutil.copytree(src, data_dir, symlinks=True, dirs_exist_ok=True)
                else:
                    mkdirs(os.path.dirname(data_dir))
                    shutil.copy2(src, data_dir)
                s.remove(rel)
                info("  removed /%s from system (saved in removed/)" % rel)
            else:
                warn("  /%s not in this system image" % rel)

    def _write_init(self, init):
        jobs = []
        index = {}
        for j in init["jobs"]:
            if j["name"] in index:
                index[j["name"]]["cmds"] += j["cmds"]
            else:
                j = {"name": j["name"], **({"condition": j["condition"]} if "condition" in j else {}),
                     "cmds": list(j["cmds"])}
                index[j["name"]] = j
                jobs.append(j)
        cfg = {"jobs": jobs, "services": init["services"]}
        self.vendor.write(INIT_CFG, json.dumps(cfg, indent=4) + "\n")
        info("init: %d jobs, %d services in /vendor/%s" % (len(jobs), len(init["services"]), INIT_CFG))

    def _write_ueventd(self, lines):
        if not lines:
            return
        rel = "etc/ueventd.config"
        if not self.vendor.exists(rel):
            warn("no /vendor/etc/ueventd.config: device node permissions left to the defaults")
            return
        cur = self.vendor.read(rel).decode(errors="replace")
        add = [l for l in lines if l.startswith("#") or l.split()[0] not in cur]
        if add:
            self.vendor.write(rel, (cur.rstrip("\n") + "\n\n" + "\n".join(add) + "\n").encode())

    # ------------------------------------------------------------ system & sys_prod
    def _lazy_tree(self, attr, part):
        tree = getattr(self, attr)
        if tree is None:
            if part not in self.images:
                die("the OTA has no %s image" % part)
            tree = erofs.Tree(self.images[part], os.path.join(self.work, part + "_tree"), part)
            tree.extract()
            setattr(self, attr, tree)
        return tree

    def system_tree(self):
        return self._lazy_tree("_system", "system")

    def sys_prod_tree(self):
        return self._lazy_tree("_sys_prod", "sys_prod")

    def build_system(self):
        if self._system is None:
            return None
        step("Building system.img")
        return self._system.build(os.path.join(self.image_dir, "system.img"))

    def build_sys_prod(self):
        if self._sys_prod is None:
            return None
        step("Building sys_prod.img")
        return self._sys_prod.build(os.path.join(self.image_dir, "sys_prod.img"))

    # ------------------------------------------------------------ others
    def copy_untouched(self):
        step("Copying the unchanged partitions")
        for n in SUPER_PARTS:
            dst = os.path.join(self.image_dir, n + ".img")
            if n in self.images and not os.path.exists(dst):
                try:
                    os.link(self.images[n], dst)
                except OSError:
                    shutil.copyfile(self.images[n], dst)
                info("%-10s %s" % (n, human(os.path.getsize(dst))))

    def write_conf(self):
        """hmos.conf: what hmos-host needs to start this image set (key=value, read at the switch)."""
        lines = ["# hmos2galaxys24u image set: read by hmos-host at the switch.",
                 "# Overrides go to <stage>/data/hmos.conf on the phone (they survive a new image set)."]
        lines += ["%s=%s" % kv for kv in self.conf.items()]
        with open(os.path.join(self.image_dir, "hmos.conf"), "w", newline="\n") as fh:
            fh.write("\n".join(lines) + "\n")
        info("hmos.conf: " + ", ".join("%s=%s" % (k, v) for k, v in self.conf.items() if k != "cmdline"))

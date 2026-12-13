"""Make the iSulad container engine (used by DroiTong / 卓易通 and 出境易 to run Android
apps) start on the Samsung kernel, which lacks the cgroup-v1 *devices* controller.

Root cause (verified on-device 2026-12-08): the S24U stock kernel (6.1, Android 14) is
built with `# CONFIG_CGROUP_DEVICE is not set` (and no pids controller) and runs cgroup v2
unified. On a genuine Huawei device iSulad relies on the cgroup-v1 devices controller:
  - `/system/etc/init/iSulad.cfg` boot job runs `mount cgroup none /sys/fs/cgroup/devices
    devices`, which returns EINVAL here (reproduced: `mount -t cgroup -o devices` → Invalid
    argument), so the boot job's container-cgroup setup fails; and
  - the Android system-container OCI specs (`hm_systemcontainer_config.json`,
    `systemcontainer_config.json`) carry a `linux.resources.devices` allow/deny list that
    lcr/runc cannot apply without the controller, so container start fails → DroiTong won't
    open.
The bootloader is locked (stock kernel, unchangeable), so the fix is userspace-only: drop
the devices-cgroup mount from iSulad.cfg and strip `linux.resources.devices` from the
container specs. Device access is then governed by the specs' /dev bind mounts + SELinux
(Android itself uses the eBPF device controller on this kernel, not cgroup-v1 devices).
The freezer + named-systemd v1 hierarchies are kept (verified they mount fine here).

NOTE: this clears the first hard blocker; full DroiTong bring-up still needs on-device
verification (isulad daemon start, the Android runtime, and any DroiTong version/attestation
gate) once HarmonyOS is hotswapped.
"""
import json

ISULAD_CFG = "system/etc/init/iSulad.cfg"
SC = "system/etc/virt_service/rgm_engine/isula/etc/default/isulad/systemcontainer_config.json"
HM_SC = "system/etc/virt_service/rgm_engine/isula/etc/default/isulad/hm_systemcontainer_config.json"


def _bind(ctx, src_rel, dst_abs):
    ctx.host_conf("host_binds", "@/vendor/%s:/%s" % (src_rel, dst_abs))


def _fix_isulad_cfg(ctx):
    data = ctx.cat_image_file("system", ISULAD_CFG)
    if data is None:
        ctx.info("  iSulad.cfg not found; skipping")
        return
    cfg = json.loads(data.decode("utf-8"))
    removed = 0
    for job in cfg.get("jobs", []):
        cmds = job.get("cmds")
        if not isinstance(cmds, list):
            continue
        kept = []
        for c in cmds:
            # drop the commands that touch the (absent) devices cgroup controller
            if "/sys/fs/cgroup/devices" in c:
                removed += 1
                continue
            kept.append(c)
        job["cmds"] = kept
    out = json.dumps(cfg, indent=4, ensure_ascii=False).encode("utf-8")
    ctx.vendor.write("etc/hmos/iSulad.cfg", out)
    _bind(ctx, "etc/hmos/iSulad.cfg", ISULAD_CFG)
    ctx.info("  iSulad.cfg: removed %d devices-cgroup cmd(s)" % removed)


def _strip_devices(ctx, img_path, out_name):
    data = ctx.cat_image_file("system", img_path)
    if data is None:
        ctx.info("  %s not found; skipping" % img_path)
        return
    spec = json.loads(data.decode("utf-8"))
    res = spec.get("linux", {}).get("resources")
    if isinstance(res, dict) and "devices" in res:
        n = len(res["devices"]) if isinstance(res["devices"], list) else 0
        del res["devices"]
        ctx.info("  %s: stripped linux.resources.devices (%d rules)" % (out_name, n))
    else:
        ctx.info("  %s: no linux.resources.devices to strip" % out_name)
    out = json.dumps(spec, indent=4, ensure_ascii=False).encode("utf-8")
    ctx.vendor.write("etc/hmos/%s" % out_name, out)
    _bind(ctx, "etc/hmos/%s" % out_name, img_path)


def apply(ctx):
    _fix_isulad_cfg(ctx)
    _strip_devices(ctx, SC, "systemcontainer_config.json")
    _strip_devices(ctx, HM_SC, "hm_systemcontainer_config.json")

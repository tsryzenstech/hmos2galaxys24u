"""Core upgrade helpers: sync native tokens into access_token.db before accesstoken_service starts."""
import json

AT_CFG = "system/etc/init/access_token.cfg"


def apply(ctx):
    data = ctx.cat_image_file("system", AT_CFG)
    if data is None:
        return
    try:
        cfg = json.loads(data.decode("utf-8"))
    except ValueError:
        ctx.warn("  could not parse /%s: native token DB sync skipped" % AT_CFG)
        return
    patched = False
    for job in cfg.get("jobs", []):
        if job.get("name") == "early-boot":
            cmds = job.get("cmds", [])
            cmd = "syncexec /vendor/bin/hmos-sync-tokens"
            if cmd not in cmds:
                idx = cmds.index("start accesstoken_service") if "start accesstoken_service" in cmds else 0
                cmds.insert(idx, cmd)
                patched = True
    if patched:
        ctx.vendor.write("etc/hmos/access_token.cfg", (json.dumps(cfg, indent=4) + "\n").encode("utf-8"))
        ctx.host_conf("host_binds", "@/vendor/etc/hmos/access_token.cfg:/%s" % AT_CFG)
        ctx.info("  early-boot: hmos-sync-tokens wired before accesstoken_service")

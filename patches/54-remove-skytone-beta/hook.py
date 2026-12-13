"""Remove SkyTone, HiSkyTone, FeedbackAssistant (BETA), and their service configs."""

import json

SYS_PROD_REMOVE_DIRS = (
    "variant/region_comm/china/app/SkyTone",
    "variant/region_comm/china/app/HiSkyTone",
    "variant/region_comm/china/app/FeedbackAssistant",
)

REMOVED_APP_DIRS = {
    "/sys_prod/variant/region_comm/china/app/SkyTone",
    "/sys_prod/variant/region_comm/china/app/HiSkyTone",
    "/sys_prod/variant/region_comm/china/app/FeedbackAssistant",
}

REMOVED_BUNDLES = {
    "com.huawei.hmos.skytone",
    "com.huawei.hmos.hiskytone",
    "com.huawei.hmos.fut",
}

SYSTEM_REMOVE_FILES = (
    "system/etc/init/skytone_service.cfg",
    "system/profile/skytone_service.json",
    "system/etc/hiview/betaclub.tar",
    "system/etc/hiview/betaclub.json",
    "system/etc/hiview/all_scene_beta_changelog.xml",
)


def _should_drop(entry):
    if not isinstance(entry, dict):
        return False
    return (
        entry.get("app_dir") in REMOVED_APP_DIRS
        or entry.get("bundleName") in REMOVED_BUNDLES
    )


def _prune_json_list(tree, rel):
    if not tree.exists(rel):
        return 0
    path = tree.path(rel)
    with open(path, "r", encoding="utf-8") as fh:
        data = json.load(fh)

    removed = 0
    if isinstance(data, dict) and isinstance(data.get("install_list"), list):
        orig = data["install_list"]
        kept = [item for item in orig if not _should_drop(item)]
        removed = len(orig) - len(kept)
        if removed:
            data["install_list"] = kept
    elif isinstance(data, list):
        kept = [item for item in data if not _should_drop(item)]
        removed = len(data) - len(kept)
        if removed:
            data = kept

    if removed:
        with open(path, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(data, fh, indent=2, ensure_ascii=False)
            fh.write("\n")
    return removed


def apply(ctx):
    sp = ctx.sys_prod()
    for rel in SYS_PROD_REMOVE_DIRS:
        if sp.remove(rel):
            ctx.info(f"  removed /sys_prod/{rel}")

    for rel in (
        "variant/region_comm/china/etc/app/install_list.json",
        "variant/region_comm/china/etc/app/install_list_capability.json",
        "variant/region_comm/china/etc/app/install_list_permissions.json",
    ):
        n = _prune_json_list(sp, rel)
        if n:
            ctx.info(f"  pruned {n} entry(ies) from /sys_prod/{rel}")

    sys_tree = ctx.system()
    for rel in SYSTEM_REMOVE_FILES:
        if sys_tree.remove(rel):
            ctx.info(f"  removed /{rel}")

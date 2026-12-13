"""Wire the Anbridge fusion NAPI backend, guest relay, and preinstalled AnbridgeHost HAP."""
import json
import os

INSTALL_LIST = "system/etc/app/install_list.json"


MODULE_NAPI = "system/lib64/module/libhmos_fusion_manager_napi.z.so"

# installd's code-signing library. HarmonyOS refuses to install any new bundle
# unless it can register the app's provisioning cert in the kernel code-sign driver
# (/dev/code_sign) via InstalldHostImpl::DeliverySignProfile. That driver is a
# HarmonyOS kernel feature absent on the Galaxy's retained Samsung kernel (temproot),
# so every install — including the boot-time scan of our preinstalled HAPs — fails
# with "delivery sign profile failed" (-773). The patch turns DeliverySignProfile
# into an immediate ERR_OK (`mov w0,#0; ret` at its entry), which is safe because that
# Samsung kernel does not enforce code signing at runtime either. See deveco/README and
# BACKEND.md. Only this one function is changed; the rest of installd is untouched.
#
# The patched library is NOT shipped (it would be a derivative of Huawei's proprietary
# libinstalls). Instead we derive it at build time from the OTA's OWN stock library:
# overwrite the 8 bytes at DeliverySignProfile's entry in place. INSTALLD_PATCH_OFF is a
# file offset specific to THIS OTA's libinstalls build; re-derive it for a different OTA
# (how: BACKEND.md). If the user drops an already-patched libinstalls.z.so in files/, it
# is used verbatim instead.
INSTALLD_LIB = "system/lib64/libinstalls.z.so"
INSTALLD_PATCH_OFF = 0xFBA14                                   # DeliverySignProfile entry (file offset)
INSTALLD_PATCH_BYTES = bytes((0x00, 0x00, 0x80, 0x52,          # mov w0, #0
                              0xC0, 0x03, 0x5F, 0xD6))          # ret

# BMS only (re)scans the /system/app preinstall dirs at boot when the *system
# fingerprint* changes (libbms.z.so: IsSystemFingerprintChanged / SaveSystemFingerprint).
# That fingerprint is built from const.comp.hl.product_base_version.real +
# const.product.software.version. They are static across our builds, so once BMS has
# booted a build it never re-scans /system/app again — which is why our preinstalled
# AnbridgeHost/AnbridgeLauncher HAPs were present in /system/app yet never registered
# as system apps (they stayed the non-system /data copies). HarmonyOS ERMS then redirects
# any launch of a *non-system* target (com.zhuoyi.appstore.lite) to AppGallery
# (ecological experience, sceneCode 12200), so DroiTong's hand-off dies. Appending a
# marker to product_base_version.real changes the fingerprint -> BMS re-runs the boot
# preinstall scan -> our HAPs install as isPreInstallApp/isSystemApp -> ERMS stops
# redirecting. The real value is read verbatim from this file at runtime.
# const.comp.hl.product_base_version.real lives in hw_defaults.para, but at runtime the
# effective copy is NOT sys_prod's: hmos.conf host_binds overlays /vendor/etc/hmos/
# hw_defaults.para onto /sys_prod/etc/param/hw_defaults.para (verified on-device: the
# mount for that path is backed by vendor.img). So the file that actually sets the BMS
# fingerprint is the VENDOR one. We bump every hw_defaults*.para carrying the key in BOTH
# the vendor tree (etc/hmos/, the one that wins) and the sys_prod tree (etc/param/, a
# harmless backup). NB: tree rels have NO partition-name prefix for vendor/sys_prod
# (unlike the system tree, whose rels start with "system/").
FP_KEY = "const.comp.hl.product_base_version.real="
FP_MARK = " anbridge1"  # bump token (string-compared by BMS; trailing so version parsers see the same prefix)


def apply(ctx):
    s = ctx.system()

    # 1. Replace the stock fusion NAPI *inside system.img* at the exact path the
    #    module loader resolves `@ohos:hmos_fusion_manager_napi` to.
    #
    #    A host_binds overlay (vendor .so -> /system/lib64/module/...) does NOT work:
    #    ArkTS apps such as DroiTong run in a sandbox with their own mount namespace
    #    that mounts /system fresh from the image, so hmos-host's global bind never
    #    reaches the app. Overwriting the file in the image is the only path every
    #    namespace sees. add_file keeps the stock file's existing SELinux label and
    #    fs_config (app-loadable) because the context entry already exists.
    napi_src = ctx.patch.file("files/lib64/libhmos_fusion_manager_napi.z.so")
    if os.path.isfile(napi_src) and s.exists(MODULE_NAPI):
        s.add_file(napi_src, MODULE_NAPI, mode="0644")
        ctx.info("  fusion NAPI replaced in system.img: /%s" % MODULE_NAPI)
    elif not s.exists(MODULE_NAPI):
        ctx.warn("  stock /%s not in this system image; NAPI not replaced" % MODULE_NAPI)
    else:
        ctx.warn("  files/lib64/libhmos_fusion_manager_napi.z.so missing; NAPI not replaced")

    # 1b. Make installd's code-sign profile delivery non-fatal (no /dev/code_sign on
    #     the Samsung kernel), so new bundles can be installed at all. Derived from the
    #     OTA's stock libinstalls (no proprietary blob shipped) - see patch_installd.
    patch_installd(ctx, s)

    # 2. Preinstall the signed HAPs into /system/app/<name> and register them:
    #    AnbridgeHost (the per-app window) and AnbridgeLauncher (bundle
    #    com.zhuoyi.appstore.lite: the "market" DroiTong opens once Android is ready).
    for name in ("AnbridgeHost", "AnbridgeLauncher"):
        preinstall_hap(ctx, s, name)

    # 3. Bump the BMS system fingerprint so the boot preinstall scan actually runs and
    #    registers the HAPs above as system apps (see FINGERPRINT_PARA note).
    bump_fingerprint(ctx)


def _bump_tree(ctx, tree, label):
    """Append FP_MARK to const.comp...base_version.real in every hw_defaults*.para of a
    tree. Returns (bumped, carried, total_with_key)."""
    root = tree.path("").rstrip("/")
    bumped = carried = found = 0
    for r, _dirs, files in os.walk(root):
        for fn in files:
            if not (fn.startswith("hw_defaults") and fn.endswith(".para")):
                continue
            rel = os.path.relpath(os.path.join(r, fn), root).replace(os.sep, "/")
            txt = tree.read(rel).decode("utf-8", "replace")
            out, changed, has_key = [], False, False
            for line in txt.splitlines():
                if line.startswith(FP_KEY):
                    has_key = True
                    if FP_MARK not in line:
                        line = line + FP_MARK
                        changed = True
                out.append(line)
            if not has_key:
                continue
            found += 1
            if changed:
                tree.write(rel, ("\n".join(out) + "\n").encode("utf-8"))
                bumped += 1
                ctx.info("  BMS fingerprint bumped in %s/%s" % (label, rel))
            else:
                carried += 1
    return bumped, carried, found


def bump_fingerprint(ctx):
    # The vendor copy is the one host-bound over /sys_prod/etc/param/hw_defaults.para at
    # runtime, so it is the one that actually sets the fingerprint; bump it first. Also
    # bump the sys_prod copy as a backup. (ctx.vendor is the vendor Tree; ctx.sys_prod() a method.)
    vb, vc, vf = _bump_tree(ctx, ctx.vendor, "vendor")
    sb, sc, sf = _bump_tree(ctx, ctx.sys_prod(), "sys_prod")
    if (vf + sf) == 0:
        ctx.warn("  %s not found in any hw_defaults*.para; fingerprint NOT bumped -> no rescan" % FP_KEY)
    elif (vb + sb) == 0:
        ctx.info("  BMS fingerprint already carries '%s' (vendor=%d sys_prod=%d file(s))" % (FP_MARK, vc, sc))
    else:
        ctx.info("  BMS fingerprint bumped (+='%s'): vendor=%d, sys_prod=%d file(s) -> boot preinstall rescan"
                 % (FP_MARK, vb, sb))


def patch_installd(ctx, s):
    """Neutralise InstalldHostImpl::DeliverySignProfile. Prefer a user-supplied patched
    libinstalls in files/; otherwise binary-patch the OTA's stock library in place."""
    shipped = ctx.patch.file("files/lib64/libinstalls.z.so")
    if os.path.isfile(shipped) and s.exists(INSTALLD_LIB):
        s.add_file(shipped, INSTALLD_LIB, mode="0644")
        ctx.info("  installd code-sign patch applied from files/: /%s" % INSTALLD_LIB)
        return
    if not s.exists(INSTALLD_LIB):
        ctx.warn("  stock /%s not in this system image; installd not patched" % INSTALLD_LIB)
        return
    data = bytearray(s.read(INSTALLD_LIB))
    end = INSTALLD_PATCH_OFF + len(INSTALLD_PATCH_BYTES)
    if len(data) < end or data[:4] != b"\x7fELF":
        ctx.warn("  /%s not the expected ELF (size/magic); installd NOT patched - "
                 "re-derive INSTALLD_PATCH_OFF for this OTA (BACKEND.md)" % INSTALLD_LIB)
        return
    if bytes(data[INSTALLD_PATCH_OFF:end]) == INSTALLD_PATCH_BYTES:
        ctx.info("  installd code-sign already neutralised in stock /%s" % INSTALLD_LIB)
        return
    data[INSTALLD_PATCH_OFF:end] = INSTALLD_PATCH_BYTES
    s.write(INSTALLD_LIB, bytes(data))
    ctx.info("  installd code-sign patched from OTA stock at 0x%x in /%s (DeliverySignProfile -> ERR_OK)"
             % (INSTALLD_PATCH_OFF, INSTALLD_LIB))


def preinstall_hap(ctx, s, name):
    hap_src = ctx.patch.file("files/%s.hap" % name)
    if not os.path.isfile(hap_src):
        ctx.warn("  files/%s.hap missing; install %s manually with bm install" % (name, name))
        return
    s.add_dir("system/app/%s" % name, mode="0755")
    s.add_file(hap_src, "system/app/%s/%s.hap" % (name, name), mode="0644")

    if s.exists(INSTALL_LIST):
        raw = s.read(INSTALL_LIST).decode("utf-8", "replace")
        try:
            data = json.loads(raw)
            items = data.get("install_list", [])
            app_dir = "/system/app/%s" % name
            if not any(e.get("app_dir", "") == app_dir for e in items):
                items.append({
                    "app_dir": app_dir,
                    "removable": True,
                })
                data["install_list"] = items
                s.write(INSTALL_LIST, json.dumps(data, indent="\t", ensure_ascii=False).encode("utf-8"))
                ctx.info("  %s registered in /%s" % (name, INSTALL_LIST))
        except ValueError:
            ctx.warn("  could not parse /%s to register %s" % (INSTALL_LIST, name))

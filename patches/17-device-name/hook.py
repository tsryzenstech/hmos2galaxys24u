"""Device name: Galaxy S24 Ultra instead of HUAWEI Pura 70.

Settings shows const.product.name, set in /sys_prod/etc/param/hw_defaults.para.
The model (const.product.model, Settings' "Model") becomes SM-S928B: HarmonyOS 7's
sys_prod does not set it, so it showed /system's default "ohos". Brand and
manufacturer stay Huawei's, because Huawei's services identify the device by them.

init reads the default parameters before its post-fs binds, so the copy is
bound over the original by hmos-host before init starts ('@' host_binds).
A device name already chosen in Settings (or stored by an earlier first boot)
is kept by HarmonyOS; rename it there, or start from a new data image.
"""
import re

PARA = "etc/param/hw_defaults.para"
COPY = "etc/hmos/hw_defaults.para"


def _rename(text, name, model, add):
    # const.product.name: the device name. const.product.model: Settings' "Model" (About phone); HarmonyOS 7's
    # sys_prod no longer sets it, so it was /system's default "ohos". model_alias would show instead of the model.
    new = re.sub(r"(?m)^const\.product\.model_alias=.*\n?", "", text)
    for key, val in (("const.product.name", name), ("const.product.model", model)):
        new, n = re.subn(r"(?m)^%s=.*$" % re.escape(key), "%s=%s" % (key, val), new)
        if not n and add:
            new = new.rstrip("\n") + "\n%s=%s\n" % (key, val)
    return new


def apply(ctx):
    data = ctx.image_file("sys_prod", PARA)
    if data is None:
        ctx.warn("  /sys_prod/%s not found: device name left alone" % PARA)
        return
    name = ctx.device.MARKET_NAME
    model = ctx.device.MODEL
    ctx.vendor.write(COPY, _rename(data.decode("utf-8"), name, model, True).encode("utf-8"))
    ctx.info("  const.product.name=%s, const.product.model=%s" % (name, model))
    # The customisation layer chosen by devmodel= (lib/device.py, for the wallpapers) has its own defaults,
    # loaded after the base ones: ALN-AL10P's names the device "HUAWEI Mate 60 RS | ULTIMATE DESIGN".
    devmodel = getattr(ctx.device, "CUST_DEVMODEL", None)
    if devmodel:
        vpara = "variant/hw_oem/%s/%s" % (devmodel, PARA)
        vdata = ctx.image_file("sys_prod", vpara)
        if vdata is None:
            ctx.warn("  /sys_prod/%s not found" % vpara)
            return
        vcopy = "etc/hmos/hw_defaults_%s.para" % devmodel
        ctx.vendor.write(vcopy, _rename(vdata.decode("utf-8"), name, model, False).encode("utf-8"))
        ctx.host_conf("host_binds", "@/vendor/%s:/sys_prod/%s" % (vcopy, vpara))
        ctx.info("  %s's defaults renamed too" % devmodel)

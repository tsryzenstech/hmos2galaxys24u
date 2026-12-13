"""Configure RIL dual-slot eSIM parameters on HarmonyOS 7."""
import re

PARA = "system/etc/param/telephony.para"


def apply(ctx):
    if not ctx.system().exists("system/lib64/liblpa_esim_service.z.so"):
        return
    data = ctx.cat_image_file("system", PARA)
    if data is None:
        return
    text = data.decode("utf-8", "replace")
    orig = text
    if re.search(r'^const\.telephony\.slotCount=', text, re.M):
        text = re.sub(r'^const\.telephony\.slotCount=.*$', "const.telephony.slotCount=2", text, flags=re.M)
    else:
        text += "\nconst.telephony.slotCount=2\n"
    if not re.search(r'^const\.ril\.esim_type=', text, re.M):
        if not text.endswith("\n"):
            text += "\n"
        text += "const.ril.esim_type=3\n"
    if text != orig:
        ctx.vendor.write("etc/hmos/telephony.para", text.encode("utf-8"))
        ctx.host_conf("host_binds", "@/vendor/etc/hmos/telephony.para:/%s" % PARA)
        ctx.info("  telephony.para: slotCount=2, const.ril.esim_type=3 (eSIM on slot 1)")

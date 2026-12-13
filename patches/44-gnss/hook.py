"""Unmute SuperPrivacy location default and set location switch_mode JSON for user 100."""
import re

PARA = "system/etc/param/super_privacy.para"
LOC_PARA = "system/etc/param/location.para"


def apply(ctx):
    data = ctx.cat_image_file("system", PARA)
    if data is not None:
        text = data.decode("utf-8", "replace")
        orig = text
        text = re.sub(
            r'^(persist\.super_privacy\.location_muted\s*=\s*).*$',
            r'\g<1>0',
            text,
            flags=re.M,
        )
        if text != orig:
            ctx.vendor.write("etc/hmos/super_privacy.para", text.encode("utf-8"))
            ctx.host_conf("host_binds", "@/vendor/etc/hmos/super_privacy.para:/%s" % PARA)
            ctx.info("  super_privacy.para: location_muted = 0")

    loc = ctx.cat_image_file("system", LOC_PARA)
    if loc is not None:
        text = loc.decode("utf-8", "replace")
        orig = text
        text = re.sub(
            r'^(persist\.location\.switch_mode\s*=\s*).*$',
            r'\g<1>{"100":1,"0":1}',
            text,
            flags=re.M,
        )
        if text != orig:
            ctx.vendor.write("etc/hmos/location.para", text.encode("utf-8"))
            ctx.host_conf("host_binds", "@/vendor/etc/hmos/location.para:/%s" % LOC_PARA)
            ctx.info('  location.para: switch_mode = {"100":1,"0":1}')

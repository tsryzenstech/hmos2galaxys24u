"""Default the UI + keyboard language to English (en-Latn-US); region stays CN.

The Celia keyboard has no image-level "default input language" of its own: it
follows the system language, which the China ROM ships as zh-Hans, so it comes up
in Chinese Pinyin. The keyboard HAP is signed (CeliaKeyboard.hap), so its defaults
cannot be edited without breaking its signature. The one image-side lever is the
global language default in i18n.para: set it to English and Celia defaults to the
Latin/English layout. This also makes the system UI English by default (the user can
still change the UI language in Settings while keeping the English keyboard). The
region (const.global.region=CN) is left alone so telephony/carrier behaviour is
unchanged. A language already stored by an earlier first boot is kept.
"""
import re

PARA = "system/etc/param/i18n.para"


def apply(ctx):
    data = ctx.cat_image_file("system", PARA)
    if data is None:
        ctx.info("  i18n.para not found; skipping")
        return
    text = data.decode("utf-8", "replace")
    orig = text
    text = re.sub(r'^(const\.global\.language\s*=\s*).*$', r'\g<1>en-Latn-US', text, flags=re.M)
    text = re.sub(r'^(const\.global\.locale\s*=\s*).*$', r'\g<1>en-Latn-US', text, flags=re.M)
    if text == orig:
        ctx.info("  i18n.para: language lines not found, unchanged")
        return
    ctx.vendor.write("etc/hmos/i18n.para", text.encode("utf-8"))
    ctx.host_conf("host_binds", "@/vendor/etc/hmos/i18n.para:/%s" % PARA)
    ctx.info("  i18n.para: default language = en-Latn-US (region stays CN)")

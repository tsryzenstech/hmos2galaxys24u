"""Display geometry for the Galaxy S24 Ultra panel (1440x3120, centred punch hole).

Takes the window manager config shipped in sys_prod and rewrites the values
that describe the screen, so other keys of newer HarmonyOS versions are kept.
Values come from lib/device.py (the cutout is estimated, not measured).
"""
import re

PATH = "etc/window/resources/display_manager_config.xml"


def apply(ctx):
    d = ctx.device
    values = {
        "dpi": str(d.DPI),
        "cutoutArea": d.CUTOUT_AREA,
        "defaultDisplayCutoutPath": d.CUTOUT_PATH,
        "curvedScreenBoundary": "0 0 0 0",
    }
    xml = ctx.image_file("sys_prod", PATH)
    if xml is None:
        ctx.warn("  /sys_prod/%s not found: geometry patch skipped" % PATH)
        return
    s = xml.decode("utf-8")
    for tag, val in values.items():
        if re.search(r"<%s>.*?</%s>" % (tag, tag), s, re.S):
            s = re.sub(r"<%s>.*?</%s>" % (tag, tag), "<%s>%s</%s>" % (tag, val, tag), s, flags=re.S)
        else:
            s = s.replace("</Configs>", "  <%s>%s</%s>\n</Configs>" % (tag, val, tag))
    s = re.sub(r'<isWaterfallDisplay enable="true"', '<isWaterfallDisplay enable="false"', s)
    s = s.replace("<Configs>", "<!-- hmos2galaxys24u: Galaxy S24 Ultra (%s) geometry -->\n<Configs>" % d.MODEL, 1)
    ctx.vendor.write("etc/hmos/display_manager_config.xml", s.encode("utf-8"))
    ctx.info("  display_manager_config.xml: dpi %d, centred cutout %s" % (d.DPI, d.CUTOUT_AREA))

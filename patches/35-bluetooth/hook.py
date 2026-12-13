"""Route Bluetooth A2DP through the software a2dp adapter instead of the primary offload stub."""
import re

CFG = "etc/audio/audio_policy_config.xml"


def apply(ctx):
    if not ctx.vendor.exists(CFG):
        return
    text = ctx.vendor.read(CFG).decode("utf-8", "replace")
    orig = text
    text = re.sub(r',\s*Bt_A2DP_Offload_Out\b', "", text)
    text = re.sub(r'\bBt_A2DP_Offload_Out\s*,\s*', "", text)
    text = re.sub(r'[ \t]*<device\b[^>]*\bname="Bt_A2DP_Offload_Out"[^/]*/>\s*\n?', "", text)
    if text != orig:
        ctx.vendor.write(CFG, text.encode("utf-8"))
        ctx.info("  audio_policy_config.xml: Bt_A2DP_Offload_Out stripped (use software a2dp_host)")

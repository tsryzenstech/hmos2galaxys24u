"""HarmonyOS 7 loads the GL driver from /vendor/lib64/passthrough in a linker namespace that
does not see /system/lib64/chipset-sdk. Mesa needs libdrm from there (Huawei's driver does not),
so the OTA's own libdrm.so is copied next to Mesa. HarmonyOS 5 (no passthrough GL) is left alone."""


def apply(ctx):
    v = ctx.vendor
    if not v.exists("lib64/passthrough/libEGL_impl.so") or v.exists("lib64/passthrough/libdrm.so"):
        return
    for path in ("system/lib64/chipset-sdk/libdrm.so", "lib64/chipset-sdk/libdrm.so"):
        data = ctx.image_file("system", path)
        if data:
            v.add_file(None, "lib64/passthrough/libdrm.so", "0644", data=data)
            ctx.info("  passthrough: libdrm.so copied from the OTA's /%s for Mesa" % path)
            return
    ctx.warn("passthrough GL without libdrm.so in the OTA's system: Mesa will not load")

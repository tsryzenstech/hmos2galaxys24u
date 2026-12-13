"""Force CN region/country identity across CCCS/GRS, Huawei ID, and system params."""

import struct

TEXT_VA_BIAS = 0x1000  # RX PT_LOAD vaddr - file offset for all four OHOS .z.so libraries


def _enc_branch(from_va, to_va, link=False):
    imm = (to_va - from_va) >> 2
    if not -(1 << 25) <= imm < (1 << 25):
        raise RuntimeError(f"branch out of range: {hex(from_va)} -> {hex(to_va)}")
    return (0x94000000 if link else 0x14000000) | (imm & 0x03FFFFFF)


def _grs_set_option_words(va):
    return [
        0x52886088,  # mov w8, #0x4304 (libc++ SSO len=2 + "CN")
        0x72a009c8,  # movk w8, #0x4e, lsl #16
        0xf90007e8,  # str x8, [sp, #8]
        _enc_branch(va + 12, va + 0x48),
    ]


BINARY_PATCHES = {
    "system/lib64/libcccs_countrycode_capi.z.so": [
        # GetSerCountryCode: populate homeCountryCode & registerCountryCode with "CN" SSO
        (0x2620, [0x6f00e400], [
            0x6f00e400,
            0x910003f9,
            0xf9001bff,
            0xad0083e0,
            0x3d8003e0,
            0x52886088,
            0x72a009c8,
            0xf90007e8,
            0xf90013e8,
        ]),
    ],
    "system/lib64/libhuaweiid_innerkits_ndk.z.so": [
        # GetHuaweiIDCountryCode: assign "CN\0" to both country strings, preserve userId
        (0x2727c, [0xd0ffff01], [
            0x5289c868,  # mov w8, #0x4e43 ("CN\0\0")
            0xb90003e8,  # str w8, [sp]
            0x91002280,  # add x0, x20, #8
            0x910003e1,  # add x1, sp, #0
            _enc_branch(0x2727c + 16, 0x3eaf0, link=True),
            0x91008280,  # add x0, x20, #0x20
            0x910003e1,  # add x1, sp, #0
            _enc_branch(0x2727c + 28, 0x3eaf0, link=True),
            0xb9000293,  # str w19, [x20]
            0x2a1f03f6,  # mov w22, wzr
            _enc_branch(0x2727c + 40, 0x2767c),
        ]),
    ],
    "system/lib64/libcccs_grs.z.so": [
        # CountryCodeUtil::GetIssueCountryCodeInner -> "CN" SSO
        (0x6fe04, [0x52800dc8], [
            0x52886088,
            0x72a009c8,
            0xf9000268,
            0xa900fe7f,
            _enc_branch(0x6fe14, 0x70354),
        ]),
        # CountryCodeUtil::GetIssueCountryCode -> "CN" SSO
        (0x70524, [0x910023e8], [
            0x52886088,
            0x72a009c8,
            0xf9000268,
            _enc_branch(0x70530, 0x70594),
        ]),
        # CountryCodeUtil::GetCountryCodes -> ser=reg=issue="CN"
        (0x709f0, [0x910023f6], [
            0x5289c868,
            0xb90003e8,
            0xaa1403e0,
            0x910003e1,
            _enc_branch(0x709f0 + 16, 0x7ccd0, link=True),
            0xaa1303e0,
            0x910003e1,
            _enc_branch(0x709f0 + 28, 0x7ccd0, link=True),
            0xaa1503e0,
            0x910003e1,
            _enc_branch(0x709f0 + 40, 0x7ccd0, link=True),
            0x2a1f03f5,
            _enc_branch(0x709f0 + 48, 0x70b30),
        ]),
        # GrsClientOptionsImpl::{SetSerCountry, SetRegCountry, SetIssueCountry}
        (0x57308, [0x940095a2], _grs_set_option_words(0x57308)),
        (0x573f4, [0x94009567], _grs_set_option_words(0x573f4)),
        (0x574e0, [0x9400952c], _grs_set_option_words(0x574e0)),
    ],
    "system/lib64/libhuaweiid_svc.z.so": [
        # Padding cave write_cn_sso(std::string *x0)
        (0xc5a00, [0x00000000] * 5, [
            0x52886088,
            0x72a009c8,
            0xf9000008,
            0xa900fc1f,
            0xd65f03c0,
        ]),
        # GetHuaweiIdCountryCodeImpl + Want/WantParams countryCode setters (keep siteId)
        (0xea520, [0x9407d6a4], [_enc_branch(0xea520, 0xc5a00, link=True)]),
        (0xea578, [0x9407d68e], [_enc_branch(0xea578, 0xc5a00, link=True)]),
        (0x1ec844, [0xb5000148], [0xd503201f]),
        (0x1ec850, [0x9403cdd8], [_enc_branch(0x1ec850, 0xc5a00, link=True)]),
        (0x1ec880, [0xb5000148], [0xd503201f]),
        (0x1ec88c, [0x9403cdc9], [_enc_branch(0x1ec88c, 0xc5a00, link=True)]),
        (0x247ed0, [0x97fa63b6], [_enc_branch(0x247ed0, 0xc5a00, link=True)]),
        (0x247f8c, [0x97fa6387], [_enc_branch(0x247f8c, 0xc5a00, link=True)]),
        (0x25445c, [0x97fa3253], [_enc_branch(0x25445c, 0xc5a00, link=True)]),
        (0x2544f4, [0x97fa322d], [_enc_branch(0x2544f4, 0xc5a00, link=True)]),
    ],
}

CUSTOMIZATION_PARA = (
    "const.cust.region=CN\n"
    "const.cust.home_region=CN\n"
    "const.cust.post_custom_region=CN\n"
    "const.cust.vendor=hw\n"
    "const.cust.vendorcountry=hw/cn\n"
    "const.global.region=CN\n"
)


def _patch_elf(tree, rel, hunks):
    if not tree.exists(rel):
        raise RuntimeError(f"missing {rel} in system image")
    with open(tree.path(rel), "r+b") as fh:
        data = bytearray(fh.read())
        for va, exp_words, new_words in hunks:
            off = va - TEXT_VA_BIAS
            for idx, exp in enumerate(exp_words):
                got = struct.unpack_from("<I", data, off + idx * 4)[0]
                if got != exp:
                    raise RuntimeError(
                        f"{rel} @0x{va:x}+{idx*4}: expected 0x{exp:08x}, got 0x{got:08x}"
                    )
            for idx, word in enumerate(new_words):
                struct.pack_into("<I", data, off + idx * 4, word)
        fh.seek(0)
        fh.write(data)
        fh.truncate()


def apply(ctx):
    sys_tree = ctx.system()
    for rel, hunks in BINARY_PATCHES.items():
        _patch_elf(sys_tree, rel, hunks)
        ctx.info(f"  patched /{rel} ({len(hunks)} hunk(s))")

    sys_tree.add_file(
        None,
        "system/etc/param/customization.para",
        "0644",
        label_from="system/etc/param/i18n.para",
        data=CUSTOMIZATION_PARA.encode("utf-8"),
    )
    ctx.info("  wrote /system/etc/param/customization.para (const.cust.region=CN)")

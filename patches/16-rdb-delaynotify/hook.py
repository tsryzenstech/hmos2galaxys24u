"""foundation must not crash in DelayNotify::ExecuteTask (libnative_rdb).

An RdbStore with data-change notifications (DelayNotify) schedules ExecuteTask
on the RDB executor with a raw `this`. When the store is closed while that task
is being picked up, the task runs on a freed DelayNotify: foundation aborts
("mutex lock failed: State not recoverable", or UBSan "load invalid value").
During the first boot BMS installs ~160 apps and app domain verify opens and
closes its store for each one; on the phone foundation died ~28 s into every
first boot, and BMS then marked the apps it was installing (SceneBoard among
them) as uninstalled.

The patch changes one instruction in DelayNotify::StartTimer: the delayed task
is no longer scheduled (ldr x0,[x19,#80] -> b to the "notify now" check). What
is left: the immediate notification (at most one every 5 s) and the flush when
the store is closed, both synchronous. Changes within 5 s of the previous
notification reach RdbService with the next change or at close. RdbService
uses them for cloud sync and search, which this port does not have.

The copy is bind-mounted over /system at post-fs (system.img is not touched).
"""
import struct

LIB = "system/lib64/platformsdk/libnative_rdb.z.so"
COPY = "etc/hmos/libnative_rdb.z.so"

LDR_POOL = 0xF9402A60    # ldr  x0, [x19, #80]      pool_
LDR_INTERVAL = 0xB940A268  # ldr  w8, [x19, #160]   autoSyncInterval_
MOV_1E6_LO = 0x52884809  # mov  w9, #0x4240
MOV_1E6_HI = 0x72A001E9  # movk w9, #0xf, lsl #16  (ms -> ns)
LDR_SIZE = 0xF9400FE8    # ldr  x8, [sp, #24]       local changedData.size()


def _words(data, off, n):
    return struct.unpack_from("<%dI" % n, data, off)


def find_patch(data):
    """(file offset, new word) or None"""
    hits = []
    pat = struct.pack("<I", LDR_POOL)
    i = data.find(pat)
    while i >= 0:
        if i % 4 == 0 and i + 20 <= len(data):
            w = _words(data, i, 5)
            cbz = w[1]
            if (cbz & 0xFF00001F) == 0xB4000000 and w[2:] == (LDR_INTERVAL, MOV_1E6_LO, MOV_1E6_HI):
                imm19 = (cbz >> 5) & 0x7FFFF
                if imm19 & 0x40000:
                    imm19 -= 0x80000
                unlock = i + 4 + imm19 * 4      # cbz x0 target: mutex unlock
                target = unlock - 8             # ldr x8,[sp,#24]; cbnz x8 (notify now)
                if 0 <= target and _words(data, target, 1)[0] == LDR_SIZE:
                    hits.append((i, 0x14000000 | (((target - i) // 4) & 0x3FFFFFF)))
        i = data.find(pat, i + 1)
    return hits[0] if len(hits) == 1 else None


def apply(ctx):
    data = ctx.image_file("system", LIB)
    if data is None:
        ctx.warn("  /%s not found: left alone" % LIB)
        return
    hit = find_patch(data)
    if hit is None:
        ctx.warn("  DelayNotify::StartTimer not recognised in this libnative_rdb: left alone")
        return
    off, word = hit
    out = bytearray(data)
    struct.pack_into("<I", out, off, word)
    ctx.vendor.write(COPY, bytes(out))
    ctx.info("  libnative_rdb: delayed DelayNotify task off (file offset 0x%x)" % off)

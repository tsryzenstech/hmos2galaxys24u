"""camera_host loaded at boot (HarmonyOS 7), and camera_service's photo asset wait.

camera_service: HStreamCapture::GetPhotoAssetInstance waits for two steps of a photo's media library asset
unless the original image is enabled: the asset (CreateMediaLibraryPhotoAssetProxy) and the quick thumbnail
(UpdateMediaLibraryPhotoAssetProxy, from the quick-thumbnail stream). camera_host's V1_0 stream operator has
no quick-thumbnail stream, so the second step never comes, the wait times out and the Camera app's photo is
lost. One instruction of known builds (the "original image ? 1 : 2" select) becomes a nop: the wait needs
one step, the asset itself, the way it does with the original image on. Patched in the system tree.

camera_host (below):

HarmonyOS 7's camera_host (libcamera_host_service_1.0, the host of the camera VDI this patch installs)
publishes camera_service_usb and is an on-demand device: hdf_pnp.cfg loads it when a USB gadget or a V4L2
device appears, which never happens on the S24 Ultra. HDF's device manager reads
/vendor/etc/hdfconfig/hdf_default.hcb before /chip_prod's copy, so the vendor gets chip_prod's with this one
device's preload set to 0 (DEVICE_PRELOAD_ENABLE). The camera service then sees camera_service_usb come up
and adds it like any camera host. One byte of the compiled HCS; its checksum field is 0 (unchecked).
"""
import hashlib
import os

REL = "etc/hdfconfig/hdf_default.hcb"
SERVICE = b"\x02serviceName\x00\x14camera_service_usb\x00"
PRELOAD = b"\x02preload\x00\x10"  # a BYTE term

CAMERA_SERVICE = "system/lib64/libcamera_service.z.so"
# HarmonyOS 7 (update_full_base 2026). File offsets; each edit is (offset, original bytes, patched bytes).
#  - GetPhotoAssetInstance's step count select -> nop (no quick thumbnail stream from camera_host)
#  - torch: camera_service takes the torch (control centre) state only from OnFlashlightStatus_V1_2, which a
#    camera host >= 1.2 sends; HarmonyOS 7's camera_host is OH's 1.0 wrapper. CameraHostInfo::OnFlashlightStatus
#    (V1_0, per camera, vaddr 0x1907c8) becomes "mov w1, w2; b CameraHostInfo::OnFlashlightStatus_V1_2"
#    (0x191380): the VDI's flash status (off / on / unavailable while a camera is open) is the torch status.
CAMERA_SERVICE_EDITS = {
    "b1eb551cbc885ea0dfd1ab81356fd778": [
        (0x22da44, bytes.fromhex("0815881a"), bytes.fromhex("1f2003d5")),
        (0x18f7c8, bytes.fromhex("7f2303d5ff4301d1"), bytes.fromhex("e103022aed020014")),
        # the control centre switches the torch with SetTorchLevel, served only by the "local" host
        # (camera_service) at version >= 1.2. FindLocalCameraHostInfo (0x19f19c): compare a host's name over
        # the local name's length (mov x2, x12; mov x8, x12), so camera_service_usb is the local host.
        (0x19e19c, bytes.fromhex("5f000cebc1020054"), bytes.fromhex("e2030caae8030caa")),
        # CameraHostInfo::SetTorchLevel (0x199e50) -> SetFlashlight(cameraIds_[0], level > 0) on the 1.0 host:
        #   ldp x1, x3, [x0, #232]; cmp x1, x3; b.eq none; fcmp s0, #0.0; cset w2, ne; b SetFlashlight;
        #   nop; none: mov w0, #2; ret
        (0x198e50, bytes.fromhex("cf0b00b0efa940f9ef011dcaef011eca7f2303d5ff4302d1e82b00fdfd7b06a9f55307a9"),
         bytes.fromhex("018c4ea93f0003eba00000540820201ee2079f1a8dffff171f2003d540008052c0035fd6")),
    ],
}
# the same build with only the first edit (work trees kept from before the torch edit)
CAMERA_SERVICE_EDITS["393a258c9a68934da82d86b255b47704"] = CAMERA_SERVICE_EDITS["b1eb551cbc885ea0dfd1ab81356fd778"]


def patch_camera_service(ctx):
    s = ctx.system()
    if not s.exists(CAMERA_SERVICE):
        ctx.warn("  /%s not found: photos may time out" % CAMERA_SERVICE)
        return
    data = s.read(CAMERA_SERVICE)
    md5 = hashlib.md5(data).hexdigest()
    edits = CAMERA_SERVICE_EDITS.get(md5)
    if edits is None:
        if all(data[o:o + len(n)] == n for e in CAMERA_SERVICE_EDITS.values() for o, _, n in e):
            ctx.info("  libcamera_service.z.so already patched")
        else:
            ctx.warn("  unknown libcamera_service build (%s): photo asset wait and torch not patched" % md5)
        return
    b = bytearray(data)
    done = []
    for off, old, new in edits:
        cur = bytes(b[off:off + len(old)])
        if cur == new:
            continue
        if cur != old:
            ctx.warn("  libcamera_service: unexpected bytes at 0x%x: not patched" % off)
            return
        b[off:off + len(new)] = new
        done.append(off)
    if not done:
        ctx.info("  libcamera_service.z.so already patched")
        return
    p = s.path(CAMERA_SERVICE)
    mode = os.stat(p).st_mode
    os.chmod(p, mode | 0o200)
    with open(p, "r+b") as fh:  # in place: the tree's fs_config (owner, mode, label) stays as it is
        fh.write(b)
    os.chmod(p, mode)
    ctx.info("  libcamera_service.z.so: photo asset wait needs one step; torch state from the 1.0 host's flash status")


def apply(ctx):
    patch_camera_service(ctx)
    enable_camera_host(ctx)


def enable_camera_host(ctx):
    v = ctx.vendor
    data = v.read(REL) if v.exists(REL) else ctx.cat_image_file("chip_prod", REL)
    if not data:
        ctx.warn("  no hdf_default.hcb in chip_prod or vendor: camera_host stays on demand (no camera)")
        return
    data = bytearray(data)
    i = data.find(SERVICE)
    if i < 0:
        ctx.info("  no camera_service_usb device in hdf_default.hcb: left as is")
        return
    node = data.rfind(b"\x01device", 0, i)  # the device's node, e.g. device0
    j = data.find(PRELOAD, node, i)
    if node < 0 or j < 0:
        ctx.warn("  camera_service_usb has no preload term: left as is")
        return
    k = j + len(PRELOAD)
    if data[k] == 0:
        ctx.info("  camera_host already loads at boot")
        return
    data[k] = 0
    v.write(REL, bytes(data))
    ctx.info("  hdf_default.hcb: camera_host (camera_service_usb) loads at boot")

# How the port works

## Starting point

- **Donor**: Huawei Pura 70 (Kirin 9010), HarmonyOS 5.1 = OpenHarmony 5.0/5.1 + Huawei services.
- **Target**: Samsung Galaxy S24 Ultra SM-S928B "e3q" with Snapdragon 8 Gen 3 (SM8650 "pineapple"):
  - Adreno 750 GPU;
  - WCN785x WiFi and Bluetooth (FastConnect 7800);
  - Samsung S6E3HAF panel 1440x3120, LTPO 1-120 Hz;
  - Cirrus CS40L26 haptics;
  - AudioReach audio (WCD939x, WSA884x).

  One UI's kernel: android14-6.1 GKI. **Locked bootloader**, with root via KernelSU.

As on sweet, the HarmonyOS userspace (system, sys_prod, chip_prod, cust, patch) runs almost untouched, while what
talks to Kirin hardware lives in `/vendor` and is replaced or disabled by the patches. Everything below changes:
no own kernel, no partitions, no boot.

## From hmos2sweet to hmos2galaxys24u

| hmos2sweet | hmos2galaxys24u | Why |
|---|---|---|
| LineageOS 4.14 kernel + patches 0001-0013 | One UI's kernel + `hmos_compat.ko` (kprobes and tracepoints) | locked bootloader |
| `boot.img` + `hmos-preinit` (maps `super`, then `init_early`) | `hmos-host` (images on loops, then `init --second-stage` as PID 1 of a namespace) | no boot, no `super` |
| `install_clean`/`update_keep_data` (fastboot) | image set + runtime for the OneOS fork | no flashing |
| `fstab.sweet` (userdata, cache, dsp) | `fstab.e3q` (`/data` is `data/userdata.img`, already mounted) | One UI's partitions are not touched |
| DRM/KMS composer | "shm" composer: memfd + `display.sock` + the fork's helper | the panel stays with surfaceflinger |
| allocator: DRM dumb buffers | allocator: dma-buf heap; `/dev/dri` hidden from the guest | `/dev/dri/card0` is One UI's: a CPU mapping of one of its dumb buffers from the guest panics the kernel (`msm_gem_fault`) |
| audio: tinyalsa + sweet's mixer paths | audio: same VDI with the `pcm_bridge.h` backend to `hmos-audio` (AAudio) | the AudioReach card belongs to One UI's HAL |
| WiFi: BDF from the kernel (0010/0011), `sweet-rproc` | One UI's `wlan0` moved into HarmonyOS's network namespace | driver and firmware are One UI's |
| Bluetooth: WCN3990 `crbtfw/crnv` | WCN785x `hmtbtfw/hmtnv`, UART from `bt.conf` | different chip |
| sensors: `hexagonrpcd` + SSC VDI | SSC VDI, QRTR socket from hmos-host's broker | One UI keeps the ADSP up; QRTR exists only in the first network namespace |
| vibration: aw8624 in `/sys/class/leds/vibrator` | the same interface, emulated by the module on the CS40L26 | HarmonyOS HAL unchanged |
| USB: configfs gadget for hdc | hdc over TCP + hmos-host's relay + `adb forward` | USB stays with One UI (adb) |
| RIL and GNSS over QMI/QRTR (patches 42/44) | the same, QRTR socket from the broker; RIL without mobile data | the modem and the rmnets stay with One UI |
| PIN lock REE, chipset_vsync stub (patches 46/41) | unchanged | device-independent |
| IR (43), NFC (45), CamX camera (47) | — | no IR; NFC and camera are One UI's (camera: bridge to do) |
| CPU/GPU governor (patches 14/16) | — | the fork handles the frequencies |
| rmtfs, qrtr-ns, tqftpserv, pd-mapper (patches 30/34) | — | One UI keeps them |
| `hmos.noreboot`, `hmos.permissive` | guest marked by the module, the guest's selinuxfs, the module's protections | see below |

## Startup

```
OneOS fork (root, KernelSU)
  ├─ stops One UI's zygote and system_server (kernel, HAL, surfaceflinger, audioserver, netd, ... stay up)
  ├─ new mount namespace, stage on /data
  ├─ runtime/bin/hmos-host --session-abi 1 --mode takeover ...
  └─ runtime/bin/oneios-display --session ... --takeover   (surfaceflinger layer)
hmos-host (src/host)
  1. insmod hmos_compat.ko and writes the guest's /proc/cmdline (hardware=e3q ...)
  2. display.sock: reads the panel from the helper (1440x3120 @120), creates the frame memfd
  3. starts hmos-audio (bionic, AAudio), the QRTR broker, and stops One UI's wpa_supplicant
  4. root in session/root:
       system.img → /, vendor.img → /vendor, sys_prod, chip_prod, cust, patch_hw, version, preload
       (erofs on loops, read-only); data/userdata.img (ext4) → /data
       /dev: tmpfs with a list of the phone's nodes (never the block devices), permissions from
             HarmonyOS's ueventd.config, a new binderfs, devpts, /dev/hmos (the bridge sockets)
       /sys: sysfs read-only, writable only backlight, touch (tsp enabled) and leds/vibrator
       /mnt: tmpfs (on HarmonyOS the first init stage mounts it; appspawn needs it for the sandboxes),
       /mnt/data shared tmpfs, /storage tmpfs (like init's MountBasicFs: storage_daemon uses them
       to unlock the user with the PIN)
       read-only binds of the phone's /vendor/bt_firmware and /vendor/firmware, plus the
       `host_binds` from data/hmos.conf (paths as hmos-host sees them: the data folder is /data/data)
  5. clone(UTS|IPC|NET) (Samsung's kernel has no CONFIG_PID_NS) and registers the child in the module
     (ns_pid) before it runs anything; the child: its own mount namespace, /sys, the guest's selinuxfs,
     pivot_root onto the root (not chroot: init does setns into its own namespace and would return to One
     UI's root), a new /proc, /proc/sys read-only (except /proc/sys/net, the guest's namespace's), /proc/sysrq-trigger → /dev/null,
     exec /bin/init --second-stage with LD_PRELOAD=/dev/hmos/libhmos_pid1.so
  6. moves wlan0 (nl80211 SET_WIPHY_NETNS) into the network namespace
HarmonyOS init (second stage)
  ├─ /vendor/etc/fstab.e3q (nothing to mount: hmos-host already did it)
  └─ /vendor/etc/init/hmos2galaxys24u.cfg: commands and services of the chosen patches
```

HarmonyOS's first stage (the ramdisk's `init_early`) is not used: it loads SELinux and mounts the partitions,
tasks that here are hmos-host's.

## The kernel module (src/kmod/hmos_compat)

It hooks into One UI's kernel with kprobes, kretprobes and tracepoints. It acts **only** on the guest's tasks. The
Samsung kernel has no PID namespace, so the guest is a family: `hmos-host` registers HarmonyOS's init in
`ns_pid` before it runs anything, and every task that init and its descendants create is marked at
fork (`wake_up_new_task`). For the rest of the phone the kernel stays as it was. Functions not exported
by the GKI it finds with kallsyms. The module must be built with the phone's config (`/proc/config.gz`,
BTF and pahole included), otherwise `struct module` does not match and the kernel panics at load
(docs/BUILDING.md).

| Function | How | On sweet |
|---|---|---|
| `/dev/access_token_id` | OpenHarmony driver; per-task tokens in a hash, inherited at fork (`wake_up_new_task`), freed with `__put_task_struct` | 0001 |
| `BINDER_FEATURE_SET`, `BINDER_GET_ACCESS_TOKEN`, `BINDER_GET_SENDER_INFO` | `binder_transaction` tracepoint (sender side) and `binder_transaction_received` (receiver side); kprobe on `binder_ioctl` answers the three new ioctls | 0001 |
| pid of the sender of one-way transactions | kretprobe on `binder_ioctl(BINDER_WRITE_READ)`: fixes the last transaction's `sender_pid` in the buffer | 0009 |
| hmdfs, sharefs | kprobe on `__arm64_sys_mount`: sharefs becomes a bind, hmdfs becomes tmpfs + three binds (`path_mount`) | 0004/0005 |
| fs-verity, code sign | `fsverity_ioctl_enable` and `FS_IOC_ENABLE_CODE_SIGN` accepted, `FS_VERITY_FL` reported by `ext4_fileattr_get` (and `vfs_fileattr_get`, which Samsung's LTO inlines into `ioctl_getflags`) | 0006/0007 |
| `/proc/cmdline` | `cmdline_proc_show` answers with the `cmdline` parameter's line | boot parameters |
| vibration | `/sys/class/leds/vibrator` (`activate`, `duration`, `state`), replayed as `FF_PERIODIC`/`FF_SINE` on `sec_vibrator_inputff` | sweet's aw8624 |
| protections | denies `sel_write_load`, fakes `sel_write_enforce`, denies (init/finit/delete)_module, swapon, kexec, `BPF_PROG_ATTACH`/`LINK_CREATE`, opening for write any block device other than a loop | (new) |
| init's identity | `getpid()` = 1 for the guest's init, `getppid()` = 1 for its children (kprobes on the syscalls) | PID namespace |
| signals | `kill(-1)` from the guest does not leave the guest; `kill`/`tkill`/`tgkill` to One UI processes give ESRCH | PID namespace |
| `reboot(2)` | kills the guest's init and writes to `guest_exit` what it requested (1 reboot, 2 shutdown), which hmos-host reads | PID namespace |
| end of the session | `sched_process_exit` tracepoint: if hmos-host dies (even SIGKILL) the whole guest dies | PID namespace |
| the guest's SELinux | `security_setprocattr` (setcon, setexeccon, setfscreatecon) fakes success; mounting selinuxfs gives ENODEV; `statfs("/sys/fs/selinux")` reports `SELINUX_MAGIC` (kretprobe on the syscall); CAP_MAC_ADMIN (kprobe on `cap_capable`) so the kernel registers HarmonyOS's file labels, which One UI's policy does not know | (new) |
| `uname()` | release `5.10.43` (parameter `uname_release`): with 6.1 libuv uses io_uring, which the guest's seccomp forbids (SIGSYS in every ArkTS app) | kernel 4.14 |

HarmonyOS's binder is a separate binderfs instance: `samgr` is its context manager, without touching One UI's
`servicemanager`.

The kernel's SELinux stays One UI's, usually Enforcing. HarmonyOS's processes run in the session's domain
(KernelSU) and their domain transitions are faked: One UI's policy knows no HarmonyOS type, and init closes every
service whose `setexeccon()` fails. The checks done in user space (samgr for each service, init's parameters)
use a guest selinuxfs: a tmpfs in `/sys/fs/selinux` with `enforce` 0, `deny_unknown` 0 and no classes, which the
module makes pass for selinuxfs. libselinux then answers "unknown class, allowed", as on a device with no policy
loaded. Loading a policy or changing the phone's mode stays denied by the module.

`getpid()` = 1 is needed by init in two places: it refuses to start if it is not PID 1, and it treats as its own
only parameter writes with pid 1. The kprobe covers the direct syscall calls; `libhmos_pid1.so`
(LD_PRELOAD, for init only) remains for the musl versions that do not go through the syscall.

## Display and GPU

- **Composer** (`src/display/composer`, OpenHarmony VDI). The `ShmDevice` backend activates if
  `/dev/hmos/display.sock` exists:
  - receives the B,G,R,X memfd at the panel's resolution from hmos-host;
  - makes the client (render_service, GPU) compose all the layers;
  - at each commit copies the client target into the memfd, with dma-buf sync and an R/B swap if needed, and sends an `XHDF`;
  - hmos-host forwards it to the fork's display helper, which copies it into its surfaceflinger layer.

  Only with `/data/hmos_display_direct` in the guest (experimental): when the frame is the only full-screen
  layer of render_service (below it there can only be solid-color layers), the composer accepts it as the
  "device" and copies that. Without the file every frame goes through the client target, as before stage-v10: with
  the direct path on, the frames returned to the client did not receive render_service's framebuffer ("GetFramebuffer,
  no availableBuffers"), no bootanimation and a frozen UI. With the direct path render_service no longer redraws it into a
  client target (a full-screen GPU pass and its hardware thread's work every frame). Copy and
  `XHDF` cover only the changed rectangles (the layer's dirty region or the client target's damage, when
  render_service sends them; SetDisplayClientDamage, SetLayerColor, SetLayerVisibleRegion and SetLayerMaskInfo stay
  "unsupported" to render_service); a whole frame at the first frame, after a path or size change, and once a
  second. The helper merges the rectangles into its damage. The R/B swap uses NEON.
  `/data/hmos_display_full_copy` in the guest makes it copy every whole frame.

  The vsync is software at 120 Hz, plus sweet's 60 Hz virtual mode for the HGM. Brightness goes to
  `/sys/class/backlight/panel` (or `panel0-backlight`). Power-off zeroes the brightness and puts Samsung's touch
  IC to sleep (`/sys/class/sec/tsp/enabled`), which must be woken by hand because One UI's input HAL is not there.
  sweet's DRM backend remains as an alternative.
- **Allocator** (`src/display/buffer`): buffers from `/dev/dma_heap/qcom,system` (or `system`). They are dma-bufs that
  Mesa imports into KGSL and the composer maps. `/dev/dri` is not in the guest (`dev_dri=1` in `data/hmos.conf`
  puts it back): no fallback to msm_drm's dumb buffers.
- **Mesa 26.1** (`src/mesa`): gallium freedreno on KGSL, from the mesa-for-android-container tree (the only one with
  gallium's KGSL backend), without the `VPC_UNKNOWN_CNTL` write that the A7xx KGSL protects
  (docs/BUILDING.md). Its tables include FD750 (Adreno 750). The GPU firmware was already loaded by
  One UI's kernel.
- Geometry (600 dpi, estimated center hole) and HGM policy (fixed 120 Hz) are generated from the OTA's files and
  bind-mounted over `/sys_prod`, as on sweet.

## Touch boost

With One UI's framework stopped, no one asks the governor for a boost when the screen is touched, and HarmonyOS's
boosts go to Kirin kernel interfaces that are not here. hmos-host reads (without grabbing) touchscreen and
pen, and for 300 ms after each event gives a minimum utilization (`sched_setattr`, `SCHED_FLAG_UTIL_CLAMP_MIN`,
policy and priority unchanged) to the threads of render_service, composer_host, SceneBoard and the processes in the
guest's `top-app` group. `input_boost=` in `data/hmos.conf`: 0 turns it off, 1-1024 is the minimum (512).

## Bridges to do

One UI's HALs stay up in a session (only zygote and system_server stop). The scheme is the audio one:
a bionic process on the One UI side started by hmos-host (like `hmos-audio`) talks to the HAL via
`libbinder_ndk`, and a guest HDI driver talks to it over a socket in `/dev/hmos`.

| Bridge | One UI side | HarmonyOS side | Feasibility |
|---|---|---|---|
| NFC | AIDL `android.hardware.nfc.INfc` (NCI) | HDI `ohos.hdi.nfc` `INfcInterface`, also NCI: almost 1:1 | the easiest: tag reading and HCE; SE payments depend on the routing |
| eSIM | no HAL: QMI UIM (logical channels, `SEND_APDU`) | the RIL (patch 42): `SimOpenLogicalChannel`/`SimTransmitApduLogicalChannel`, then HarmonyOS's eSIM service | work in the RIL, to be tried with a profile |
| Fingerprint | AIDL `IFingerprint` (ultrasonic sensor): `createSession`, `authenticate` | HDI `ohos.hdi.fingerprint_auth` (useriam executor) in place of Huawei's | only the fingerprints enrolled in One UI (enrollment asks for a Gatekeeper token); the sensor may wait for the touch FOD event, which usually goes through the framework |
| Camera | AIDL `ICameraProvider` directly (cameraserver asks system_server for permissions) | HDI `ohos.hdi.camera` (host, device, stream operator) | weeks: streams, buffers copied between gralloc and the guest's allocator, metadata, JPEG |
| Face | Samsung's face unlock is in the framework (system_server), not in a HAL | Huawei's face_auth uses its own TA and the 3D camera | not feasible |

## No TEE

The S24 Ultra has Qualcomm's TEE, not iTrustee. The same stubs as sweet apply:

- `libuserauth_daemon.z.so`: no credential, lock screen without PIN;
- `libhuks_ca_hdi.z.so`: OpenHarmony HUKS on OpenSSL, software root key.

It is not a protection: HarmonyOS's data is as protected as the `data/userdata.img` file is inside One UI.

## Audio

`src/audio/hmos_audio_vdi.cpp` is sweet's VDI compiled with `-DHMOS_AUDIO_BRIDGE`. The tinyalsa calls are
served by `pcm_bridge.h`:

- every HarmonyOS stream is a connection to `/dev/hmos/audio.sock` with 16-bit PCM;
- `hmos-audio`, on the One UI side, plays or records it with AAudio through One UI's audioserver (media usage,
  low latency for periods under 10 ms);
- routing, speaker protection and volumes stay Samsung's; the VDI's mixer paths find no
  controls and do nothing.

## Network

hmos-host creates a network namespace for HarmonyOS and moves `phy0`/`wlan0` into it with nl80211. This way
HarmonyOS's netsys can configure addresses, routes and iptables without touching One UI's network. One UI's
`wpa_supplicant` is stopped (`ctl.stop`): the framework restarts it on request when it returns. When the session ends the
namespace dies and `wlan0` goes back to One UI.

If the driver refuses the move (wiphy without `NETNS_OK`), HarmonyOS has no WiFi. In that case
`netns=host` in `data/hmos.conf` shares One UI's network, with the risk that netsys's rules stay
until the reboot.

Mobile data (with patch 42): the IPA's rmnet interfaces stay in One UI's namespace, and when the fork
stops One UI's framework its data calls close too. The guest's RIL then opens a PDN of its own on the
modem, as on sweet (QMI WDS: mux bind, IPv4, start network), on a free `rmnet_data` interface that
hmos-host chooses and publishes in `/dev/hmos/cell_hw` with the IPA's endpoint pair (`RMNET_IOCTL_GET_EP_PAIR`
on `rmnet_ipa0`, mux id via rtnetlink). The endpoint's data format stays the one set by One UI. Then the RIL
asks hmos-host, over `/dev/hmos/cell.sock`, to put the PDN's address on that interface. hmos-host
accepts only that one. The guest reaches it with a veth pair: `hmcell0` (10.199.0.1) on the One UI side and
`rmnet_data0` (10.199.0.2) in the guest. Traffic exits with NAT (MASQUERADE), with a policy-routing rule
to table 1999. The rules are inserted at the head of the system chains, so netd's stay as they
are. At the end of the session the RIL's QMI client disappears and the modem closes the PDN; rules, `ip_forward`, `rp_filter`
and veth go back as before. If One UI still has a cellular interface of its own active and `cell_hw` is missing, the veth
goes through it.

The RIL does not touch the modem settings that are One UI's: operating mode (airplane and powering HarmonyOS off
only change its own view), voice domain, IMS, SMS routing, profiles.

In the guest's namespace there are no:

- QRTR sockets: the sensors VDI asks hmos-host's broker for them (`/dev/hmos/qrtr.sock`, `SCM_RIGHTS`);
- hdc port reachable from adb: hmos-host relays between the phone's `127.0.0.1:8710` and the guest's.

## Reboots and crashes

Patch 15 stays: SceneBoard and the "critical" services that crash do not reboot the system. On this phone a
HarmonyOS reboot would restart the session in place: hmos-host unmounts and remounts everything and restarts, up to 8
times without reaching `ready`, then returns to One UI. A crash of HarmonyOS's init closes the session and the fork
returns to One UI.

## Sensors, thermal, Kirin daemons

- **Sensors** (patch 39): sweet's VDI talks to the SSC's "SNS client" QMI service (400): accel, gyro,
  mag, ambient_light, gravity, rotv, game_rv. On the S24 Ultra One UI keeps the ADSP and its sensors domain
  up, so `hexagonrpcd` is not needed.
- **Thermal** (patch 36): SM8650 zones (`cpuss-*`, `gpuss-0`, `ddr`, `xo-therm`, `battery`) and sweet's
  policy. The kernel's trips (CPU/GPU/DDR junctions, BCL) stay active during the session.
- **Kirin daemons** (patch 37): as on sweet, they are not started.

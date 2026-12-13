# Android app support on the HarmonyOS 7 S24 Ultra port — feasibility verdict

Date: 2026-12-08. Device: Samsung Galaxy S24 Ultra (SM-S928B, e3q, SD 8 Gen 3),
kernel `6.1.162-android14-11-...-abS928BXXU6EZIF`. HarmonyOS 7 (ALN-AL00, OpenHarmony
7.0.0.111) running as a **guest userspace via temproot+hotswap (OneOS)** on the stock,
**bootloader-locked** Samsung kernel. All findings gathered live on-device via
`su -M` + `nsenter` into the guest init ns (pid 4410) and from the host ns.

## Goal
Run Android apps inside HarmonyOS, ideally by reusing the preinstalled **DroiTong (卓易通)**
app as the front-end over a custom Android subsystem.

## What DroiTong actually is (reverse-engineered)
- Pure ArkTS HAP (`/sys_prod/variant/region_comm/china/app/DroiTong/DroiTong_HM.hap`,
  v1.0.10.81). One `ets/modules.abc` (1.9 MB), **no native code**.
- It is only a **front-end**. All Android work is delegated through the native module
  **`@ohos:hmos_fusion_manager_napi`** → IPC to the system SA **`hmos_fusion_manager`**
  (SA id **66854**) → `rgm_manager`/`rgm_engine_plugin` → the **anco** (Huawei Android
  compatibility) container engine.
- Key backend calls (from the bytecode): `getFusionVersion`, `getContainerState`,
  `isPresetEnvReady`, `canStartContainer`, `startContainer`, `pushAncoLaunchInfo`,
  `importFilesToRgm`, `AncoStartupWindowMode`, `DownloadContainer`, `isContainerFileReady`.
- `@hms:collaboration.rcp` is used **only** for telemetry/reporting and file transfer
  (the `NETSTACK_RCP epoll errno 111` loop seen earlier is just that reporting channel
  failing — **not** the detection path).
- "Detection error. please retry." == the `hmos_fusion_manager` → `rgm` chain cannot bring
  the anco container up, so `getContainerState`/`isPresetEnvReady` fail and the UI shows
  `LaunchUnsupportedPage`.

## The anco backend that DroiTong needs
- Runtime is **LXC** (lcr), shipped and intact:
  `/system/bin/virt_service/rgm_engine/isula/bin/{isulad,lxc-start,lxc-attach}`,
  `liblcr.so`, `liblxc.so.1`, overlay2 storage, `veth`/`lxcbr0` net. `default-runtime: lcr`.
- The Android rootfs is expected at **`/sys_prod/opt/virt_service/rgm_hmos/anco_hmos.img`**,
  overlaid (`/mnt/overlay/anco_hmos_{lower,upper,worker}`) → `/data/virt_service/rgm_hmos/anco_hmos`.
- Fast resume uses a checkpoint/restore **"accelerator"**: `librgm_engine_plugin_server`
  does `ioctl CHECKPOINT_ALL / RESTORE_ALL / KILL_ALL` on **`/proc/checkpoint/monitor`**;
  first boot path is a plain `lxc-start` cold boot + `CreateCheckpoint`.

## Why it cannot work here — three independent hard blockers

1. **The anco Android image is not on the device.** `/sys_prod/opt` does not exist; only
   COTA metadata is present (`/data/virt_service/rgm_hmos/anco_hmos_data/cota/anco/*`:
   app lists, params, CERT — no system image). The multi-GB `anco_hmos.img` is an
   on-demand/COTA download, gated behind Huawei device attestation (HUKS/DCM anonymous
   attestation — already proven unbeatable on this non-iTrustee device).

2. **The checkpoint accelerator is a Kirin-kernel feature absent here.**
   `rgm_engine_plugin: Failed to open checkpoint monitor device: /proc/checkpoint/monitor,
   errno: 2`. `/proc/checkpoint` is a proprietary Huawei/Kirin kernel driver; it does not
   exist on the Samsung kernel and no Kirin driver would load on SD 8 Gen 3. Result:
   `RGM_MANAGER: No such image or container or accelerator:rgm_hmos` (114), `UnloadImage 1618`.

3. **The kernel has no PID or USER namespace — fatal for ANY containerized Android
   (anco, Waydroid, Anbox, LXC, …).** Verified two ways:
   - `/proc/self/ns/` lists only cgroup, ipc, mnt, net, time, uts — **no `pid`, no `user`**.
   - `/proc/config.gz`: `# CONFIG_PID_NS is not set`, `# CONFIG_USER_NS is not set`.
   A container needs a PID namespace so Android `init` runs as pid 1 with its own process
   tree. `clone(CLONE_NEWPID)` returns EINVAL on this kernel. Bootloader locked → kernel
   cannot be replaced. (Present and fine: binder/hwbinder/vndbinder + binderfs, ashmem,
   memfd, overlay, fuse, loop, veth, bridge, NET/IPC/UTS ns — but those don't help without
   PID_NS.)

## The host is a live One UI Android (but can't share the display)
Because there is no PID namespace, host and guest share one pid space. `ps` from the host
shows **both** stacks at once:
- Host = Samsung One UI Android: pid 1 = `/system/bin/init second_stage`
  (`/proc/1/root/system/build.prop` → `ro.product.system.brand=samsung`), plus
  `servicemanager`, `hwservicemanager`, `vndservicemanager`, `surfaceflinger`, `installd`,
  `zygote_next` and the full Qualcomm/Samsung HAL suite.
- One UI is **fully installed**: `/data/data` has 732 packages, `/data/app` holds the APKs.
- **But its framework (`system_server`) is not running** — `service list` shows only 139
  vendor HALs, no activity/package/window manager. HarmonyOS (`render_service`,
  `composer_host`, `allocator_host`) currently owns the panel through the single Qualcomm
  display/GPU HALs.

This is effectively a **mount-namespace dual-boot**: One UI and HarmonyOS are two userspaces
on one kernel. Only one framework can own the display + GPU + singleton HALs at a time.
Starting `system_server` while HarmonyOS is up would contend for those singletons and crash.
So "run One UI's Android apps *inside* the running HarmonyOS" is not achievable either.

## Verdict
Local, in-HarmonyOS Android app execution is **not feasible** on this device:
- anco reuse — blocked by (1) missing image + (2) missing checkpoint accelerator.
- Waydroid/LXC/Anbox custom container — blocked by (3) no PID_NS/USER_NS.
- Host One UI apps — present, but mutually exclusive with HarmonyOS over one display/GPU.
None is fixable in userspace/patches, and the locked bootloader rules out a kernel swap.

## The only genuinely viable directions (need a product decision)
1. **Remote / streamed Android** — run Android elsewhere (a cloud Android instance or a
   second device) and build a thin HarmonyOS client (surface + input) to stream it. Needs
   no local kernel features; works within this port. Not "local" apps, and needs a backend.
2. **Use One UI for Android apps** — i.e. boot the *other* side of this hotswap dual-boot
   when Android apps are needed, rather than trying to run them inside HarmonyOS.
3. Drop Android-app support for this port and focus elsewhere on the priority list.

DroiTong cannot be salvaged as a launcher for a local subsystem, because every launch path
it has (`pushAncoLaunchInfo` → anco window) is bound to the anco engine that cannot exist here.

---

# VIABLE PATH (2026-12-08, after the owner required Android support)

The right lever is not a container at all — it is **One UI itself**, driven through the
**OneOS switch/takeover machinery** (which we may modify; `~/OneOS`, OneOS fork
`akshaynexus/OneOS` branch `oneios`). Key facts that make this work:

- This HarmonyOS port already runs as a OneOS **guest** over One UI's live kernel. One UI's
  init (pid 1), HALs, `surfaceflinger`, `servicemanager`, `zygote` stay alive; only One UI's
  **framework (`system_server`) + zygote app side is stopped**. One UI is fully installed
  (732 pkgs). Current `session-mode` = hosted (no `control/base/mode` on device).
- OneOS has a designed **"Android takeover" mode** (`oneos/interface.md` §4a): the switch
  stops One UI's zygote/`system_server` + a configurable `takeover-stops=` service list and
  the **`return` restarts them** (`oneios_return.sh`: restart composer → surfaceflinger →
  bootanim → zygote → system_server → unlock user 0, with gates + failsafes).
- So the ability to **start/stop One UI's Android framework on demand already exists** and is
  sanctioned to extend. The hard singleton is the **display composer/panel**: the return
  reclaims the panel for One UI's SurfaceFlinger, so One UI and HarmonyOS cannot both drive
  the physical panel at once.

## Two architectures (staged)

**A — On-demand full switch (HarmonyOS ⟷ One UI). RECOMMENDED as the working base.**
A HarmonyOS launcher triggers OneOS `return` → One UI boots its framework (every Android app
works, native, full speed) → user uses Android → trigger `switch` back to HarmonyOS. Reuses
the existing, tested switch/return; main work is a HarmonyOS-side trigger and making the
round-trip smooth/robust (fix the earlier "stuck session"). Not windowed; it is an OS switch
(~seconds), HarmonyOS paused while in Android. Guaranteed to work.

**B — Concurrent One UI framework on a virtual display, bridged into a HarmonyOS window.**
Add a new OneOS "co-run" mode: start One UI's `system_server`+`SurfaceFlinger` bound to a
**virtual display only** (never the composer/panel, avoiding the HWC singleton conflict),
then share each app frame as a **gralloc dmabuf** (same Adreno allocator on both sides) into a
HarmonyOS window (ArkTS XComponent + EGLImage), forwarding touch via `/dev/uinput`. Seamless
"Android app in a HarmonyOS window". Large, higher-risk rewrite; the real evolution of A.

Plan: ship A first (Android genuinely usable), then build B for seamless windowed apps.
A live HarmonyOS→One UI switch should be done with the owner present (recoverable by reboot +
re-switch, but disruptive if it wedges), so the destructive step is gated on owner supervision.

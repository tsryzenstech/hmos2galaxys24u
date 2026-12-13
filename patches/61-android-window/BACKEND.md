# anbridge fusion-napi backend — design & RE contract

Goal: make DroiTong show **One UI's Android apps** as HarmonyOS home icons and open
each in its own HarmonyOS window, by **replacing the dead anco backend** behind
DroiTong's existing front-end. DroiTong is unchanged; we reimplement the native
module it imports and drive the `anbridge` window pipeline.

## What DroiTong imports

`@ohos:hmos_fusion_manager_napi` → `/system/lib64/module/libhmos_fusion_manager_napi.z.so`.
Original NEEDED: `libhmos_fusion_client` → fusion SA 66854 → rgm → **anco (dead here)**.
So every original method returns failure/empty → "Detection error. please retry."

## Detection gate (DroiTong reads these params directly, NOT via napi)

Set so DroiTong believes the env is present & healthy (via init.rc `param set` /
a patch). Values to confirm on-device against a working reference, best guess:
- `persist.hmos_fusion_mgr.ctl.support_hmos` = 1 (supported)
- `persist.hmos_fusion_mgr.image_damaged` = 0 (not damaged)
- `persist.hmos_fusion_mgr.ctl.privacyprotocol.status` = agreed/accepted value
- `hmos_fusion_mgr.ctl.fsm_state` = running/ready state
- `hmos_fusion_mgr.container.start.phase` = completed phase

## Full JS method surface to re-export (from the real .so's rodata)

startContainer, stopContainer, getAppDisplayInfos, getLauncherAbility, getLaAbility,
queryDesktopApps, queryDesktopAppsExt, getAllApplicationInfo(/Ext/NoPause),
getDownloadingAppIcon, importFilesToRgm, getEnvState, getRunningStatus, getConfig,
getPrivacyStatus, setPrivacyStatus, getAutoStart, setAutoStart, getSyncSwitch,
setSyncSwitch, isAncoInstall, isBundleExist, checkImageExist, checkAncoEnv,
checkAppUpdate, checkVersionMatched, checkImageExist, getImage, getImageVersion,
getImageHash, getImageCompatibleVersion, getOsCompatibleVersion, getSdkVersion,
getResourceInfo, getParamValue, setParamValue, getSerialNumber(/Async),
getRestoreStatus, getAllRestoreStatus, getRecoveryOperation, getHapStorageSize,
getAncoStorageInfo, createMediaDir, unInstallAllApp(/Ext), uninstallShaderBin,
getInnerApkVersion, getSeekImageInfo, getSeekImageVersion, getEnvState.
Minimum to light up the launcher: startContainer, getEnvState/getRunningStatus,
queryDesktopApps(/Ext), getAppDisplayInfos, getLauncherAbility, getDownloadingAppIcon,
isBundleExist, getPrivacyStatus/setPrivacyStatus, getConfig, importFilesToRgm.
All others: return benign success/empty so DroiTong's flow proceeds.

## Result shapes (from DroiTong's abc member accesses)

- **App descriptor** (queryDesktopApps / getAllApplicationInfo items): `{ bundleName,
  appName, label, labelId, iconId, installSource }`.
- **getAppDisplayInfos(pkg)** → ResourceInfo: label + icon (PixelMap/encoded).
- **getLauncherAbility(pkg) / getLaAbility(pkg)** → `AAFwk::Want`:
  `{ bundleName, abilityName, moduleName, parameters, deviceId, uri, action, entities, flags }`.
  **We return the AnbridgeHost Want** (see deveco/AnbridgeHost/README.md):
  `bundleName="com.hmos.anbridge.host", abilityName="WindowHostAbility",
   parameters={ "anbridge.pkg":pkg, "anbridge.w":W, "anbridge.h":H }`.
  DroiTong then `startAbility(want)` → our window host opens.

## The app-list FILTER (owner requirement)

Show only **Play Store apps + user-installed**; hide Samsung/Android preinstalled.
`installSource` is already in the descriptor shape and DroiTong references
`com.android.vending` + `com.google.android.gms`. Rule applied in the One UI agent:
include pkg iff `installerPackageName == "com.android.vending"` OR the app is
user-installed (`ApplicationInfo.FLAG_SYSTEM` not set and not FLAG_UPDATED_SYSTEM_APP).
Exclude everything else (system, Samsung `com.sec.*`/`com.samsung.*`, preloads).
New installs appear automatically because the agent enumerates live each query.

## Two-process architecture

1. **HOS side — `libhmos_fusion_manager_napi.z.so` (reimplemented)**: napi module
   exposing the surface above. Pure-local methods (getLauncherAbility, detection
   getters) answer directly. Data methods (queryDesktopApps, getAppDisplayInfos,
   getDownloadingAppIcon) and lifecycle (startContainer/stopContainer, launch) talk
   to the One UI agent over a control socket `@anbridge.ctl` (SEQPACKET): GET_APPS
   (filtered list), GET_ICON(pkg), LAUNCH(pkg)→{w,h, socket "anbridge.<pkg>"},
   STOP(pkg), ENV_STATE. Build with build/ohos-clang++ (+ libace_napi, libwant,
   libipc_single, libpixelmap). Testable only with the device staged.
2. **One UI side — agent/producer (app_process, no APK)**: enumerates PackageManager
   (applies the filter), serves icons, and per LAUNCH: ensures system_server is up
   headless, creates a DisplayManager VirtualDisplay + ImageReader (LINEAR RGBA8888),
   launches the app onto that display (ActivityOptions.setLaunchDisplayId), streams
   each frame's gralloc dma-buf fd over `@anbridge.<pkg>` (SCM_RIGHTS), injects input
   from the renderer. Derived from producer/VirtualDisplayService.kt + anbridge_jni.cpp.

## On-demand bring-up (2026-12-09)

One UI's framework is not running while HarmonyOS is up, and nothing in the guest can
start it. The chain that does:

1. DroiTong never calls `startContainer` from its icon: it polls `getRunningStatus`. The
   first poll that finds `@anbridge.ctl` dead starts `ensure_agent()` on a background
   thread (as do `startContainer` and any APPS/LAUNCH), which connects to
   **`@anbridge.up`** and sends `UP`.
2. `hmos-anbridge-relay` (guest) maps `@anbridge.up` → `/dev/hmos/anbridge_up.sock`
   (stream; the name is excluded from the per-app `anbridge_<pkg>.sock` scan).
3. **hmos-host** (`anbridge_broker`, gated by `anbridge` in hmos.conf, default 1) runs
   `sh <guest root>/vendor/etc/anbridge/anbridge_up.sh <that dir> <session sock dir>`
   (log: `<session>/anbridge.log`, up to 180 s) and answers `OK` / `ERR <status>`.
4. `anbridge_up.sh` copies classes.dex + libanbridge_producer.so to
   `/data/local/tmp/oneios/anbridge`, starts zygote → system_server headless, waits until
   `service check package/activity/display` find them (an agent started at the bare
   system_server pid dies in the runtime with an empty log), then the agent
   (`app_process -Danbridge.jni.lib=...`, up to 3 tries) which binds `anbridge_ctl.sock`.
   Socket cleanup must keep `anbridge_up.sock`: it is hmos-host's broker, in the same dir.
5. napi re-PINGs, then serves APPS/ICON/LAUNCH. After LAUNCH it waits (≤5 s) until the
   relay has bound `@anbridge.<pkg>` before returning the AnbridgeHost Want; the HAP's
   renderer also retries its connect for 15 s.

`stopContainer` stays a no-op (stopping system_server on DroiTong's idle/low-mem stops
would cost a cold start every time). Logs: hilog tag `anbridge-napi` (domain 0xF0AB:
`LOG_APP` domains above 0xFFFF are dropped by hilog; every napi call is logged at W).
Build: `build.sh` (napi with the DevEco SDK's OpenHarmony clang/sysroot → NEEDED
libace_napi.z.so, libhilog_ndk.z.so, libc.so; relay static with aarch64-linux-gnu-gcc).
Offline chain test (real relay, fake host/agent) passed 7/7.

Known limits: one Android window at a time (the HAP's renderer state is per process);
unverified on device whether a headless system_server puts SystemUI/launcher on the
panel (Crux 2).

## Live findings (2026-12-09, build 23 + hot-swapped napi)

- **Privacy gate**: `getPrivacyStatus(type)` must resolve to an OBJECT
  `{ protocolVersion: "999999999999", operation: 0 }`. ContainerController
  `JSON.stringify`s it, MainController `JSON.parse`s it back, needs `operation === 0` and
  compares `protocolVersion` (string, 4-char chunks) with `FUSION_DEF_VERSION`
  "140212031102". A bare object or a string both left the license sheet up.
- **Container state** (`getRunningStatus`) uses DroiTong's scale: STOPPED 0, STARTING 1,
  VERIFY_FILE 2, UNZIP 3, RESTORE_FILE 4, START_CONTAINER 5, ZYGOTE 6, SYSTEM_SERVER 7,
  BOOT_COMPLETE 8, BOOT_COMPLETE_9 9, USER_UNLOCK 10. The napi answers 10 when the agent
  PINGs, 6 while the bring-up runs, 0 once after a failed one. (Answering 1 kept
  StartingWindowPage at "Starting... 60%" forever.)
- **OneOS stop loop** (`oneios_switch.sh --stop-loop`) `ctl.stop`s One UI's zygote within
  a second of the bring-up starting it. Opt-out: `oneios/stop-loop-allow.patch` (for the
  OneOS fork's `switcher/assets/oneios_switch.sh`) makes the loop leave running whatever
  `control/stop-loop.allow` names, re-read at every look; the switch clears the file.
  `anbridge_up.sh` writes "zygote zygote_secondary" there before starting zygote (and
  removes it if the bring-up fails), `anbridge_down.sh` removes it. Applied by hand to the
  phone's stage on 2026-12-09 (backup `oneios_switch.sh.pre-allow`). The OneOS app
  re-stages its own pinned script before every switch it starts, so that undoes it: switch
  with oneios-tool, or rebuild the app with the patch.
- With the loop paused: system_server + agent came up headless next to HarmonyOS, the
  panel stayed with HarmonyOS, DroiTong reached USER_UNLOCK, then started its **market**
  `com.zhuoyi.appstore.lite/...main.MainActivity` → 16000001. Answer:
  `deveco/AnbridgeLauncher` (that bundle name; grid of One UI apps → AnbridgeHost).

## Status / build order

- [x] Crux 1 proven (dma-buf→EGL import on device).
- [x] Window host = DevEco project `deveco/AnbridgeHost/` (owner builds+signs).
- [x] Fusion JS API + detection params + result/Want/filter contract recovered (this doc).
- [x] Reimplement the napi .so (fusion_napi/) — FSM behaviour vs real DroiTong still to verify live.
- [x] One UI agent/producer (producer/) + on-demand bring-up via hmos-host (above).
- [x] Live test of the headless system_server bring-up next to HarmonyOS (2026-12-09, stop loop paused by hand).
- [x] Stop-loop opt-out (`oneios/stop-loop-allow.patch` + anbridge scripts); on the phone's stage, not in the OneOS app.
- [x] Build AnbridgeHost and AnbridgeLauncher (hvigor, release).
- [x] Signing SOLVED: DevEco automatic signing (owner's Huawei account, debug profile bound to
  device UDID) → HapVerify passes. Material in ~/.ohos/config; reused via hap-sign-tool.
  The OpenHarmony SDK test keys are rejected ("not from trusted root").
- [x] INSTALL code-sign gap diagnosed and patched: installd's
  `InstalldHostImpl::DeliverySignProfile` opens `/dev/code_sign` (absent on the Samsung
  kernel) → every install failed 9568404 / -773. Fix = binary patch of
  `system/lib64/libinstalls.z.so` at that function's entry (`mov w0,#0; ret` → immediate
  ERR_OK, file offset 0xfba14; impl vaddr 0xfca14). Baked into system.img by `hook.py`
  (files/lib64/libinstalls.z.so). Hot-swap by bind-mount does NOT work: installd mounts
  /system fresh from the image in its own mount namespace, so only the baked image reaches it.
- [x] PROVEN on build 25 (2026-12-10): `hdc install` AnbridgeHost → "install bundle successfully",
  then `aa start` → process alive. Runtime does NOT enforce code sign (ArkCompiler logs
  "xpm proc does not exist, do not check secure memory"; CODE_SIGN "Open device file failed ... (ignore)").
- [ ] Preinstall-at-boot needs a system-fingerprint bump too (BMS only rescans /system/app
  install_list when const.product.software/incremental.version changes); else use hdc install.
- [ ] BMS installs new /system/app HAPs only when the system fingerprint changes
  (const.product.software.version/incremental.version/name/...); build 24 kept build 23's,
  so the preinstall was not scanned. Needs a per-build fingerprint change or another install path.
- [x] Runtime bring-up chain mapped live (2026-12-10, build 25). Launcher
  `com.zhuoyi.appstore.lite` (MainActivity, skill action `com.hmos.anbridge.action.LAUNCHER`)
  runs and its napi calls `queryDesktopApps()`; "no answer from hmos-host" means the
  bring-up (anbridge_up.sh) never reached exit 0. hmos-host execs it as
  `/system/bin/sh /data/session/root/vendor/etc/anbridge/anbridge_up.sh <src> /data/session/sock`
  in its OWN mount namespace (has /system + /apex + the host /data/local/tmp/oneios + /data/session).
  The ctl socket MUST be created in that namespace — launching the agent inside
  system_server's namespace isolates the socket (relay never sees it).
- [x] One UI headless comes up once the stop loop is told to spare zygote: write
  `zygote zygote_secondary bootanim` to the switcher's `/data/local/tmp/oneios/control/stop-loop.allow`
  → "leaves running" in stop-loop.log, system_server up in ~4s. anbridge_up.sh's own allow
  write + its remove-on-failure trap is unreliable; keep One UI up regardless of agent result.
- [x] The anbridge agent (`app_process com.anbridge.producer.Main agent /data/session/sock`)
  starts fine in hmos-host's namespace (fg and bg). Earlier "agent try failed / empty log"
  was ART-cold timing right after system_server plus a leftover agent holding the ctl socket.
  anbridge_up.sh now kills any stale `com.anbridge.producer` app_process before (re)starting.
- [ ] Rebuild image with anbridge_up.sh fixes (stray-kill in; harden keep-One-UI-up + allow path)
  and do a CLEAN switch to confirm `queryDesktopApps` returns the One UI app list end-to-end;
  this session's device state was heavily perturbed by manual testing. hdc/USB drops under
  load — recover with `adb forward tcp:18710 tcp:8710` + `hdc tconn 127.0.0.1:18710`.
- [ ] Then verify a real app frame in a HarmonyOS window + input (via DroiTong → launcher → AnbridgeHost).

Deep-decompile providers (Ghidra/IDA/Hopper/Kuna) are unavailable on this Windows
host for arm64 ELF, so exact per-method marshalling is finalized against live
DroiTong behavior once staged, not by static decompilation.

## Capability bridges (2026-12-11, source only — untested; base runtime must work first)

For One UI apps hosted via anbridge: permissions, notifications, media now-playing,
NFC/camera. All added here (this worktree is canonical; the main-repo copy is stale).
- **Permissions 1:1**: `permission_map.json` maps Android→HarmonyOS. `producer/.../Bridges.java`
  `grantPermissions(pkg)` pm-grants the app's runtime perms at LAUNCH (headless, no prompt).
  `deveco/AnbridgeHost/.../module.json5` declares the mapped HMOS perms (+ `perm_*` strings).
  NFC/camera: the Android app uses One UI's real HALs while headless; the host only declares
  the perms and keeps the window focused.
- **Notifications**: `Bridges.activeNotificationsJson(pkg)` (parses `dumpsys notification`),
  control op `NOTIFS`. `HostBridge.ets` polls via `libanbridge.getNotifications` and publishes
  to `@ohos.notificationManager` with the app icon (`libanbridge.getIconPng` → PixelMap).
- **Media**: `Bridges.mediaStateJson()` (`dumpsys media_session`) + `mediaDispatch()`
  (`cmd media_session dispatch`), ops `MEDIA`/`MEDIACMD`. `HostBridge.ets` drives an
  `@ohos.multimedia.avsession` AVSession (now-playing + play/pause/next/prev/stop back).
- Wiring: agent `Main.handleClient` gains NOTIFS/MEDIA/MEDIACMD; `fusion_napi` and the host's
  own `libanbridge` (napi_init.cpp, via a `CtlRpc` to `@anbridge.ctl`) both export
  getNotifications/getMediaState/sendMediaCommand (+ getIconPng in libanbridge). dumpsys/cmd
  parsing is best-effort (One UI version-sensitive); robust upgrade = a signed listener helper.

## Home icons (2026-12-11 decision)

Owner wants Android apps as REAL SceneBoard home icons like DroiTong, not an in-launcher
list. CHOSEN: let the real DroiTong (卓易通, system app) do its native "apktohome" backed by
this fusion napi — no new code (napi already serves queryDesktopApps/getAppDisplayInfos/
getLauncherAbility→AnbridgeHost Want/detection). A genuine per-app home icon fundamentally
needs a per-app stub HAP; DroiTong mints+installs those as a system app. A third-party app
can't (Huawei-signing/HapVerify wall); the only third-party route is per-app DevEco-signed
HAPs (the deferred apk2hap tool). AnbridgeLauncher stays a fallback.

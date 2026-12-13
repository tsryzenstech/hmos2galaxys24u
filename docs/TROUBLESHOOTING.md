# Known issues and logs

## Reading the logs

With One UI on (even right after the return) and USB debugging enabled: `get_logs.sh` / `get_logs.bat`.

| File | Contents |
|---|---|
| `session_xnuhost.log` | hmos-host's log for the current or last session (name given by the fork's ABI) |
| `logs_xnuhost-*.log` | the 5 previous sessions |
| `switch.log`, `return.log`, `return.outcome`, `control_display.log` | the fork: switch, return, display helper |
| `dmesg.txt` | kernel: `hmos_compat:`, `hmos-bt:`, `hmos-sensors:`, `hmos-oobedone:` lines |
| `hilog.txt` | HarmonyOS hilog, only if the session is still active |

During a session:

```sh
adb forward tcp:8710 tcp:8710 && hdc tconn 127.0.0.1:8710 && hdc shell
```

`verbose=1` in `/data/local/tmp/oneios/data/hmos.conf` adds mounts and permissions to hmos-host's log.

## Useful lines

- `kernel module hmos_compat loaded`, then in dmesg `hmos_compat: loaded: N kprobes, ...`: a function with
  `kprobe X: -2` is off because the symbol is not in the kernel.
- `binder tracepoints not found`: no access token in binder, so many HarmonyOS services refuse their
  calls. A kernel with binder tracepoints is needed.
- `display: the display helper reports the panel at ...` / `no panel report`: the helper started or not.
- `display: the guest's composer connected`, then `guest ready: first frame (composer)`.
- `wifi: phy0 (wlan0) is the guest's` / `moving ... failed`: see below.
- `refused writing block device` in dmesg: HarmonyOS tried to write a phone partition and was
  blocked. That is fine, but it tells which service tried.

## Known issues

| Symptom | What to look at |
|---|---|
| `loading .../hmos_compat.ko failed: Exec format error` / `Invalid argument` | module built for another kernel: rebuild it with the installed firmware's source (docs/BUILDING.md) |
| The phone reboots as soon as the module is loaded (panic in `mod_sysfs_setup`) | module built without the phone's config (BTF, a different `struct module`) or with forced CRCs: docs/BUILDING.md. After the reboot KernelSU must be re-activated |
| `attaching ... to a loop device` succeeds but then `mount: I/O error` / EIO | images with the `shell_data_file` label: `tools/stage-label.sh` (docs/ONEOS.md) |
| `kernel module hmos_compat of an earlier session still in use` | a previous session did not finish its shutdown: `rmmod hmos_compat` from One UI |
| hilog: `GetSaWrap SA:N selinux denied`, `check context failed` | the guest's selinuxfs is not active: in the log `selinuxfs: the guest's own` must be present, and the module must be the one from the same runtime |
| init: `Forbid to set parameter startup.service.ctl.*` for every service | init's `getpid()` does not return 1: old module (without the kprobe on `__arm64_sys_getpid`) |
| hilog: `random_device failed to open /dev/urandom: Permission denied`, services exiting with signal 6 | `/dev` permissions: the log must contain `/dev: permissions of N nodes from /system/etc/ueventd.config` |
| `loading ... failed: Operation not permitted` | the kernel or root refuses unsigned modules |
| Black screen, `ready` comes from `bootevent.boot.completed` | no display helper in the runtime (`--display-helper`), or the composer did not find `/dev/hmos/display.sock` (hilog: `display back end`) |
| Black screen, no `ready` within 600 s | the fork returns to One UI on its own. Look for the last `xnuhost E` in the log and `init` in hilog |
| The fork refuses the runtime or the image set | see docs/ONEOS.md, "What the fork checks": the `switch.log` log tells which check failed |
| Panic with `pc : msm_gem_fault` from `RSUniRenderThre` (in `/proc/last_kmsg` after the reboot) | the guest CPU-mapped a dumb buffer of msm_drm, One UI's display. Happens with Mesa falling back to `kms_swrast` or with the allocator falling back to dumb buffers. From this version `hmos-host` does not give `/dev/dri` to the guest. If it is really needed, there is `dev_dri=1` in `data/hmos.conf` |
| First frame, but boot does not finish: `bootevent.wms.ready = false`, hilog `FetchInnerBundleInfo not found com.ohos.sceneboard` | the guest's first boot was interrupted while BMS was installing the system apps, and BMS does not repeat it. In `bmsdb.db`, `installed_bundle` has few rows, and `PreInstallExceptionMgr` lists the half-finished installs. Rename `data/userdata.img` (the next session creates a new one) and let the first boot finish |
| hilog: `HapFileRestorecon fail for path: /data/app/el1/..., errorNo: -13` for every bundle, no system app installed | -13 is `SELINUX_RESTORECON_ERROR`: `lsetfilecon()` fails because the HarmonyOS types do not exist in One UI's policy, and SELinux accepts them only from a process with CAP_MAC_ADMIN. The module gives it to the guest's processes (kprobe on `cap_capable`): the module from the same runtime is needed. Then rename `data/userdata.img` and redo the first boot |
| hilog: `VerifyCode failed due to -770` (installd), then `install module failed 8519738`: apps with native libraries, SceneBoard included, do not install | -770 is `CS_ERR_FSVERITY_NOT_ENABLED`: after the (fake) enablement of fs-verity, installd re-reads `FS_IOC_GETFLAGS` and does not find `FS_VERITY_FL`. In Samsung's LTO kernel `vfs_fileattr_get` is inlined into `ioctl_getflags`, so the module adds the flag in `ext4_fileattr_get`: the module from the same runtime is needed, then a fresh first boot |
| First boot: `cppcrash-foundation` with `DelayNotify::ExecuteTask` (`mutex lock failed: State not recoverable` or `__ubsan_handle_load_invalid_value`), then BMS uninstalls SceneBoard (`MarkPreInstallState ... isUninstalled: 1`) | use-after-free in OpenHarmony's RDB while BMS installs the apps: patch 16 is needed (`libnative_rdb` with DelayNotify's delayed task off). Then rename `data/userdata.img` and redo the first boot |
| First boot finishes but no app starts: hilog `APPSPAWN ... mkdir /mnt/sandbox/ failed` with errno 30, in init's log `Create directory '/mnt/sandbox' failed, err=30` | `/mnt` must be a tmpfs (on HarmonyOS the first init stage mounts it, which the session does not run): `hmos-host` mounts it from this version, the updated runtime is needed |
| ArkTS apps (SceneBoard, settingsdata, ...) and hianalytics die immediately: `cppcrash-*` with `Signal:SIGSYS` in `libuv.so(uv__iou_init)` | libuv uses io_uring from 5.10.186 (it decides from `uname`), and the guest's seccomp forbids it. The module makes the guest's `uname()` say `5.10.43` (parameter `uname_release`): the module from the same runtime is needed |
| With a PIN set the lock screen says "wrong PIN" even with the right one (hilog: `accountmgr ... UnlockAccount ... Failed to activate user key`, `storage_daemon ... PrepareDir ... failed to mkdir, errno 2`) | the PIN is right (the attempt counter stays at 5): storage_daemon's `PrepareStartUser` fails, which creates `/mnt/data/<user>/...` and `/storage/media/<user>`. On HarmonyOS `/mnt/data` and `/storage` are mounted by the first init stage (`MountBasicFs`), which the session does not run: `hmos-host` mounts them from this version, the updated runtime is needed |
| `host_binds` in `data/hmos.conf` has no effect (the guest still sees vendor.img's files) | `hmos-host` sees the stage mounted on `/data`: the stage's `data` folder is `/data/data`, not `/data/local/tmp/oneios/data` |
| dmesg: `CP \| Protected mode error \| WRITE \| addr=0x0930a`, then `gpu fault threshold exceeded` for render_service | Mesa writes `VPC_UNKNOWN_CNTL`, protected by the A7xx KGSL: the 26.1 build of mesa-for-android-container with the current patch is needed (docs/BUILDING.md) |
| `wifi: moving phy0 ... failed: Operation not supported` | the driver does not allow changing namespace: `netns=host` in `data/hmos.conf`, or `wifi=0` |
| No sound | `audio: hmos-audio started` in the log, `hmos-audio` lines (streams opened) in `session_xnuhost.log`, `HMOS_AUDIO` in hilog |
| AppGallery, Huawei services, Petal Maps with no network (hilog `getNetworkType netId: 0`, `Illegal answers`, `sendto failed, errno id: 1`) while ping and data work | One UI's netd eBPF filter stays active in the session: with bit 12 (`BACKGROUND_MATCH`, Android 15) of `map_netd_configuration_map` key 0, every app uid not in the allowlist is dropped, and without system_server no HarmonyOS uid gets in. Test: `netprobe UID` (uid 0 and 1000 answer, 10500 and 20020019 give `sendto: Operation not permitted`). From rt-v11, hmos-host clears bit 12 at the start of the session (log `app network: netd's background chain off for the session`); system_server puts it back on the return to One UI. `netd_background=1` in `data/hmos.conf` leaves it as is |
| Bluetooth that will not turn on | `hmos-bt:` in dmesg: UART (`bt.conf`), chip version, hmtbtfw/hmtnv files |
| Bluetooth that turns off right after turning on: hilog `hmtnv20.bin not found`, then `IHciInterface ... Init_ failed`, `startup_timer_expired`, `kill bt hidl abort` and `bluetooth_service` closed with signal 9 | the S24 Ultra has only per-board NVM (`hmtnv20.b20`, `.b39`, `.b3c`), no `.bin`: the VDI reads the board id (`board id 0x...`) and takes `hmtnv20.b<id>`. If the id does not arrive it uses the first `hmtnv20.b*` file (`no NVM for this board: using ...`) |
| Bluetooth that turns off after `controller ready at 3 Mbaud`: hilog `Waited 12001 ms for a response to opcode: 0xc03`, then `blue_host` with SIGSEGV or stuck in `VendorInterface Initialize` | the chip keeps Qualcomm's in-band sleep active: after the first response it sends `0xFE` and after a second of silence ignores commands until it receives `0xFD`. HarmonyOS's stack writes pure H4, so the VDI gives it a socket and a thread acts as a relay with the UART (wakes the chip, answers its `0xFD`, strips the IBS bytes) and discards the download's leftover events (`N stale events dropped`). The NVM deep-sleep bit (tag 27) stays as is: off, the chip stops responding after the download. Test without the stack: `bttest 0 1 3` (with `RELAY=1` it goes through the relay) |
| No sensors | `hmos-sensors:` in dmesg: if it stays on "waiting for the SSC", the QRTR broker (`/dev/hmos/qrtr.sock`) did not answer |
| No vibration | dmesg: `hmos_compat: vibrator: sec_vibrator_inputff` must be present. If `/sys/class/leds/vibrator` already existed, the node was created under another name |
| Touch dead after the screen turns off | the composer writes `2,0`/`2,1` to `/sys/class/sec/tsp*/enabled` on power-on: check the node is among the writable ones (`sys_rw`) |
| Setup stuck on the WiFi screen | enable "Remove the setup wizard" (`--no-setup-wizard`) |
| Telephony, GPS | `hmos-ril`/`hmos-gnss` (QMI) in dmesg; telephony off by default (patch 42) |
| No mobile data in HarmonyOS | in hmos-host's log the `cell:` lines: `may start a PDN on rmnet_dataN` at startup, then `the guest's PDN is up`. The `sweet-ril:` lines (copied into hmos-host's log from this version) say whether `start network` failed (with the 3GPP cause) and which APN was requested. Mobile data on in HarmonyOS's settings |
| hilog: `matchedApns is empty`, `numeric is empty`, `SimFile ObtainSimOperator: mncLength invalid` | Huawei's telephony extension reads EF_AD, EF_ICCID, GID and SPN from the RIL's "cache" (`libhril_ext`, request 10010), not with SIM IO: without an answer the MNC length stays undefined and the operator empty. The log must contain `sweet-ril: SIM: cached file 6FAD ...` |
| hilog: `query apns rowCnt = 0`, `telephony.sim.opkey0 = -1` | the operator key (opkey) is looked up with DataShare one second after the SIM is ready, when the ability manager is not there yet, and the lookup is not repeated. The RIL reports the SIM ready only after `bootevent.boot.completed` (`sweet-ril: SIM: boot completed, the SIM is reported ready`) |
| One UI's adb disappears during the session | HarmonyOS's USB jobs write to the phone's configfs: from this version the guest has its own `/config` (`/config: the guest's own tmpfs` in the log) |
| Brightness that does not change | the composer writes `/sys/class/backlight/*/brightness` with its uid: in the log `/sys: N writable nodes opened`. In hilog `backlight .../panel: max_brightness N` for each node: the composer uses the first with a value greater than 0 (the S24 Ultra's `panel` gave 0, and every level became 0) and `shm display ..., backlight <node> (max N)` tells which |
| Black screen at startup (no bootanimation), or brightness always at max and a hot phone | `panel0-backlight` (0..12750) is the real node. Power manager passes its brightness at high precision (about 217 per step of level 0-255), not 0-255: the composer maps it back to a level, then to nits with power manager's table (223 = 600 nit, the manual max; 255 = 1600) and the nits onto the node up to the panel's peak (2600 nit; `/data/hmos_backlight_peak_nits` changes it). In hilog `backlight: level N -> M of 12750`. If the node is at 0 at startup (session closed with the screen off) the composer writes the default level immediately |
| Invisible widgets, hilog `RSRenderServiceConnectionStub::COMMIT_TRANSACTION non-system callingPid 0 is denied` | the one-way transactions of the widget renderer (`com.ohos.formrenderservice`) reach render_service with pid 0: the module's kretprobe that fixes it ran out of instances (every stopped binder thread holds one). The module from this version is needed (8192 instances). On unload, dmesg says `kretprobe binder_ioctl missed N calls` if any are still missing |
| Few fps even though HarmonyOS composes at 120 Hz (`shm: 10 s` with almost all the gaps in the 120Hz column) | One UI's SurfaceFlinger keeps the LTPO panel at the minimum (`dumpsys SurfaceFlinger`: `activeMode ... vsyncRate=24.00 Hz`): with system_server stopped no one sets its policy and the helper's layer does not request a rate. From rt-v12 hmos-host forces the mode to the helper's resolution and to `panel_hz=` (120; 0 leaves it alone) with SurfaceFlinger's transaction 1035 (log `display: SurfaceFlinger set to ...`). By hand: `service call SurfaceFlinger 1035 i32 7` (1080x2340 at 120 Hz) |
| Blocks of pixels for a moment above the touched button | render_service redraws only the changed part and trusts Mesa's buffer age (in hilog `eglSetDamageRegionKHR is failed`): the display patch turns off `rosen.uni.partialrender.enabled` and `rosen.partialrender.enabled` |
| Stutter, render_service and composer_host high in `top` | in hilog every 10 s `shm: 10 s: N frames (M from render_service's layer), P% of the pixels copied`: M equal to N means the composer copies render_service's layer without the second GPU pass, P low that it copies only the changed rectangles. To exclude the rectangles: `touch /data/hmos_display_full_copy` (from the guest, hdc) makes it copy every whole frame. M is 0 if `/data/hmos_display_direct` is absent (default) |
| No bootanimation, a frozen blurred wallpaper, touch seems dead (getevent sees the touches), in hilog `GetFramebuffer, no availableBuffers` | the composer's direct path: remove `/data/hmos_display_direct` from the guest, or a composer from stage-v12 or later (there it is off if the file is absent) |
| Touch lag | `input boost: watching /dev/input/eventN (...)` in hmos-host's log: for 300 ms after each touch, render_service, composer_host, SceneBoard and the foreground app have a minimum utilization (uclamp). `input_boost=0` in `data/hmos.conf` turns it off, another value (1-1024) changes the minimum |
| `cell: rmnet_dataN: address failed (try N)` | the interface was not ready right after the modem bind: hmos-host retries up to 6 times in 1.5 s |
| Camera, fingerprint, face, NFC, eSIM | not ported: bridges to One UI's HALs are needed (see the plan in docs/ARCHITECTURE.md, "Bridges to do") |

## Back to One UI

- **Volume Up + Volume Down for 3 s**: the fork's return, in place or with a reboot.
- **Power HarmonyOS off** from its own menu: hmos-host exits with 0 and the fork returns to One UI.
- If the phone does not respond: Power + Volume Down (Samsung's forced reboot), then it starts again from One UI.

HarmonyOS's data stays in `/data/local/tmp/oneios/data/userdata.img`. To start from scratch, delete that
file.

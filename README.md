# hmos2galaxys24u

**HarmonyOS 5 (OpenHarmony) on the Samsung Galaxy S24 Ultra (SM-S928B), launched by OneOS.**

Fork of [hmos2sweet](docs/ARCHITECTURE.md#from-hmos2sweet-to-hmos2galaxys24u) (Redmi Note 10 Pro), aligned with its iter42. As there, it starts from
a **full HarmonyOS OTA package** (`update_full_base.zip`): userspace stays Huawei's, while the Kirin
drivers are replaced by selectable patches. The S24 Ultra's bootloader, however, stays **locked**, so
nothing is flashed: no kernel, `boot.img` or `super`.

HarmonyOS runs **alongside One UI** with the same mechanism as [OneOS](https://github.com/fahadalijaved23/OneOS):

1. the OneOS fork stops One UI's zygote and system_server. Samsung's kernel and vendor half (HAL,
   audioserver, surfaceflinger, modem) stay up;
2. it starts `hmos-host` in a separate namespace. `hmos-host` mounts the HarmonyOS images from a folder on the
   phone and starts HarmonyOS's `init`;
3. to go back to One UI: Volume Up + Volume Down for 3 s, or power HarmonyOS off.

> **Experimental project, never launched on a phone.** No Huawei or Samsung image is included: the script takes
> them from the packages you provide. Use the result for personal use only.

## Requirements on the phone

- Galaxy S24 Ultra **SM-S928B** (Snapdragon 8 Gen 3) with **root via KernelSU**: OneOS requires it, and so
  does loading the kernel module. OneOS does not obtain root on its own and does not bypass the bootloader:
  it only checks that it is running as root.
- The **OneOS fork with session ABI 1** (`akshaynexus/OneOS`, branch `oneios`). The original OneOS
  launches only already-known Android images and rejects the rest. See [docs/ONEOS.md](docs/ONEOS.md).
- The kernel must accept an unsigned module. That is the case with Samsung's GKI when KernelSU runs as an LKM.
- WiFi on in One UI before the switch, if you want WiFi in HarmonyOS.

## Status

Every feature already ported on sweet has an equivalent here. Nothing has been tried on the phone yet.

| Feature | On sweet | On the S24 Ultra |
|---|---|---|
| Boot, bootanimation, SceneBoard, launcher | kernel + `hmos-preinit` | 🟡 `hmos-host` + `hmos_compat.ko`: HarmonyOS init as PID 1 of its own namespace |
| Display | DRM/KMS, 1080x2400 at 120 Hz | 🟡 1440x3120 at 120 Hz on a surfaceflinger layer (the fork's display helper), brightness and power via sysfs |
| GPU | Mesa freedreno, Adreno 618 | 🟡 same Mesa, Adreno 750 (FD750) on KGSL |
| Touch, keys | evdev | 🟡 evdev, without grab (the return combo stays with the fork) |
| Lock screen with PIN/password without TEE, software HUKS | OpenHarmony REE user_auth/pin_auth (iter42) | 🟡 the same binaries (patches 46, 20, 21) |
| Audio | tinyalsa on the sm6150 card | 🟡 AAudio bridge (`hmos-audio`) to One UI's audioserver |
| WiFi | BDF from the kernel, the modem's `wlan0` | 🟡 One UI's `wlan0` moved into HarmonyOS's network namespace |
| Bluetooth | WCN3990 over UART | 🟡 WCN785x "hamilton" over UART: the UART in `bt.conf` needs verifying |
| Sensors | SSC via QRTR/QMI + hexagonrpcd | 🟡 SSC via QRTR/QMI: One UI keeps the ADSP up, a broker passes the sockets |
| Vibration | `/sys/class/leds/vibrator` (aw8624) | 🟡 the same interface, emulated by the module on the CS40L26 (force feedback) |
| Thermal | sm6150 zones, own policy | 🟡 SM8650 zones, same policy; the kernel limits stay One UI's |
| Debug (hdc) | USB gadget | 🟡 hdc over TCP, with `adb forward` (USB stays One UI's) |
| Performance (governor) | patches 14/16 | ➖ the fork handles it (raises frequencies to max for the session and restores them) |
| Coprocessors (rmtfs, pd-mapper, ...) | patches 30/34 | ➖ not needed: One UI keeps them up |
| Battery | standard HAL on power_supply | 🟡 standard HAL on Samsung's `power_supply/battery` (to be verified) |
| render_service without the Kirin camera vsync polling | `libchipset_vsync` stub | 🟡 the same binary (patch 41) |
| GPS | QMI LOC on the modem | 🟡 the same adapter, QRTR socket from the broker (patch 44) |
| Telephony: SIM, network, calls, SMS | own RIL, QMI on the modem | 🧪 the same RIL next to Samsung's, which stays active; no mobile data, because the rmnet interfaces stay with One UI (patch 42, off by default) |
| NFC | NXP PN553 with Huawei's NXP HAL | 🔴 different chip and HAL, One UI keeps them |
| IR remote | sweet's IR LED | ➖ the S24 Ultra has no IR |
| Camera | sweet's CamX in an isolated Android environment (patch 47, test) | 🔴 not yet: here the camera stack is One UI's. The plan is a bridge from sweet's camera host to One UI's camera provider |
| Fingerprint, proximity sensor | 🔴 | 🔴 not yet |

## What you need on the PC

- **Linux** (or **WSL** on Windows) with Python 3.8+, `zstd` and `curl`.
- About **25 GB free**.
- A **full HarmonyOS OTA** (`update_full_base.zip`). Tested on sweet with the Pura 70's HarmonyOS 5.1.
- The binaries are already in `prebuilt/runtime` and `patches/*/files`:
  - `hmos-host` and `hmos-audio`;
  - `hmos_compat.ko`, built for firmware **S928BXXU6EZIF** (`uname -r` =
    `6.1.162-android14-11-34343818-abS928BXXU6EZIF`). With another firmware, rebuild it with
    `build/build_kmod.sh` from the AOSP GKI source, without needing Samsung's;
  - the HarmonyOS VDIs (display, audio, Bluetooth, sensors, RIL, GPS), built against OpenHarmony 5.0.3.

  How to rebuild them is in [docs/BUILDING.md](docs/BUILDING.md).
- OneOS's display helper (`runtime/display`, built by you: for example
  `~/OneOS/runtime/display/build/android`), to pass with `--display-helper`. Without it, the session runs with a
  black screen.

## Usage

```sh
tools/fetch_tools.sh                                  # EROFS tools in tools/bin
python3 hmos2galaxys24u.py --ota ~/update_full_base.zip --runtime \
    --display-helper ~/OneOS/runtime/display/build/android
```

The same patch menu as hmos2sweet opens (number = toggle, `i3` = details, Enter = continue).
Without the menu:

```sh
python3 hmos2galaxys24u.py --ota OTA.zip --patches defaults            # defaults
python3 hmos2galaxys24u.py --ota OTA.zip --patches all,-60             # everything except debug-tools
python3 hmos2galaxys24u.py --runtime --display-helper DIR              # only the runtime package
python3 hmos2galaxys24u.py --list                                      # list the patches
```

In `out/` you get:

| File | |
|---|---|
| `hmos-image-<version>.tar.zst` | image set: `manifest.json`, `system.img`, `vendor.img`, `sys_prod.img`, ... and `hmos.conf` |
| `hmos-runtime-0.1.0-arm64.tar.zst` + `.sha256` | runtime: `runtime.json`, `bin/hmos-host`, `bin/hmos-audio`, `lib/modules/hmos_compat.ko`, the display helper |
| `get_logs.sh` / `.bat` | session logs via adb (One UI on) |
| `BUILD_INFO.txt`, `removed/` | OTA version and patches used; files removed from the images (setup wizard) |

## Launch

1. Copy the two `.tar.zst` files to the phone.
2. In the fork's app: import the runtime and the image set ("I have the file"). The app verifies them and puts them in
   `/data/local/tmp/oneios/`.
3. Start the session. The first launch creates HarmonyOS's data image (32 GB sparse, in `.../oneios/data/`) and
   takes a few minutes.
4. To go back to One UI: **Volume Up + Volume Down for 3 s**, or power HarmonyOS off. If something goes wrong, the
   fork reboots into One UI. Rebooting HarmonyOS from its own menu restarts it without leaving the session.

One UI's data is not visible to HarmonyOS. The kernel module stops HarmonyOS from writing to the phone's
partitions, from loading SELinux policy or modules, and from attaching BPF programs. HarmonyOS sees `/sys`
and `/proc/sys` read-only, except `/proc/sys/net`, which is its network namespace's. Details in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

### Debug

```sh
adb forward tcp:8710 tcp:8710 && hdc tconn 127.0.0.1:8710       # HarmonyOS shell
./get_logs.sh                                                    # session log, dmesg, hilog
```

`hmos-host`'s options can be overridden in `/data/local/tmp/oneios/data/hmos.conf`: `verbose=1`,
`netns=host`, `wifi=0`, `data_size_mb=...`, `dev_dri=1` (puts `/dev/dri` back in the guest, risk of panic),
`cell_bridge=0` (no mobile data for HarmonyOS), `cell_own_pdn=0` (no guest PDN, only One UI's if present), `cell_dns=a,b` (DNS if the PDN gives none), `own_configfs=0`
(the guest sees the phone's configfs: its USB jobs detach One UI's adb), `kill_orphan_apps=0`,
`host_binds=src:dst ...` (read-only binds in the guest's root; paths as hmos-host sees them: the stage's
`data` folder is `/data/data`). See [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## Android apps (experimental patch, opt-in)

The patch menu has an entry that is **off by default**:

> **Experimental HWID Patched - Huawei Services Patches (DroiTong, Huawei Apps outside of China)**

Enable it **only if you want it**. It makes One UI's Android apps appear as HarmonyOS windows, going through
**DroiTong** (卓易通) / the Huawei-services route, with the `anbridge` backend (NAPI bridge + relay + a
VirtualDisplay agent on the One UI side). It is **experimental** and has never been tried end-to-end on the phone;
it is for personal use only, and DroiTong and the Huawei apps may be region-restricted. Technical details in
[patches/61-android-window/BACKEND.md](patches/61-android-window/BACKEND.md) and
[docs/ANDROID_APPS_FEASIBILITY.md](docs/ANDROID_APPS_FEASIBILITY.md).

**No proprietary binary is included in the repository.** When you enable the patch, the build obtains them from
*your* files:

- **`libinstalls.z.so`** (the patch to `installd`'s code-sign that makes bundles installable on the Samsung
  kernel without `/dev/code_sign`): it is a derivative of Huawei's library, so it is not distributed. The build
  derives it **in place from your OTA's stock library** (rewriting the 8 bytes at `DeliverySignProfile`'s entry,
  `hook.py:patch_installd`). The offset is specific to your OTA's `libinstalls` build; for a different OTA it must
  be re-derived (how, in BACKEND.md).
- **The per-app HAPs** — `AnbridgeHost.hap` (the per-app window) and the fallback `AnbridgeLauncher.hap`
  (bundle `com.zhuoyi.appstore.lite`, the grid DroiTong opens as its market) — **you build and sign yourself** from
  the projects in [`patches/61-android-window/deveco/`](patches/61-android-window/deveco) with **your own** Huawei
  developer account (the DevEco signature binds your device UDID), and you put them in
  `patches/61-android-window/files/`. If they are missing, the build **warns and skips them** (not an error): the
  image is still built, but that feature will not be preinstalled and you can install the HAPs by hand with
  `bm install`.

**Our own** code (the NAPI bridge `libhmos_fusion_manager_napi.z.so`, `hmos-anbridge-relay`, the `producer/`
agent) is included as source and binaries. Preinstalling the HAPs as system apps also requires a BMS
*fingerprint* bump, which the patch applies itself (see the comments in `hook.py`).

## Repository layout

```
hmos2galaxys24u.py     converter (patch menu, OTA extraction, image set and runtime for OneOS)
lib/                   Python modules: Huawei OTA, EROFS, patches, device profile (device.py), packages
patches/NN-name/       one folder per patch: patch.json (+ hook.py) + files/ with the binaries
  61-android-window/     Android/DroiTong patch (opt-in): BACKEND.md, deveco/ (HAP sources), producer/, fusion_napi/
prebuilt/runtime/      hmos-host, hmos-audio, hmos_compat.ko (S928BXXU6EZIF)
src/
  host/                  hmos-host: the OneOS session process (session ABI 1)
  kmod/hmos_compat/      kernel module: access token, binder, hmdfs, fs-verity, cmdline, vibration, protections
  audio-bridge/          hmos-audio: AAudio on the One UI side
  display/               composer (shm backend for the session, DRM for sweet) + dma-buf heap allocator
  mesa/                  Mesa 26.1 patch: EGL OHOS platform
  audio/                 audio VDI: bridge (pcm_bridge.h) or tinyalsa
  bluetooth/ sensors/    Bluetooth VDI (WCN785x/WCN3990) and sensors (SSC via QRTR)
  userauth/ huks/ oobe/ idle/
build/                 scripts to rebuild (docs/BUILDING.md)
flash/                 get_logs
docs/                  architecture, OneOS integration, patches, building, known issues
```

## Licenses

The scripts are under Apache-2.0, the kernel module under GPL-2.0. The other parts have their own licenses, listed
in [NOTICE.md](NOTICE.md). HarmonyOS, Huawei, Samsung and Galaxy are trademarks of their respective owners. OneOS
(`fahadalijaved23/OneOS`) and its fork with session ABI 1 (`akshaynexus/OneOS`) are projects by other authors.
This project is not affiliated with any of them.

# Components and licenses

hmos2galaxys24u is a fork of hmos2sweet (same author and same licenses for the shared parts).

| Path | Origin | License |
|---|---|---|
| `hmos2galaxys24u.py`, `lib/`, `patches/*/patch.json`, `patches/*/hook.py`, `tools/`, `build/*.sh`, `flash/` | this project | Apache-2.0 |
| `src/host`, `prebuilt/runtime/bin/hmos-host` | this project (the OneOS fork's session ABI 1 `display.sock` protocol, reimplemented) | Apache-2.0 |
| `src/audio-bridge`, `prebuilt/runtime/bin/hmos-audio` | this project (Android NDK AAudio) | Apache-2.0 |
| `src/kmod/hmos_compat` | this project; the access_token_id driver is from OpenHarmony kernel_linux_5.10 (Huawei) | GPL-2.0 |
| `src/display`, `patches/10-display/files` | derived from OpenHarmony drivers_peripheral (display) | Apache-2.0 |
| `src/display/hdi-gen` | headers generated from OpenHarmony's HDI IDLs | Apache-2.0 |
| `src/audio/vdi` | audio VDI headers from OpenHarmony drivers_peripheral | Apache-2.0 |
| `src/audio/hmos_audio_vdi.cpp`, `src/audio/pcm_bridge.h`, `patches/31-audio/files` | this project (with tinyalsa, BSD-3-Clause, only in the sweet build) | Apache-2.0 |
| `src/huks`, `patches/21-huks-software/files` | OpenHarmony security_huks, OpenSSL 3 | Apache-2.0 |
| `src/userauth`, `src/oobe`, `src/idle` | this project | Apache-2.0 |
| `src/mesa`, `patches/11-gpu-mesa/files` | Mesa 3D | MIT |
| `src/sensors/hmos_sensors_vdi.cpp`, `patches/39-sensors-hal/files` | this project | Apache-2.0 |
| `src/sensors/vdi` | sensors VDI headers from OpenHarmony drivers_peripheral | Apache-2.0 |
| `src/bluetooth`, `patches/35-bluetooth/files` | this project (QCA sequence as in Linux btqca/hci_qca) | Apache-2.0 |
| `src/iam`, `patches/46-pin-lock/files` | OpenHarmony drivers_peripheral user_auth 3.0 / pin_auth 2.1 (REE) | Apache-2.0 |
| `src/ril`, `src/gnss`, `patches/42-ril/files`, `patches/44-gnss/files` | hmos2sweet (RIL and GNSS over QMI/QRTR) | Apache-2.0 |
| `src/stubs`, `patches/41-chipset-vsync-stub/files` | hmos2sweet | Apache-2.0 |
| `patches/50-remove-setup-wizard/files`, `patches/60-debug-tools/files` | sqlite | public domain |
| `build/sysroot-base.tar.xz` | musl (MIT), LLVM libc++ (Apache-2.0 with LLVM exception), Linux UAPI (GPL-2.0 WITH Linux-syscall-note), libdrm (MIT) | various |
| `tools/bin` (downloaded) | sekaiacg/erofs-utils | GPL-2.0 / Apache-2.0 |

Not included:

- Huawei and Samsung images or libraries: `hmos2galaxys24u.py` reads them from the packages the user provides;
- OneOS (fahadalijaved/OneOS, Apache-2.0) and its fork with session ABI 1, which are installed separately. No code
  was copied from OneOS: the session scripts derived from OneLineage are not reusable elsewhere by their authors'
  choice;
- OneOS's display helper (`oneios-display`): the user builds it and adds it to the runtime package with
  `--display-helper`.
- the proprietary inputs of the experimental Android patch (`patches/61-android-window`, off by default):
  - `files/lib64/libinstalls.z.so` — a derivative of Huawei's library; the build derives it in place from the
    user's own OTA stock library (it is not distributed);
  - `files/AnbridgeHost.hap` and `files/AnbridgeLauncher.hap` (bundle `com.zhuoyi.appstore.lite`, zhuoyi's) —
    the user builds and signs them from the projects in `deveco/` with their own Huawei account (the signature
    binds the device UDID). The project's own code (NAPI bridge, relay, `producer/` agent) is included (Apache-2.0).

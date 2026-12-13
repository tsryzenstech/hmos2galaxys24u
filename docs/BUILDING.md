# Rebuilding

Everything builds on Linux or WSL. The variables are in `build/env.sh`.

> **WSL: watch the disk space.** WSL's virtual disk (`ext4.vhdx`) grows on the disk it sits on and does not
> shrink on its own. On 2026-11-20 the GKI kernel, the extracted OTA and the images filled C: down to 0 bytes and
> WSL started giving I/O errors. Moving the distribution to a larger disk fixes it:
> `wsl --shutdown`, then `wsl --manage Ubuntu --move D:\WSL\Ubuntu`.
> About 40 GB are needed: OTA 5.3 GB, extracted images 7 GB, temporary trees, image set, GKI kernel.

| What | Script | Needs | In the repository |
|---|---|---|---|
| `hmos-host`, `CameraDaemon` (idle), `hmos-oobedone`, `sqlite3` | `build/build_static.sh` | `aarch64-linux-gnu-gcc` (static glibc) | yes (`prebuilt/runtime/bin`, `patches/*/files`) |
| `hmos-audio` | `build/build_ndk.sh` | Android NDK r28 (`NDK=`) | yes |
| `hmos_compat.ko` | `build/build_kmod.sh` | compiled AOSP GKI android14-6.1 kernel (below) | yes, for S928BXXU6EZIF |
| composer + allocator, audio VDI, Bluetooth library, sensors VDI, RIL, GNSS | `build/build_ohos.sh` | `fetch_oh_sources.sh` (OpenHarmony 5.0.3), a sysroot (`make_sysroot.sh <work>` with the OTA, or `make_stub_sysroot.sh`), clang 15+ and lld | yes |
| userauth stub, HUKS | `build/build_ohos.sh` (`ONLY="userauth huks"`) | as above, plus the HUKS/OpenSSL sources | yes (from the hmos2sweet build) |
| user_auth/pin_auth REE (patch 46) | `build/build_iam.sh` | `IAMLIBS`, generated HDI headers (see the script) | yes (from the hmos2sweet iter42 build) |
| Mesa (libEGL/GLES/gallium) | `build/build_mesa.sh` | `MESA_SRC` (26.1-devel of mesa-for-android-container, with gallium on kgsl; see below) | yes (without `VPC_UNKNOWN_CNTL`) |

Without the OTA (this is how it went on 2026-11-20):

```sh
export WORK=~/hmos-build/work        # outside /mnt/c: a few GB are needed
REPOS="drivers_interface drivers_peripheral hdf_core graphic_graphic_surface commonlibrary_c_utils communication_ipc   hiviewdfx_hilog hiviewdfx_hitrace third_party_libdrm third_party_bounds_checking_function" build/fetch_oh_sources.sh
build/make_stub_sysroot.sh
HMOS_STUB_SYSROOT=1 ONLY="display audio bt sensors ril gnss" build/build_ohos.sh
```

Notes:

- **Tag 5.0.3.** The sources must come from OpenHarmony 5.0.3, not 5.1.0: HarmonyOS 5.x implements the
  5.0 VDI interfaces and 5.1 changed the composer's (`FastPresent`, `UpdateHardwareCursor`).
- **Stub sysroot.** `make_stub_sysroot.sh` creates a sysroot with empty libraries that have the sonames of the
  real ones. `build/check_imports.py` then compares each library's imports with the hmos2sweet build, made
  against the real HarmonyOS libraries. A function imported only by the new build must be in the libc
  (musl headers), otherwise it is an error.
- **Verified.** The 7 compiled libraries:
  - additionally import only `socket`, `connect`, `send`, `recv`, `recvmsg`, `glob`, `globfree`, `atoi`,
    `strrchr`, `fgets`, `strcspn`;
  - have the same `NEEDED` and `SONAME` as hmos2sweet;
  - export all the symbols hmos2sweet exported.

  The composer does not use `std::string` in the shm backend, on purpose.

With an OTA the sysroot is the real one. This is how it went with `ADY-AL10 5.1.0.128`:

```sh
python3 hmos2galaxys24u.py --ota OTA.zip --patches none --no-pack   # extracts the OTA into ../work/ota
build/make_sysroot.sh ../work
build/build_ohos.sh                                                # checks the symbols with check_syms.sh
```

Result: all 19 libraries in `patches/*/files` resolve every symbol against the OTA's libraries
(`check_syms.sh`: 0 missing). These include the ones taken from hmos2sweet: Mesa, HUKS, userauth, PIN lock
and the vsync stub.

**Mesa on the Adreno 750.** The 26.1 build from hmos2sweet recognizes the FD750, but in the session every submit
failed: the phone's KGSL kernel protects register 0x930a (`VPC_UNKNOWN_CNTL` on the A7xx), which gallium freedreno
writes in `fd6_emit_restore`. A "CP Protected mode error" in the kernel and `EDEADLK` on every subsequent submit
follow.

The tree is [mesa-for-android-container](https://github.com/lfdevs/mesa-for-android-container), branch
`dev/adreno-main`, at commit `409cc471f2a3`: the latest 26.1.0-devel of that branch, the same tree as
hmos2sweet. It is the only one with gallium freedreno's KGSL backend (`src/freedreno/drm/kgsl`). Upstream Mesa 26.3
and OneOS's `external/mesa-droidvm` do not have it, and there the kgsl screen fails. The phone's KGSL answers
`DRM_IOCTL_VERSION` with ENOTTY: in this tree `fd_device_new` takes it for KGSL precisely because the DRM version
is missing.

```sh
git clone --filter=blob:none -b dev/adreno-main https://github.com/lfdevs/mesa-for-android-container mesa
git -C mesa checkout 409cc471f2a3
MESA_SRC=$PWD/mesa build/build_mesa.sh
```

`src/mesa/0001-*.patch` is made against that tree:
- adds the EGL OHOS platform;
- adds `ohos` to `meson.options`;
- adds the OHOS fields to `egl_dri2.h` and the constants `EGL_PLATFORM_OHOS_KHR` 0x34E0 / `EGL_NATIVE_BUFFER_OHOS`
  0x34E1. The hmos2sweet patch did not contain them;
- removes the `VPC_UNKNOWN_CNTL` write in `fd6_emit.cc`.

`build_mesa.sh`:
- applies the patch if `platform_ohos.c` is missing;
- configures with `--wrap-mode=nofallback`, so meson does not build libarchive and libxml2, which are only needed
  by the debug tools;
- links zlib to HarmonyOS's `libshared_libz.z.so`. The sysroot's `libz.so` is a link to libc;
- updates the versioned name of `libgallium` in `patch.json`.

`make_sysroot.sh` takes each library from the shortest `lib64` path and discards the ArkTS modules. Before,
`libutils.z.so` ended up pointing at the NAPI module of the same name and the link failed.

## The kernel module

A module loads only in the kernel it was built for. Two conditions:

- **vermagic**: the version string and the options must match;
- **symbol CRCs** (`CONFIG_MODVERSIONS`): every imported symbol must have the same CRC as the kernel.

The Samsung kernel is a GKI android14-6.1: for the KMI symbols, the list Google freezes, the CRCs are the
same as Google's GKI kernel. So the AOSP source is enough, without Samsung's:

The config, however, must be **the phone's**, not `gki_defconfig`: the CRCs match with the latter too, but the
`struct module` struct does not (with the phone's BTF it is 0x440 bytes), and a module with the wrong struct
panics the kernel in `mod_sysfs_setup` as soon as it is loaded (happened on the phone).

```sh
git clone --depth 1 -b android14-6.1 https://android.googlesource.com/kernel/common ~/hmos-build/common
adb shell su -c "cat /proc/config.gz" > phone-config.gz
cd ~/hmos-build/common
zcat ../phone-config.gz > .config
scripts/config -d TRIM_UNUSED_KSYMS       # Samsung's kernel exports symbols AOSP would trim
make ARCH=arm64 LLVM=1 HOSTCC=gcc HOSTCXX=g++ olddefconfig
make -j$(nproc) ARCH=arm64 LLVM=1 HOSTCC=gcc HOSTCXX=g++ Image modules      # Module.symvers
cd -
S24U_KERNEL=~/hmos-build/common KRELEASE=$(adb shell uname -r) \
  PHONE_KMODS=<folder with the .ko files from the phone's /vendor_dlkm and /system_dlkm> build/build_kmod.sh
```

Notes:

- Without a system `ld.lld`, the NDK's clang is needed in the `PATH`; `build/env.sh` adds it on its own.
- BTF stays on, like on the phone: `pahole` (1.25 is fine) is needed in the `PATH`. If the distribution does not
  have it, just extract the `dwarves` package into a folder and put its `usr/bin` in the `PATH` (and its
  `usr/lib/x86_64-linux-gnu` in `LD_LIBRARY_PATH`).
- `PHONE_KMODS` is optional: `build_kmod.sh` compares the module's CRCs with those of the phone's modules
  (`__versions`) and stops if it finds a different one. Never force the CRCs by hand: the right CRC with the
  wrong struct is exactly the panic case.
- `KRELEASE` is the phone's version string. The module in `prebuilt/runtime/lib/modules` is built
  for `6.1.162-android14-11-34343818-abS928BXXU6EZIF` (firmware S928BXXU6EZIF, from OneOS's notes). With
  another firmware it must be rebuilt.

`build_kmod.sh` also checks, after the build:

- that every imported symbol is in the KMI lists (`android/abi_gki_aarch64*`): a symbol off the list does not
  exist in the Samsung kernel. `input_ff_upload`, `input_ff_erase` and `input_inject_event` are not there, which
  is why the module looks them up with kallsyms;
- that every function hooked with kprobe or looked up with kallsyms exists in `System.map`.

Verified on 2026-11-20:

- compiles with `W=1` with no warnings, clang 19 from the NDK;
- vermagic equal to the phone's;
- 73 imported symbols, all in the KMI;
- 33 functions hooked or looked up, all present, none with `NOKPROBE_SYMBOL`.

This check found a real bug: `mnt_user_ns` in 6.1 is `inline`, so kallsyms would not have found it
and the load would have failed.

**Not yet loaded on the phone.** A kernel that accepts an unsigned module is needed
(`CONFIG_MODULE_SIG_FORCE` off in the GKI; KernelSU in LKM mode proves it).

## The display helper

`oneios-display` (helper, `.so` and `.dex`) belongs to OneOS (`runtime/display`). It is built there with `make`,
which requires NDK, JDK and `d8`. Then you pass it with `--display-helper <folder with the three files>`.

## What has been verified

- `hmos-host`: compiles static for aarch64 with no warnings (`-Wall -Wextra`).
- `hmos-audio`: compiles with NDK r28 (API 31).
- `hmos_compat.ko`: built against the GKI android14-6.1 for the phone's kernel. vermagic, KMI and hooked
  functions checked (above).
- The HarmonyOS VDIs: built against the OpenHarmony 5.0.3 headers and linked against the OTA 5.1.0.128
  libraries. Symbols, `NEEDED` and exports checked (above).
- The converter:
  - `--list`;
  - `hmos.conf`;
  - runtime package with the display helper (checksum verified);
  - image set from the OTA `ADY-AL10 5.1.0.128`;
  - `check_built`: all 24 patches have their files.

Nothing has been run on the phone yet.

# Launching via OneOS

## Why OneOS

The S24 Ultra's bootloader stays locked, so you cannot boot a different kernel or flash partitions.
[OneOS](https://github.com/fahadalijaved23/OneOS) (fahadalijaved/OneOS) runs a second system **on top of One UI's
kernel**:

- it stops zygote and system_server;
- it mounts the guest system from a folder;
- it starts it in a mount namespace;
- it returns to One UI without rebooting, or with a reboot if something goes wrong.

OneOS **requires root** (tested with KernelSU) and only checks for it: it does not obtain it and does not touch the
bootloader.

## Which OneOS

The original OneOS launches only **Android** systems (a `system.raw` with its own zygote and system_server). It
accepts only images whose size and SHA-256 it knows (`Images.kt`). HarmonyOS is not Android, so it cannot be one
of those guests.

hmos2galaxys24u instead uses the **session ABI 1** of the OneOS fork: `akshaynexus/OneOS`, branch
`oneios`. Its interface is described in `oneos/interface.md` of the OneOS repository. That fork:

- imports a **runtime package** (`runtime.json` + binaries) and an **image set** (`manifest.json` + files);
- puts them in `/data/local/tmp/oneios/{runtime,image,data,session}`;
- stops zygote and starts `runtime.json:xnuhost` in a new mount namespace, with the stage mounted on `/data`;
- starts the display helper `runtime/bin/oneios-display`;
- returns to One UI when the process ends, with Volume Up + Volume Down or without `session/ready` within 600 s.

hmos2galaxys24u produces both packages. The `xnuhost` field of `runtime.json` points to `bin/hmos-host`.

### What hmos-host does to honor the ABI

| ABI rule (section 5) | hmos-host |
|---|---|
| stay in the mount namespace with every process | hmos-host stays in the session's. HarmonyOS has a mount namespace that is a child of it (with `pivot_root` on `session/root`: init does `setns` into its own namespace, and a `chroot` would take it back to One UI's root), plus its own UTS, IPC and network. Samsung's kernel has no PID namespace: if hmos-host dies, even by SIGKILL, the module kills every HarmonyOS process |
| write only to `data/` and `session/` | images mounted read-only, HarmonyOS data in `data/userdata.img`, `/sys` and `/proc/sys` read-only to HarmonyOS. The kernel module denies writes to the phone's block devices |
| `session/ready` at the first frame | at the composer's first flush (or at `bootevent.boot.completed`) |
| exit = return | HarmonyOS `reboot` (the module kills init and writes to `guest_exit` what was requested) restarts it in place, up to 8 times without ready; power-off or SIGTERM closes the session |
| SIGTERM: 20 s to close | SIGTERM to the HarmonyOS processes, 5 s, then SIGKILL to all; hmos-audio 1 s, then SIGKILL; `syncfs` on the data, unmount, `rmmod` (about 2 s in all) |
| no key grabs, no realtime threads, no `/sys/power`, no reboot | same |
| log lines read by the fork | same format: `[s.ms] xnuhost I ...`, `xnuhost: session ABI`, `guest ready: first frame`, `stopping: ...`, `exit N` |

The things that stay with One UI during the session: kernel, init, vendor HAL, surfaceflinger and composer (the panel),
audioserver, netd, vold, keystore2, modem. HarmonyOS uses the former through hmos-host's bridges:

- display: memfd + `display.sock`;
- audio: AAudio;
- sensors: QRTR broker;
- hdc: TCP relay;
- WiFi: moves `wlan0` into its own network namespace.

### What the fork checks (read in akshaynexus/OneOS, branch `oneios`, 2026-11-20)

`Oneios.kt` (`OneiosManifests.parse`, `pairProblem`) and `oneios_switch.sh`:

- **`runtime.json`**: `format` 1, `version`, `files` (paths, sizes, SHA-256, modes 0644/0755),
  `session_abi` 1, `xnuhost` (one of the files, mode 0755, root arm64 ELF), `image_formats`. The `arch` field is
  optional, but if present must be `arm64`.
- **`manifest.json`**: `format` 1, `version`, `files`. `os`, `device` and `build` are not checked.
- **`name`**: optional, but if present must be `oneios-runtime` / `oneios-image`. For this reason our packages
  **have no `name`**: their identity is in `os: "HarmonyOS"` and in the `hmos2galaxys24u` key, which the fork
  ignores.
- **Phone**: on a model other than the S24 Ultra (SM-S928, e3q, SM8650) the fork warns but does not refuse. The
  "experimental" check in the app applies to every guest.
- **Process and helper**: the process name is not checked. The fork recognizes the session by its mount namespace
  and cgroup. The display helper is `runtime/bin/oneios-display`, started with
  `--session <stage>/session --takeover --wait 60`.
- **Cosmetic only**: the fork's launch screen says "Starting iOS 27".

No check refuses a non-iOS guest that honors session ABI 1. Two things remain:

- **Stage folder**: it is shared with OneOS (`/data/local/tmp/oneios`). A HarmonyOS image set replaces the
  iOS one. HarmonyOS's data (`data/userdata.img`, `data/hmos.conf`) stays until you delete it.
- **Image set format**: it is 1, like OneOS's. So as not to boot an iOS image set by mistake,
  `hmos-host` refuses a `manifest.json` without `"HarmonyOS"`.

Not read: the fork's `OneiosImport.kt`, `oneios_root.sh` and `Profiles.kt`.

## Without the fork's app

The app is only there to import the packages and press "launch". The fork's session scripts
(`oneios_switch.sh`, `oneios_return.sh`, the watcher) stay on the phone in `/data/local/tmp/oneios` after the
first install, and OneOS's `oneios-tool` (`tools/oneios-tool`) uses them over adb. From the PC, with the phone
connected and root granted to the shell:

```sh
oneios-tool phone stage runtime <folder of the unpacked runtime>     # runtime.json + bin/ + lib/
oneios-tool phone stage image   <folder of the unpacked image set>   # manifest.json + images + hmos.conf
adb shell su -c "sh /data/local/tmp/oneios/oneios_switch.sh --check" # must end with PREFLIGHT OK
tools/stage-label.sh                                                  # see below
oneios-tool phone switch --version-code 151
```

The return stays the fork's: Volume Up + Volume Down, or
`adb shell su -c "echo x > /data/local/tmp/oneios/session/return.request"`.

`tools/stage-label.sh` (on the PC, via adb) labels the stage's images as
`u:object_r:vold_data_file:s0`. The loop driver reads the files in the kernel's context, and One UI's policy does
not let it read `shell_data_file`, the label the files have after an `adb push`: without this step every read
from the loops gives EIO. hmos-host tries to relabel them itself, but inside the session `/data/image` is
read-only.

Starting `hmos-host` by hand, with zygote stopped by you, works technically, but without the fork's safe return
path (watcher, key combo, checks, emergency reboot). It is not recommended.

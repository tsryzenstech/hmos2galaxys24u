# Patch 61 — Android apps in a HarmonyOS window ("anbridge")

**Status: experimental, `default:false`. Architecture B of `docs/ANDROID_APPS_FEASIBILITY.md`.**
This patch builds the seamless path: run One UI's own Android framework (already present on
the device) headless on a **virtual display**, and bridge each app frame **zero-copy** into a
HarmonyOS window, forwarding touch/key back. It does **not** use a container (impossible here:
no PID_NS/USER_NS, no `/proc/checkpoint` — see the feasibility doc).

## Why this can work (proven on-device 2026-12-08)
- The host **is** Samsung One UI Android (init pid 1, all HALs, `surfaceflinger`, `zygote`
  alive; framework stopped while HarmonyOS runs). One UI fully installed (732 pkgs). So apps
  run **natively** on real Android — no translation, full compatibility/speed.
- HarmonyOS GPU = **Mesa freedreno on kgsl** and its EGL exports
  **`EGL_EXT_image_dma_buf_import(+_modifiers)`**. Host and guest share `/dev/kgsl-3d0` and the
  same `qcom,*` dma-buf heaps. ⇒ a gralloc buffer produced by Android can be imported by
  HarmonyOS as an `EGLImage` **zero-copy** (pass DRM fourcc + Qualcomm UBWC modifier + plane
  layout). This is the enabler; it is why B is feasible.
- fds cross the OS boundary trivially: one shared kernel, no PID namespace ⇒ a dma-buf fd
  passed over a Unix socket (SCM_RIGHTS) is valid on both sides.

## Data flow
```
  ┌─────────────── One UI Android (framework, headless) ───────────────┐
  │  target app → WindowManager → VirtualDisplay (ImageReader surface)  │
  │                         │ Image→HardwareBuffer (gralloc dma-buf)    │
  │  anbridge_producer (app)┘  AHardwareBuffer_sendHandleToUnixSocket   │
  └───────────────────────────────┬────────────────────────────────────┘
            SCM_RIGHTS fds + anbridge_frame_hdr (unix socket @anbridge)
  ┌───────────────────────────────┴────────────────────────────────────┐
  │  anbridge_renderer (.so inside the HarmonyOS launcher HAP)           │
  │   recv fds → eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) → GL texture   │
  │   → draw to the XComponent's OHNativeWindow (EGL window surface)     │
  │  HAP touch/key  → anbridge_input_ev → producer → inject to vdisplay  │
  └──────────────────────────────────────────────────────────────────┘
```

## Components in this patch
- `protocol/anbridge_proto.h` — the shared wire protocol (frame header + input events).
- `renderer/anbridge_renderer.cpp` — HarmonyOS side. Receives dma-buf fds, imports as
  `EGLImage`, draws to an `OHNativeWindow`. Built with `build/ohos-clang++` → a `.so` loaded by
  the launcher HAP. Standalone test entrypoint `ANBRIDGE_TEST` renders one received frame.
- `producer/` — Android side (NDK/Kotlin). `anbridge_producer.cpp` (JNI: HardwareBuffer→fds
  over socket, input injection) + `VirtualDisplayService.kt` (creates the VirtualDisplay +
  ImageReader, launches target apps onto it). Built with the Android NDK (`build/build_ndk.sh`).
- `scripts/anbridge_up.sh` / `anbridge_down.sh` — bring One UI's framework up **without letting
  SurfaceFlinger seize the panel** (derived from `oneios_return.sh`), and tear it back down to
  the hosted state. This is the one step with real device risk (see Crux 2).
- `launcher/` — ArkTS launcher HAP skeleton (app list + XComponent window + input capture).
  Assembled in DevEco (needs the SDK); the native renderer `.so` is built here.

## The three cruxes
1. **GPU dma-buf import — SOLVED.** Mesa freedreno + `EGL_EXT_image_dma_buf_import_modifiers`,
   shared kgsl/heaps. Implemented in `renderer/`.
2. **SurfaceFlinger must NOT own the physical panel — OPEN, owner-present experiment.**
   When One UI's framework boots, its SurfaceFlinger initialises the primary (physical) display
   via the QTI composer HAL and would fight HarmonyOS's `composer_host` for the DRM master of
   `/dev/dri/card0`. We must boot it so its *only* outputs are virtual. Candidate levers to test
   on-device (in `anbridge_up.sh`, each reversible, One UI already stoppable/startable):
   - leave HarmonyOS as DRM master so the QTI composer cannot attach the panel → SF falls back
     to virtual-only (needs empirical confirmation it degrades gracefully, not crashes);
   - `ro.surface_flinger.*` / `debug.sf.*` headless/primary-virtual options;
   - a stub composer that advertises no physical display to this SF instance.
   This is the make-or-break device experiment; do it with the owner present (recoverable by
   reboot + re-switch).
3. **Input injection — path chosen.** `/dev/uinput` virtual touch device bound to the virtual
   display, or `InputManager.injectInputEvent` with the display id. Implemented in `producer/`.

## Build
- Renderer: `SYSROOT=... build/ohos-clang++ -O2 -shared -o libanbridge_renderer.z.so \
  renderer/anbridge_renderer.cpp -lEGL -lGLESv3 -lnative_window` (see file header for the exact
  link set; `-DANBRIDGE_TEST` for the standalone tester).
- Producer JNI: `build/build_ndk.sh` (Android NDK, arm64-v8a, API 34). The Kotlin app is built
  with Gradle against One UI's SDK level.
- The launcher HAP is assembled in DevEco Studio; drop `libanbridge_renderer.z.so` into its libs.

## Test (owner present)
1. Build renderer + producer. Install the producer APK into One UI's `/data` (it is already
   there as a user app once One UI framework runs).
2. `scripts/anbridge_up.sh` → confirm One UI framework is up **and HarmonyOS still owns the
   panel** (Crux 2). Read `logcat` for SurfaceFlinger display init.
3. Run `anbridge_renderer --test` in the guest against a producer-served frame to prove the
   dma-buf import + draw (isolates Crux 1 end-to-end).
4. Launch an app with `anbridge_launch.sh <pkg>`; verify it renders in the HarmonyOS window and
   touch works.
5. `scripts/anbridge_down.sh` → back to plain HarmonyOS.

Nothing here is wired into the default boot; the patch only stages the binaries/scripts.

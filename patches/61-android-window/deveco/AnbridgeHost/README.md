# AnbridgeHost — per-Android-app HarmonyOS window host

This is the **one piece that must be built in DevEco Studio** (ArkTS → .abc + the
native `.so`, then signed). Everything else of the Android-window bridge
(`anbridge`) is built with the OHOS C++ toolchain in this repo.

## What it does

`WindowHostAbility` is a `launchType: "specified"` UIAbility. When DroiTong
launches an Android app, the (reimplemented) fusion-napi backend returns a Want
that targets this ability with the Android package name. The ability shows a
full-screen `XComponent`; its surface is handed to `libanbridge.so`
(`anbridge_renderer.cpp`, proven on-device as Crux 1), which connects to the
per-app producer socket `@anbridge.<pkg>`, imports the app's gralloc dma-buf
frames as `EGLImage` on Mesa freedreno and draws them. Touches are forwarded
back and injected into the app on its One UI VirtualDisplay.

Because the launch mode is `specified` and `MyAbilityStage.onAcceptWant()` keys
on the package, each Android app gets exactly one window; re-tapping its DroiTong
icon refocuses the existing window.

## The integration contract (must match the fusion-napi backend)

The backend's `GetLauncherAbility(pkg)` must return a Want equal to:

```
{
  bundleName:  "com.hmos.anbridge.host",
  abilityName: "WindowHostAbility",
  parameters: {
    "anbridge.pkg": "<android.package.name>",   // REQUIRED: selects @anbridge.<pkg>
    "anbridge.w":   <vdisplay width px>,          // optional
    "anbridge.h":   <vdisplay height px>          // optional
  }
}
```

DroiTong then calls `startAbility(want)` as it already does — no DroiTong change
needed; only the Want's target moves from the dead anco host to this ability.

## Build & install

1. Open this folder in DevEco Studio. Let it migrate SDK/hvigor versions to your
   install if prompted. Adjust `build-profile.json5` `compatibleSdkVersion` to
   your SDK label for OpenHarmony 7.0.0.111 if needed.
2. Set a **system/HOS signing profile** (this must be a system app so SceneBoard
   lets it host a window launched by DroiTong, another system app). If you only
   have a normal cert, it can still run when pushed to `/system/app` on the
   temprooted device, but verify `exported`/visibility is honored.
3. Build the HAP. Install it as a system app: push the signed `.hap` into the
   image (a patch will place it under `/system/app/AnbridgeHost/`) or
   `bm install` it during bring-up for testing.

## Files

- `entry/src/main/ets/entryability/WindowHostAbility.ets` — reads the Want, loads the page.
- `entry/src/main/ets/myabilitystage/MyAbilityStage.ets` — per-package instance key.
- `entry/src/main/ets/pages/HostPage.ets` — full-screen XComponent + touch forwarding.
- `entry/src/main/cpp/napi_init.cpp` — captures the XComponent surface, exposes `start/stop/postInput`.
- `entry/src/main/cpp/anbridge_renderer.cpp` — the proven dma-buf→EGL renderer (per-package socket).
- `entry/src/main/cpp/anbridge_proto.h` — the shared wire protocol.

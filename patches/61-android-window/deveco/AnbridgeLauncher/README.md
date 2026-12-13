# AnbridgeLauncher — the Android-apps grid DroiTong opens

Second DevEco project of the anbridge bridge, next to `../AnbridgeHost`. ArkTS only,
no native code: it builds without the NDK.

## Why it exists

Once the Android side reports ready (`getRunningStatus` → 10, USER_UNLOCK), DroiTong's
main icon always starts its **market** with an explicit Want:

```
bundleName:  "com.zhuoyi.appstore.lite"
abilityName: "com.zhuoyi.appstore.lite.main.MainActivity"
action:      "action.system.home", entities: ["entity.system.home"], no moduleName
```

(MainController `MARKET_BUNDLENAME` / `MARKET_ABILITYNAME`, `createWant`). On a real
device that bundle is the Zhuoyi app store running as an anco app. Here it does not
exist: `startAbility` fails with 16000001 and DroiTong shows "Target environment loading
error, please retry" (`dialog_startAbility_failed`). Seen live on 2026-12-09.
DroiTong never asks the napi for this Want (`getLauncherAbility` is not called for the
market), so the only fix is a HarmonyOS bundle with that name.

## What it does

`com.zhuoyi.appstore.lite.main.MainActivity` (singleton) shows a grid of One UI's
Android apps. It loads the same native module DroiTong uses
(`loadNativeModule('@ohos.hmos_fusion_manager_napi')`, our anbridge backend) and calls:

- `queryDesktopApps()` — the app list, already filtered by the One UI agent
  (Play Store installs + user-installed apps);
- `getDownloadingAppIcon(pkg)` — each icon as PNG bytes;
- `getLauncherAbility(pkg)` on tap — the agent starts the app on a VirtualDisplay and
  the napi returns the Want for `AnbridgeHost`'s `WindowHostAbility`, which the page
  passes to `startAbility`.

A second tap on DroiTong's icon (`onNewWant`) reloads the list. Logs: hilog domain
`0xF0AC`, tag `anbridge-launcher`.

## Build, sign, ship

Sign it in DevEco with the owner's own Huawei developer certificate and profile (same as
AnbridgeHost) and copy it to `../../files/AnbridgeLauncher.hap`. The OpenHarmony test keys
of the SDK (`../sign_haps.sh`) are NOT accepted: HarmonyOS 7's HapVerify rejects that chain
("it do not come from trusted root", 9568257), tested 2026-12-09. `hook.py` puts each HAP in
`/system/app/<name>/` and registers it in
`/system/etc/app/install_list.json`.

## To verify on the device

- Whether a non-DroiTong app may load `@ohos:hmos_fusion_manager_napi`. If the module
  loader refuses it, the page shows "The Android side is not reachable" with the loader
  error as detail, and hilog has `loading the fusion module failed`.
- That DroiTong's StartingWindowPage closes itself once the market ability starts
  (its appStart callback calls `terminateSelf` on success).

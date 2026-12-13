import { Want } from '@kit.AbilityKit';
import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

// Talks to One UI through the same native module DroiTong uses
// (/system/lib64/module/libhmos_fusion_manager_napi.z.so, replaced by the anbridge
// backend). That module already does everything a launcher needs over the agent's
// control socket:
//   queryDesktopApps()            -> [{ bundleName, label, ... }] (filtered by the agent:
//                                    Play Store installs + user-installed apps)
//   getDownloadingAppIcon(pkg)    -> ArrayBuffer with the app's icon as PNG
//   getLauncherAbility(pkg)       -> Want for AnbridgeHost's WindowHostAbility, after the
//                                    agent has started the app on a VirtualDisplay
// All three bring One UI's framework up first when it is down.

const DOMAIN: number = 0xF0AC;
const TAG: string = 'anbridge-launcher';

interface AppDesc {
  bundleName: string;
  label: string;
}

export class AndroidApp {
  bundleName: string;
  label: string;
  icon: image.PixelMap | undefined = undefined;

  constructor(bundleName: string, label: string) {
    this.bundleName = bundleName;
    this.label = label;
  }
}

// Kept as Object: ArkTS allows ESObject only in locals, so each caller casts.
let fusionModule: Object | undefined = undefined;

function fusion(): Object {
  if (fusionModule === undefined) {
    try {
      fusionModule = loadNativeModule('@ohos.hmos_fusion_manager_napi');
      hilog.info(DOMAIN, TAG, 'fusion module loaded');
    } catch (e) {
      // the page shows "Android side not reachable" with this as detail
      hilog.error(DOMAIN, TAG, 'loading the fusion module failed: %{public}s', JSON.stringify(e));
      throw new Error('fusion module: ' + JSON.stringify(e));
    }
  }
  return fusionModule as Object;
}

export async function listApps(): Promise<AndroidApp[]> {
  const f: ESObject = fusion() as ESObject;
  const descs: AppDesc[] = await (f.queryDesktopApps() as Promise<AppDesc[]>);
  const apps: AndroidApp[] = [];
  for (const d of descs) {
    if (d.bundleName) {
      apps.push(new AndroidApp(d.bundleName, d.label ? d.label : d.bundleName));
    }
  }
  apps.sort((a: AndroidApp, b: AndroidApp) => a.label.localeCompare(b.label));
  hilog.info(DOMAIN, TAG, '%{public}d apps', apps.length);
  return apps;
}

// Fills app.icon where the agent has one; a missing icon keeps the default tile.
export async function loadIcons(apps: AndroidApp[]): Promise<void> {
  const f: ESObject = fusion() as ESObject;
  for (const app of apps) {
    try {
      const buf: ArrayBuffer = await (f.getDownloadingAppIcon(app.bundleName) as Promise<ArrayBuffer>);
      if (buf && buf.byteLength > 0) {
        const src: image.ImageSource = image.createImageSource(buf);
        app.icon = await src.createPixelMap();
        await src.release();
      }
    } catch (e) {
      hilog.warn(DOMAIN, TAG, 'icon %{public}s: %{public}s', app.bundleName, JSON.stringify(e));
    }
  }
}

export async function launchWant(bundleName: string): Promise<Want> {
  const f: ESObject = fusion() as ESObject;
  const want: Want = await (f.getLauncherAbility(bundleName) as Promise<Want>);
  hilog.info(DOMAIN, TAG, 'launch %{public}s -> %{public}s/%{public}s', bundleName,
    want.bundleName ?? '', want.abilityName ?? '');
  return want;
}

export function logError(what: string, e: Object): void {
  hilog.error(DOMAIN, TAG, '%{public}s: %{public}s', what, JSON.stringify(e));
}

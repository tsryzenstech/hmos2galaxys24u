import { AbilityConstant, UIAbility, Want } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
import { hilog } from '@kit.PerformanceAnalysisKit';

// Started by DroiTong as its "market" once the Android side reports ready. The
// Want's parameters (DroiTong version, transfer-file flags, ...) are meant for the
// real market APK and are ignored here.
export default class MarketAbility extends UIAbility {
  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(0xF0AC, 'anbridge-launcher', 'started by %{public}s', want.parameters?.['ohos.aafwk.param.callerBundleName'] as string ?? '?');
  }

  // A second tap on DroiTong's icon lands here (singleton): reload the list, so an
  // app installed meanwhile on One UI shows up.
  onNewWant(_want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    AppStorage.setOrCreate<number>('anbridge.launcher.refresh', Date.now());
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/LauncherPage', (err) => {
      if (err.code) {
        hilog.error(0xF0AC, 'anbridge-launcher', 'loadContent failed: %{public}s', JSON.stringify(err));
      }
    });
  }
}

import { UIAbility, Want, AbilityConstant } from '@kit.AbilityKit';
import { window } from '@kit.ArkUI';
// AppStorage is a built-in global in ArkUI; no import needed.

// Carries the target Android package (and the virtual-display geometry the
// producer will use) from the Want into the page via AppStorage.
export default class WindowHostAbility extends UIAbility {
  private pkg: string = 'unknown';

  private readWant(want: Want): void {
    this.pkg = (want.parameters?.['anbridge.pkg'] as string) ?? 'unknown';
    AppStorage.setOrCreate<string>('anbridge.pkg', this.pkg);
    // Optional geometry overrides from the napi backend; the page falls back to
    // the window size when these are absent.
    AppStorage.setOrCreate<number>('anbridge.w', (want.parameters?.['anbridge.w'] as number) ?? 0);
    AppStorage.setOrCreate<number>('anbridge.h', (want.parameters?.['anbridge.h'] as number) ?? 0);
  }

  onCreate(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    this.readWant(want);
  }

  // "specified" instances get subsequent launches here when already running.
  onNewWant(want: Want, _launchParam: AbilityConstant.LaunchParam): void {
    this.readWant(want);
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/HostPage', (err) => {
      if (err.code) {
        console.error(`anbridge-host: loadContent failed: ${JSON.stringify(err)}`);
      }
    });
  }
}

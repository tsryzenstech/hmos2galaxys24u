import { AbilityStage, Want } from '@kit.AbilityKit';

// With launchType "specified", onAcceptWant returns an instance key. We key by
// the Android package name, so each app has exactly one window instance and a
// re-launch (tapping the icon again) brings the existing window to front
// instead of creating a duplicate.
export default class MyAbilityStage extends AbilityStage {
  onAcceptWant(want: Want): string {
    const pkg = (want.parameters?.['anbridge.pkg'] as string) ?? 'unknown';
    return `anbridge:${pkg}`;
  }
}

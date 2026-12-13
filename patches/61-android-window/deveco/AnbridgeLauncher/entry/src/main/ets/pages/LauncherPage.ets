import { common, Want } from '@kit.AbilityKit';
import { AndroidApp, launchWant, listApps, loadIcons, logError } from '../model/Fusion';

const STATE_LOADING: number = 0;
const STATE_READY: number = 1;
const STATE_ERROR: number = 2;

@Entry
@Component
struct LauncherPage {
  @State apps: AndroidApp[] = [];
  @State state: number = STATE_LOADING;
  @State detail: string = '';
  @State opening: string = '';
  @StorageProp('anbridge.launcher.refresh') @Watch('onRefresh') refresh: number = 0;
  private loading: boolean = false;

  onPageShow(): void {
    this.load();
  }

  onRefresh(): void {
    this.load();
  }

  private async load(): Promise<void> {
    if (this.loading) {
      return;
    }
    this.loading = true;
    if (this.apps.length === 0) {
      this.state = STATE_LOADING;
    }
    try {
      const apps: AndroidApp[] = await listApps();
      this.apps = apps;
      this.state = STATE_READY;
      await loadIcons(apps);
      // New array, and the tile key includes "has icon": the tiles redraw with icons.
      this.apps = apps.slice();
    } catch (e) {
      logError('app list', e as Object);
      this.detail = JSON.stringify(e);
      this.state = STATE_ERROR;
    } finally {
      this.loading = false;
    }
  }

  private async open(app: AndroidApp): Promise<void> {
    if (this.opening !== '') {
      return;
    }
    this.opening = app.label;
    try {
      const want: Want = await launchWant(app.bundleName);
      const ctx = this.getUIContext().getHostContext() as common.UIAbilityContext;
      await ctx.startAbility(want);
    } catch (e) {
      logError('open ' + app.bundleName, e as Object);
      try {
        this.getUIContext().getPromptAction().showToast({ message: $r('app.string.open_failed', app.label) });
      } catch (toastErr) {
        logError('toast', toastErr as Object);
      }
    } finally {
      this.opening = '';
    }
  }

  @Builder
  tile(app: AndroidApp) {
    Column({ space: 6 }) {
      if (app.icon !== undefined) {
        Image(app.icon)
          .width(56)
          .height(56)
          .borderRadius(14)
          .objectFit(ImageFit.Contain)
      } else {
        Image($r('app.media.app_icon'))
          .width(56)
          .height(56)
          .borderRadius(14)
          .opacity(0.5)
      }
      Text(app.label)
        .fontSize(12)
        .fontColor($r('app.color.text_primary'))
        .maxLines(2)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
        .textAlign(TextAlign.Center)
    }
    .width('100%')
    .padding({ top: 10, bottom: 10, left: 4, right: 4 })
    .opacity(this.opening === '' || this.opening === app.label ? 1 : 0.4)
    .onClick(() => {
      this.open(app);
    })
  }

  build() {
    Column() {
      Text($r('app.string.title'))
        .fontSize(26)
        .fontWeight(FontWeight.Bold)
        .fontColor($r('app.color.text_primary'))
        .width('100%')
        .padding({ left: 24, right: 24, top: 24, bottom: 12 })

      if (this.state === STATE_LOADING) {
        Column({ space: 12 }) {
          LoadingProgress().width(40).height(40)
          Text($r('app.string.loading')).fontSize(14).fontColor($r('app.color.text_secondary'))
        }
        .layoutWeight(1)
        .justifyContent(FlexAlign.Center)
      } else if (this.state === STATE_ERROR) {
        Column({ space: 12 }) {
          Text($r('app.string.unavailable')).fontSize(16).fontColor($r('app.color.text_primary'))
          Text(this.detail).fontSize(12).fontColor($r('app.color.text_secondary')).maxLines(3)
          Button($r('app.string.retry')).onClick(() => {
            this.load();
          })
        }
        .layoutWeight(1)
        .padding(24)
        .justifyContent(FlexAlign.Center)
      } else if (this.apps.length === 0) {
        Column() {
          Text($r('app.string.empty'))
            .fontSize(14)
            .fontColor($r('app.color.text_secondary'))
            .textAlign(TextAlign.Center)
        }
        .layoutWeight(1)
        .padding(32)
        .justifyContent(FlexAlign.Center)
      } else {
        Grid() {
          ForEach(this.apps, (app: AndroidApp) => {
            GridItem() {
              this.tile(app)
            }
          }, (app: AndroidApp) => app.bundleName + (app.icon !== undefined ? ':i' : ':-'))
        }
        .columnsTemplate('1fr 1fr 1fr 1fr')
        .padding({ left: 12, right: 12 })
        .layoutWeight(1)
      }

      if (this.opening !== '') {
        Row({ space: 10 }) {
          LoadingProgress().width(22).height(22)
          Text($r('app.string.opening', this.opening)).fontSize(14).fontColor($r('app.color.text_primary'))
        }
        .padding({ top: 12, bottom: 24 })
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor($r('app.color.page_bg'))
  }
}

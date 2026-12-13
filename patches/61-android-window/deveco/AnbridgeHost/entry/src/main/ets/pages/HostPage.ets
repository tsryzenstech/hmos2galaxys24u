import anbridge from 'libanbridge.so';
import type common from '@ohos.app.ability.common';
import { HostBridge } from './HostBridge';

// Full-screen XComponent. Its surface is handed to the native renderer, which
// connects to @anbridge.<pkg>, imports the Android app's dma-buf frames and
// draws them here. Touch/key events are forwarded to the producer, which
// injects them into the app on the One UI VirtualDisplay.
@Entry
@Component
struct HostPage {
  @StorageLink('anbridge.pkg') pkg: string = 'unknown';
  @StorageLink('anbridge.w') wantW: number = 0;
  @StorageLink('anbridge.h') wantH: number = 0;
  private started: boolean = false;
  private bridge: HostBridge | null = null;

  aboutToDisappear(): void {
    if (this.bridge) {
      this.bridge.stop();
      this.bridge = null;
    }
  }

  // Map an ArkUI touch to the renderer's input kind (see anbridge_proto.h).
  private kindOf(type: TouchType): number {
    switch (type) {
      case TouchType.Down: return 1; // ANBRIDGE_IN_DOWN
      case TouchType.Move: return 2; // ANBRIDGE_IN_MOVE
      case TouchType.Up:   return 3; // ANBRIDGE_IN_UP
      case TouchType.Cancel: return 3; // end the gesture, or Android keeps a pointer down
      default:             return 2;
    }
  }

  build() {
    Column() {
      XComponent({ id: 'anbridge_xc', type: XComponentType.SURFACE, libraryname: 'anbridge' })
        .onLoad((ctx) => {
          // The native .so reads the surface id from the XComponent context it
          // is registered with (OH_NativeXComponent). We just tell it which
          // package/socket and geometry to use, then start.
          if (!this.started) {
            anbridge.start(this.pkg, this.wantW, this.wantH);
            this.started = true;
            // Capability bridges: mirror notifications + media now-playing for this app.
            if (!this.bridge) {
              this.bridge = new HostBridge(getContext(this) as common.UIAbilityContext);
              this.bridge.start(this.pkg);
            }
          }
        })
        .onDestroy(() => {
          anbridge.stop();
          this.started = false;
        })
        .width('100%')
        .height('100%')
    }
    .width('100%')
    .height('100%')
    .backgroundColor(Color.Black)
    // Forward raw touches to the Android side. ArkUI gives them in vp; the
    // renderer wants px of this component (the XComponent surface size) and
    // scales those to the virtual-display resolution.
    .onTouch((e: TouchEvent) => {
      const ui = this.getUIContext();
      for (const t of e.touches) {
        anbridge.postInput(this.kindOf(e.type), Math.round(ui.vp2px(t.x)), Math.round(ui.vp2px(t.y)), t.id);
      }
    })
  }
}

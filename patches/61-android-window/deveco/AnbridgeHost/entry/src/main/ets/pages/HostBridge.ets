import anbridge from 'libanbridge.so';
import notificationManager from '@ohos.notificationManager';
import avSession from '@ohos.multimedia.avsession';
import image from '@ohos.multimedia.image';
import type common from '@ohos.app.ability.common';

// Shapes of the JSON the agent returns over @anbridge.ctl (see Bridges.java).
interface NotifItem { title?: string; text?: string; }
interface MediaState { pkg?: string; title?: string; artist?: string; playing?: boolean; }

function hashId(s: string): number {
  let h = 5381;
  for (let i = 0; i < s.length; i++) {
    h = ((h << 5) + h + s.charCodeAt(i)) & 0x7fffffff;
  }
  return h;
}

/**
 * Mirrors the hosted Android app's notifications into HarmonyOS and exposes its
 * media session as a HarmonyOS AVSession (now-playing + transport), polling the
 * One UI agent through libanbridge. One instance per hosted window.
 */
export class HostBridge {
  private pkg: string = '';
  private ctx: common.UIAbilityContext;
  private timer: number = -1;
  private session: avSession.AVSession | null = null;
  private largeIcon: image.PixelMap | null = null;
  private liveIds: Set<number> = new Set();
  private lastMediaKey: string = '';

  constructor(ctx: common.UIAbilityContext) {
    this.ctx = ctx;
  }

  async start(pkg: string): Promise<void> {
    if (this.pkg.length > 0) {
      return;
    }
    this.pkg = pkg;
    await this.loadIcon();
    await this.ensureSession();
    this.timer = setInterval((): void => { this.poll(); }, 2000);
    this.poll();
  }

  private async loadIcon(): Promise<void> {
    try {
      const buf: ArrayBuffer = anbridge.getIconPng(this.pkg);
      if (buf && buf.byteLength > 0) {
        const src = image.createImageSource(buf);
        this.largeIcon = await src.createPixelMap();
      }
    } catch (e) {
      // icon is optional
    }
  }

  private async ensureSession(): Promise<void> {
    if (this.session) {
      return;
    }
    try {
      const s = await avSession.createAVSession(this.ctx, 'anbridge_' + this.pkg, 'audio');
      this.session = s;
      s.on('play', (): void => { anbridge.sendMediaCommand('play'); });
      s.on('pause', (): void => { anbridge.sendMediaCommand('pause'); });
      s.on('stop', (): void => { anbridge.sendMediaCommand('stop'); });
      s.on('playNext', (): void => { anbridge.sendMediaCommand('next'); });
      s.on('playPrevious', (): void => { anbridge.sendMediaCommand('prev'); });
      await s.activate();
    } catch (e) {
      this.session = null;
    }
  }

  private poll(): void {
    this.pollNotifications();
    this.pollMedia();
  }

  private pollNotifications(): void {
    let items: NotifItem[] = [];
    try {
      items = JSON.parse(anbridge.getNotifications(this.pkg)) as NotifItem[];
    } catch (e) {
      return;
    }
    const seen: Set<number> = new Set();
    for (const it of items) {
      const title = it.title ? it.title : '';
      const text = it.text ? it.text : '';
      if (title.length === 0 && text.length === 0) {
        continue;
      }
      const id = hashId(title + '\u0001' + text);
      seen.add(id);
      const req: notificationManager.NotificationRequest = {
        id: id,
        content: {
          notificationContentType: notificationManager.ContentType.NOTIFICATION_CONTENT_BASIC_TEXT,
          normal: { title: title, text: text }
        }
      };
      if (this.largeIcon) {
        req.largeIcon = this.largeIcon;
      }
      notificationManager.publish(req).catch((): void => {});
    }
    // cancel notifications that the app has dismissed
    for (const old of Array.from(this.liveIds.values())) {
      if (!seen.has(old)) {
        notificationManager.cancel(old).catch((): void => {});
      }
    }
    this.liveIds = seen;
  }

  private pollMedia(): void {
    const s = this.session;
    if (!s) {
      return;
    }
    let m: MediaState;
    try {
      m = JSON.parse(anbridge.getMediaState()) as MediaState;
    } catch (e) {
      return;
    }
    const title = m.title ? m.title : '';
    if (title.length === 0) {
      return;
    }
    const artist = m.artist ? m.artist : '';
    const key = title + '\u0001' + artist + '\u0001' + (m.playing ? '1' : '0');
    if (key === this.lastMediaKey) {
      return;
    }
    this.lastMediaKey = key;
    const meta: avSession.AVMetadata = { assetId: this.pkg, title: title, artist: artist };
    s.setAVMetadata(meta).catch((): void => {});
    const state: avSession.AVPlaybackState = {
      state: m.playing ? avSession.PlaybackState.PLAYBACK_STATE_PLAY : avSession.PlaybackState.PLAYBACK_STATE_PAUSE
    };
    s.setAVPlaybackState(state).catch((): void => {});
  }

  stop(): void {
    if (this.timer >= 0) {
      clearInterval(this.timer);
      this.timer = -1;
    }
    for (const id of Array.from(this.liveIds.values())) {
      notificationManager.cancel(id).catch((): void => {});
    }
    this.liveIds = new Set();
    const s = this.session;
    this.session = null;
    if (s) {
      s.destroy().catch((): void => {});
    }
  }
}

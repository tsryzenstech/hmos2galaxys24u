// Native module exposed by libanbridge.so (see napi_init.cpp).
export const start: (pkg: string, w: number, h: number) => boolean;
export const stop: () => void;
export const postInput: (kind: number, x: number, y: number, pointerId: number) => void;

// Capability bridges (control-RPC to the One UI agent over @anbridge.ctl).
// getNotifications returns a JSON array string: [{"title","text"}].
// getMediaState returns a JSON object string: {"pkg","title","artist","playing"} or {}.
// sendMediaCommand sends a transport command: play|pause|toggle|next|prev|stop.
export const getNotifications: (pkg: string) => string;
export const getMediaState: () => string;
export const sendMediaCommand: (cmd: string) => void;
// Android app launcher icon as PNG bytes (for notification large icon).
export const getIconPng: (pkg: string) => ArrayBuffer;

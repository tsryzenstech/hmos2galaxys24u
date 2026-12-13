package com.anbridge.producer;

import android.hardware.HardwareBuffer;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;
import java.util.concurrent.atomic.AtomicInteger;

/** VirtualDisplay backed by LINEAR RGBA HardwareBuffers + native frame/input bridge. */
public final class Display {
    static final int FLAG_PUBLIC = 1, FLAG_OWN_CONTENT_ONLY = 8,
            FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS = 512, FLAG_TRUSTED = 1024;
    static final int PIXEL_FORMAT_RGBA_8888 = 1;

    static final int IN_DOWN = 1, IN_MOVE = 2, IN_UP = 3, IN_KEY = 4;

    public ImageReader reader;
    public Object virtualDisplay;
    public int displayId = -1;
    public int width, height, dpi;
    public long nativeHandle = 0;
    public final AtomicInteger frames = new AtomicInteger();

    private HandlerThread ht;
    private long downTimeMs = 0;
    private Object inputMgrGlobal;
    private Method injectMethod;
    private Method motionSetDisplayId;
    private Method keySetDisplayId;

    public void create(int w, int h, int dpi, String sockName) throws Exception {
        this.width = w;
        this.height = h;
        this.dpi = dpi;
        initInputReflection();

        if (sockName != null && !sockName.isEmpty()) {
            nativeHandle = Native.start(sockName, this);
            if (nativeHandle == 0) {
                throw new IllegalStateException("Native.start failed for " + sockName);
            }
        }

        // Include USAGE_CPU_READ_OFTEN so Adreno allocates linear RGBA8888 instead of UBWC.
        long usage = HardwareBuffer.USAGE_CPU_READ_OFTEN
                | HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE
                | HardwareBuffer.USAGE_GPU_COLOR_OUTPUT;
        reader = ImageReader.newInstance(w, h, PIXEL_FORMAT_RGBA_8888, 4, usage);
        ht = new HandlerThread("anbridge-cap");
        ht.start();
        Handler handler = new Handler(ht.getLooper());
        reader.setOnImageAvailableListener(this::onFrame, handler);
        Surface surface = reader.getSurface();

        int flags = FLAG_PUBLIC | FLAG_OWN_CONTENT_ONLY | FLAG_TRUSTED | FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS;
        Class<?> builderCls = Class.forName("android.hardware.display.VirtualDisplayConfig$Builder");
        Constructor<?> bctor = builderCls.getConstructor(String.class, int.class, int.class, int.class);
        Object builder = bctor.newInstance("anbridge", w, h, dpi);
        builderCls.getMethod("setSurface", Surface.class).invoke(builder, surface);
        builderCls.getMethod("setFlags", int.class).invoke(builder, flags);
        Object config = builderCls.getMethod("build").invoke(builder);

        Class<?> dmgCls = Class.forName("android.hardware.display.DisplayManagerGlobal");
        Object dmg = dmgCls.getMethod("getInstance").invoke(null);
        Class<?> ctxCls = Class.forName("android.content.Context");
        Class<?> mpCls = Class.forName("android.media.projection.MediaProjection");
        Class<?> cbCls = Class.forName("android.hardware.display.VirtualDisplay$Callback");
        Class<?> execCls = Class.forName("java.util.concurrent.Executor");
        Class<?> cfgCls = Class.forName("android.hardware.display.VirtualDisplayConfig");
        Method create = dmgCls.getMethod("createVirtualDisplay", ctxCls, mpCls, cfgCls, cbCls, execCls);
        virtualDisplay = create.invoke(dmg, FakeContext.get(), null, config, null, null);

        Object disp = virtualDisplay.getClass().getMethod("getDisplay").invoke(virtualDisplay);
        displayId = (int) disp.getClass().getMethod("getDisplayId").invoke(disp);
        System.err.println("anbridge: virtual display id=" + displayId + " " + w + "x" + h + "@" + dpi);
    }

    public void close() {
        if (nativeHandle != 0) {
            Native.stop(nativeHandle);
            nativeHandle = 0;
        }
        try {
            if (virtualDisplay != null) {
                virtualDisplay.getClass().getMethod("release").invoke(virtualDisplay);
                virtualDisplay = null;
            }
        } catch (Throwable ignore) {}
        if (reader != null) {
            try { reader.close(); } catch (Throwable ignore) {}
            reader = null;
        }
        if (ht != null) {
            ht.quitSafely();
            ht = null;
        }
    }

    private void onFrame(ImageReader r) {
        Image img = null;
        try {
            img = r.acquireLatestImage();
            if (img == null) return;
            int n = frames.incrementAndGet();
            HardwareBuffer hb = img.getHardwareBuffer();
            if (hb != null) {
                try {
                    if (n == 1 || n % 60 == 0) {
                        System.err.println("anbridge: frame #" + n + " hb="
                                + hb.getWidth() + "x" + hb.getHeight()
                                + " fmt=" + hb.getFormat()
                                + " usage=0x" + Long.toHexString(hb.getUsage()));
                    }
                    if (nativeHandle != 0) {
                        Native.sendFrame(nativeHandle, hb, n, img.getTimestamp());
                    }
                } finally {
                    hb.close();
                }
            }
        } catch (Throwable t) {
            System.err.println("anbridge: onFrame err " + t);
        } finally {
            if (img != null) img.close();
        }
    }

    private void initInputReflection() {
        try {
            Class<?> imgCls = Class.forName("android.hardware.input.InputManagerGlobal");
            inputMgrGlobal = imgCls.getMethod("getInstance").invoke(null);
            injectMethod = imgCls.getMethod("injectInputEvent", InputEvent.class, int.class);
        } catch (Throwable t) {
            try {
                Class<?> imCls = Class.forName("android.hardware.input.InputManager");
                inputMgrGlobal = imCls.getMethod("getInstance").invoke(null);
                injectMethod = imCls.getMethod("injectInputEvent", InputEvent.class, int.class);
            } catch (Throwable t2) {
                System.err.println("anbridge: InputManager reflection failed: " + t2);
            }
        }
        try { motionSetDisplayId = MotionEvent.class.getMethod("setDisplayId", int.class); }
        catch (Throwable ignore) {}
        try { keySetDisplayId = KeyEvent.class.getMethod("setDisplayId", int.class); }
        catch (Throwable ignore) {}
    }

    /** Called by JNI thread upon ANBRIDGE_INPUT receipt. */
    public void inject(int kind, int x, int y, int pointerId, int keyCode, int value) {
        if (inputMgrGlobal == null || injectMethod == null || displayId < 0) return;
        try {
            long now = SystemClock.uptimeMillis();
            if (kind == IN_KEY) {
                int act = (value != 0) ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP;
                KeyEvent kev = new KeyEvent(now, now, act, keyCode, 0, 0, -1, 0,
                        KeyEvent.FLAG_FROM_SYSTEM, InputDevice.SOURCE_KEYBOARD);
                if (keySetDisplayId != null) keySetDisplayId.invoke(kev, displayId);
                injectMethod.invoke(inputMgrGlobal, kev, 0);
                return;
            }
            int action;
            if (kind == IN_DOWN) {
                downTimeMs = now;
                action = MotionEvent.ACTION_DOWN;
            } else if (kind == IN_UP) {
                action = MotionEvent.ACTION_UP;
            } else {
                action = MotionEvent.ACTION_MOVE;
            }
            MotionEvent ev = MotionEvent.obtain(downTimeMs == 0 ? now : downTimeMs, now, action,
                    (float) x, (float) y, 0);
            ev.setSource(InputDevice.SOURCE_TOUCHSCREEN);
            if (motionSetDisplayId != null) motionSetDisplayId.invoke(ev, displayId);
            injectMethod.invoke(inputMgrGlobal, ev, 0);
            ev.recycle();
        } catch (Throwable t) {
            System.err.println("anbridge: inject err " + t);
        }
    }
}

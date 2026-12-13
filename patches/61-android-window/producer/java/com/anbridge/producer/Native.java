package com.anbridge.producer;

import android.hardware.HardwareBuffer;

import java.io.File;

public final class Native {
    static {
        String[] candidates = new String[] {
            System.getProperty("anbridge.jni.lib"),
            "/data/local/tmp/oneios/anbridge/libanbridge_producer.so",
            "/data/local/tmp/anbridge-test/libanbridge_producer.so",
            "/data/local/tmp/libanbridge_producer.so"
        };
        boolean loaded = false;
        for (String p : candidates) {
            if (p != null && !p.isEmpty() && new File(p).exists()) {
                System.load(p);
                loaded = true;
                break;
            }
        }
        if (!loaded) {
            System.loadLibrary("anbridge_producer");
        }
    }

    public static native long start(String sockName, Object cb);
    public static native int sendFrame(long handle, HardwareBuffer hwbuffer, long bufferId, long presentNs);
    public static native void stop(long handle);
    public static native int bindUnixPath(String path);
}

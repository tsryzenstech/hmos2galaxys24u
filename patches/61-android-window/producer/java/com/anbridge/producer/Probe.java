package com.anbridge.producer;

import java.lang.reflect.Constructor;
import java.lang.reflect.Method;

/** Dumps the real method/ctor signatures of the hidden APIs we need, so the
 *  VirtualDisplay/launch code targets this exact device build (API 37). */
public final class Probe {
    public static void run() {
        dumpMethods("android.hardware.display.DisplayManagerGlobal",
                new String[]{"createVirtualDisplay", "getInstance"});
        dumpCtors("android.hardware.display.VirtualDisplayConfig$Builder");
        dumpMethods("android.hardware.display.VirtualDisplayConfig$Builder",
                new String[]{"setSurface", "setFlags", "setDisplayIdToMirror", "build"});
        dumpMethods("android.media.ImageReader", new String[]{"newInstance"});
        dumpMethods("android.app.ActivityOptions",
                new String[]{"setLaunchDisplayId", "makeBasic"});
        dumpMethods("android.app.IActivityManager", new String[]{"startActivity"});
        dumpMethods("android.view.SurfaceControl", new String[]{"createDisplay"});
        dumpFields("android.hardware.display.DisplayManager",
                new String[]{"VIRTUAL_DISPLAY_FLAG_PUBLIC", "VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY",
                        "VIRTUAL_DISPLAY_FLAG_PRESENTATION", "VIRTUAL_DISPLAY_FLAG_TRUSTED",
                        "VIRTUAL_DISPLAY_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS"});
    }

    static void dumpMethods(String cls, String[] names) {
        System.out.println("=== " + cls + " ===");
        try {
            Class<?> c = Class.forName(cls);
            for (Method m : c.getDeclaredMethods()) {
                for (String n : names) if (m.getName().equals(n)) { System.out.println("  " + sig(m)); break; }
            }
        } catch (Throwable t) { System.out.println("  !! " + t); }
    }
    static void dumpCtors(String cls) {
        System.out.println("=== ctor " + cls + " ===");
        try {
            Class<?> c = Class.forName(cls);
            for (Constructor<?> k : c.getDeclaredConstructors()) System.out.println("  " + k);
        } catch (Throwable t) { System.out.println("  !! " + t); }
    }
    static void dumpFields(String cls, String[] names) {
        System.out.println("=== fields " + cls + " ===");
        try {
            Class<?> c = Class.forName(cls);
            for (String n : names) {
                try { System.out.println("  " + n + " = " + c.getField(n).get(null)); }
                catch (Throwable e) { System.out.println("  " + n + " : " + e); }
            }
        } catch (Throwable t) { System.out.println("  !! " + t); }
    }
    static String sig(Method m) {
        StringBuilder b = new StringBuilder(m.getReturnType().getSimpleName()).append(' ').append(m.getName()).append('(');
        Class<?>[] p = m.getParameterTypes();
        for (int i = 0; i < p.length; i++) { if (i>0) b.append(", "); b.append(p[i].getName()); }
        return b.append(')').toString();
    }
}

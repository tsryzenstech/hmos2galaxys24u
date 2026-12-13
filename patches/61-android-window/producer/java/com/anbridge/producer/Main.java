package com.anbridge.producer;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.drawable.Drawable;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.ParcelFileDescriptor;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStreamReader;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * One UI side of anbridge. Runs via app_process:
 *   apps                       print filtered user-installed packages
 *   probe                      dump DisplayManager/ImageReader signatures
 *   capture <pkg> [w h dpi s]  capture-only test (no socket)
 *   serve <pkg> [sock w h dpi] create VirtualDisplay + frame/input socket & stream
 *   agent <sockDir>            control socket server for HarmonyOS fusion-napi
 */
public final class Main {
    static final int FLAG_SYSTEM = 1;
    static final int FLAG_UPDATED_SYSTEM_APP = 128;

    static final class AppDesc {
        String pkg;
        String label;
        String installer;
    }

    public static void main(String[] args) {
        try {
            String cmd = args.length > 0 ? args[0] : "apps";
            switch (cmd) {
                case "apps": cmdApps(); break;
                case "probe": Probe.run(); break;
                case "capture": cmdCapture(args); break;
                case "serve": cmdServe(args); break;
                case "agent": cmdAgent(args); break;
                default: System.err.println("anbridge: unknown command " + cmd); System.exit(2);
            }
        } catch (Throwable t) {
            System.err.println("anbridge: FATAL " + t);
            t.printStackTrace();
            System.exit(1);
        }
        System.exit(0);
    }

    static Object packageManager() throws Exception {
        Class<?> sm = Class.forName("android.os.ServiceManager");
        Method getService = sm.getMethod("getService", String.class);
        Object binder = getService.invoke(null, "package");
        if (binder == null) throw new IllegalStateException("no 'package' service");
        Class<?> stub = Class.forName("android.content.pm.IPackageManager$Stub");
        Method asInterface = stub.getMethod("asInterface", Class.forName("android.os.IBinder"));
        return asInterface.invoke(null, binder);
    }

    @SuppressWarnings("unchecked")
    static List<Object> installedApplications(Object ipm) throws Exception {
        Class<?> ipmCls = ipm.getClass();
        int userId = 0;
        Object sliced = null;
        try {
            Method m = findMethod(ipmCls, "getInstalledApplications", new Class<?>[]{long.class, int.class});
            if (m != null) sliced = m.invoke(ipm, 0L, userId);
        } catch (Throwable ignore) {}
        if (sliced == null) {
            Method m = findMethod(ipmCls, "getInstalledApplications", new Class<?>[]{int.class, int.class});
            if (m != null) sliced = m.invoke(ipm, 0, userId);
        }
        if (sliced == null) throw new IllegalStateException("getInstalledApplications not found");
        return (List<Object>) sliced.getClass().getMethod("getList").invoke(sliced);
    }

    static Method findMethod(Class<?> c, String name, Class<?>[] params) {
        try { return c.getMethod(name, params); } catch (Throwable e) { return null; }
    }

    static String runShell(String cmd) throws Exception {
        Process p = new ProcessBuilder("sh", "-c", cmd).redirectErrorStream(true).start();
        java.io.BufferedReader r = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream()));
        StringBuilder sb = new StringBuilder();
        String line;
        while ((line = r.readLine()) != null) sb.append(line).append('\n');
        p.waitFor();
        return sb.toString().trim();
    }

    static void launchOnDisplay(String pkg, int displayId) throws Exception {
        String comp = runShell("cmd package resolve-activity --brief " + pkg + " | tail -n 1");
        if (comp.isEmpty() || !comp.contains("/")) {
            throw new IllegalStateException("no launcher activity for " + pkg + ": " + comp);
        }
        String out = runShell("am start --display " + displayId + " -n " + comp
                + " -a android.intent.action.MAIN -c android.intent.category.LAUNCHER");
        System.err.println("anbridge: launch " + pkg + " (" + comp + ") on disp "
                + displayId + " -> " + out.replace('\n', ' '));
    }

    static void cmdCapture(String[] args) throws Exception {
        if (args.length < 2) { System.err.println("usage: capture <pkg> [w h dpi secs]"); System.exit(2); }
        String pkg = args[1];
        int w = args.length > 2 ? Integer.parseInt(args[2]) : 1080;
        int h = args.length > 3 ? Integer.parseInt(args[3]) : 2340;
        int dpi = args.length > 4 ? Integer.parseInt(args[4]) : 420;
        int secs = args.length > 5 ? Integer.parseInt(args[5]) : 6;

        Display d = new Display();
        d.create(w, h, dpi, null);
        launchOnDisplay(pkg, d.displayId);
        Thread.sleep(secs * 1000L);
        System.err.println("anbridge: captured " + d.frames.get() + " frames in " + secs + "s");
        d.close();
    }

    static void cmdServe(String[] args) throws Exception {
        if (args.length < 2) { System.err.println("usage: serve <pkg> [sock w h dpi secs]"); System.exit(2); }
        String pkg = args[1];
        String sock = (args.length > 2 && !args[2].isEmpty()) ? args[2] : ("anbridge." + pkg);
        int w = args.length > 3 ? Integer.parseInt(args[3]) : 1080;
        int h = args.length > 4 ? Integer.parseInt(args[4]) : 2340;
        int dpi = args.length > 5 ? Integer.parseInt(args[5]) : 420;
        int secs = args.length > 6 ? Integer.parseInt(args[6]) : 0;

        Display d = new Display();
        d.create(w, h, dpi, sock);
        launchOnDisplay(pkg, d.displayId);
        if (secs > 0) {
            Thread.sleep(secs * 1000L);
            d.close();
        } else {
            Thread.sleep(Long.MAX_VALUE);
        }
    }

    private static android.content.pm.PackageManager cachedPm;
    private static boolean pmTried;

    static synchronized android.content.pm.PackageManager realPackageManager() {
        if (pmTried) return cachedPm;
        pmTried = true;
        try {
            if (android.os.Looper.getMainLooper() == null) {
                android.os.Looper.prepareMainLooper();
            }
        } catch (Throwable ignore) {}
        Class<?> at;
        try {
            at = Class.forName("android.app.ActivityThread");
        } catch (Throwable t) {
            System.err.println("anbridge: no ActivityThread: " + t);
            return null;
        }
        // As scrcpy does: a bare ActivityThread made current, then its system context.
        // systemMain() would attach this process as if it were system_server.
        try {
            java.lang.reflect.Constructor<?> ctor = at.getDeclaredConstructor();
            ctor.setAccessible(true);
            Object thread = ctor.newInstance();
            Field cur = at.getDeclaredField("sCurrentActivityThread");
            cur.setAccessible(true);
            cur.set(null, thread);
            android.content.Context ctx = (android.content.Context) at.getMethod("getSystemContext").invoke(thread);
            if (ctx != null) cachedPm = ctx.getPackageManager();
        } catch (Throwable t) {
            System.err.println("anbridge: system context pm failed: " + t);
        }
        if (cachedPm == null) {
            try {
                Object sysAt = at.getMethod("systemMain").invoke(null);
                android.content.Context ctx = (android.content.Context) at.getMethod("getSystemContext").invoke(sysAt);
                if (ctx != null) cachedPm = ctx.getPackageManager();
            } catch (Throwable t) {
                System.err.println("anbridge: systemMain pm failed: " + t);
            }
        }
        return cachedPm;
    }

    // Launchable check without a PackageManager/Context (systemMain aborts here):
    // ask the package service via the shell for the pkg's launcher activity.
    static boolean isLaunchable(String pkg) {
        try {
            String out = runShell("cmd package resolve-activity --brief " + pkg + " 2>/dev/null | tail -n 1");
            return out != null && out.contains("/");
        } catch (Throwable t) {
            return true; // on error, don't over-filter the list
        }
    }

    private static void addApp(List<AppDesc> list, String pkg, String installer) {
        if (pkg == null || pkg.isEmpty()) return;
        if (pkg.startsWith("com.samsung.") || pkg.startsWith("com.sec.")) return;
        if (!"com.android.vending".equals(pkg) && !isLaunchable(pkg)) return;
        for (AppDesc d : list) if (d.pkg.equals(pkg)) return; // dedup
        AppDesc d = new AppDesc();
        d.pkg = pkg;
        d.label = pkg; // display label needs a Context (unavailable headless); pkg for now
        d.installer = installer;
        list.add(d);
    }

    // Enumerate apps by READING a file (<sockDir>/apps.tsv) that anbridge_supervisor.sh
    // keeps refreshed, NOT by running pm/binder here. Once this agent has a long-running
    // ART (control socket + JNI display lib loaded), ANY framework call it makes — the
    // IPackageManager binder AND a ProcessBuilder fork (runShell) — natively ABORTS the
    // whole process (PING works; APPS killed it; `Main apps` one-shot foreground works
    // because its ART is quiescent — root-caused live 2026-12-12). The supervisor runs pm
    // in fresh/quiescent app_process children where it works, so all pm/cmd stays there.
    // apps.tsv lines are "pkg\tinstaller" (already filtered to launchable, non-Samsung,
    // plus the Play Store). Labels/icons are a follow-up (extract from the APK).
    static List<AppDesc> queryFilteredApps(String sockDir) throws Exception {
        List<AppDesc> list = new ArrayList<>();
        File tsv = (sockDir != null) ? new File(sockDir, "apps.tsv") : null;
        if (tsv != null && tsv.isFile()) {
            try (BufferedReader r = new BufferedReader(new InputStreamReader(new FileInputStream(tsv)))) {
                String line;
                while ((line = r.readLine()) != null) {
                    line = line.trim();
                    if (line.isEmpty()) continue;
                    int t = line.indexOf('\t');
                    String pkg = (t >= 0) ? line.substring(0, t) : line;
                    String installer = (t >= 0) ? line.substring(t + 1).trim() : "";
                    pkg = pkg.trim();
                    if (pkg.isEmpty()) continue;
                    for (AppDesc d : list) if (d.pkg.equals(pkg)) { pkg = null; break; }
                    if (pkg == null) continue;
                    AppDesc d = new AppDesc();
                    d.pkg = pkg; d.label = pkg; d.installer = installer;
                    list.add(d);
                }
            }
            Collections.sort(list, (a, b) -> a.pkg.compareTo(b.pkg));
            System.err.println("anbridge: queryFilteredApps -> " + list.size() + " apps (apps.tsv)");
            return list;
        }
        // Fallback (standalone `Main apps` foreground only; ART still quiescent there).
        String out = runShell("pm list packages -3 -i 2>/dev/null");
        for (String line : out.split("\n")) {
            line = line.trim();
            if (!line.startsWith("package:")) continue;
            String rest = line.substring("package:".length()).trim();
            String pkg = rest, installer = "";
            int eq = rest.indexOf("installer=");
            if (eq >= 0) {
                installer = rest.substring(eq + "installer=".length()).trim();
                pkg = rest.substring(0, eq).trim();
            }
            if ("null".equals(installer)) installer = "";
            addApp(list, pkg, installer);
        }
        if (runShell("pm list packages com.android.vending 2>/dev/null").contains("com.android.vending")) {
            addApp(list, "com.android.vending", "");
        }
        Collections.sort(list, (a, b) -> a.pkg.compareTo(b.pkg));
        System.err.println("anbridge: queryFilteredApps -> " + list.size() + " apps (shell fallback)");
        return list;
    }

    static byte[] loadAppIconPng(String pkg) {
        // getApplicationIcon needs a PackageManager/Context (ActivityThread.systemMain),
        // which natively ABORTS the agent in this headless app_process (root-caused live
        // 2026-12-12). Return empty for now so ICON/getDownloadingAppIcon can't crash the
        // agent; DroiTong falls back to a default icon. TODO: extract the icon without a
        // Context (parse the APK's resources / aapt) so real icons show on the home.
        return new byte[0];
    }

    static String jsonEscape(String s) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            if (c == '\\' || c == '"') sb.append('\\').append(c);
            else if (c < 0x20) sb.append(' ');
            else sb.append(c);
        }
        return sb.toString();
    }

    static void cmdApps() throws Exception {
        List<AppDesc> list = queryFilteredApps(null);
        for (AppDesc d : list) System.out.println(d.pkg + "\t" + d.installer + "\t" + d.label);
        System.err.println("anbridge: " + list.size() + " user apps");
    }

    static void cmdAgent(String[] args) throws Exception {
        String sockDir = (args.length > 1 && !args[1].isEmpty()) ? args[1] : "/data/local/tmp/oneios/session/sock";
        new File(sockDir).mkdirs();
        String ctlPath = sockDir + "/anbridge_ctl.sock";
        int lfd = Native.bindUnixPath(ctlPath);
        if (lfd < 0) throw new IllegalStateException("bindUnixPath failed: " + ctlPath);

        ParcelFileDescriptor pfd = ParcelFileDescriptor.adoptFd(lfd);
        LocalServerSocket srv = new LocalServerSocket(pfd.getFileDescriptor());
        Map<String, Display> active = new HashMap<>();
        System.err.println("anbridge: control agent listening (" + ctlPath + ")");

        while (true) {
            LocalSocket cl = srv.accept();
            // Handle on THIS (main) thread, not a worker: framework calls (pm/binder,
            // ProcessBuilder) work on the agent's main thread but natively ABORT the whole
            // process when made from a spawned worker thread (root-caused live 2026-12-12:
            // `Main apps` foreground returns the app list fine, but the same code in a
            // `new Thread` killed the agent on APPS). Clients are serial (one UI), so
            // synchronous handling is fine.
            handleClient(cl, sockDir, active);
        }
    }

    private static void handleClient(LocalSocket cl, String sockDir, Map<String, Display> active) {
        try (LocalSocket s = cl;
             DataInputStream in = new DataInputStream(s.getInputStream());
             DataOutputStream out = new DataOutputStream(s.getOutputStream())) {
            int reqLen = in.readInt();
            if (reqLen <= 0 || reqLen > 65536) return;
            byte[] reqBytes = new byte[reqLen];
            in.readFully(reqBytes);
            String req = new String(reqBytes, StandardCharsets.UTF_8).trim();
            String[] parts = req.split("\\s+");
            String op = parts.length > 0 ? parts[0] : "";

            if ("PING".equals(op)) {
                writePacket(out, "OK\n".getBytes(StandardCharsets.UTF_8));
            } else if ("APPS".equals(op)) {
                List<AppDesc> list = queryFilteredApps(sockDir);
                StringBuilder js = new StringBuilder("[");
                for (int i = 0; i < list.size(); i++) {
                    AppDesc d = list.get(i);
                    if (i > 0) js.append(',');
                    js.append("{\"bundleName\":\"").append(jsonEscape(d.pkg))
                      .append("\",\"appName\":\"").append(jsonEscape(d.label))
                      .append("\",\"installSource\":\"").append(jsonEscape(d.installer)).append("\"}");
                }
                js.append("]");
                writePacket(out, js.toString().getBytes(StandardCharsets.UTF_8));
            } else if ("ICON".equals(op) && parts.length >= 2) {
                writePacket(out, loadAppIconPng(parts[1]));
            } else if ("LAUNCH".equals(op) && parts.length >= 2) {
                String pkg = parts[1];
                int w = parts.length > 2 ? Integer.parseInt(parts[2]) : 1080;
                int h = parts.length > 3 ? Integer.parseInt(parts[3]) : 2340;
                int dpi = parts.length > 4 ? Integer.parseInt(parts[4]) : 420;
                String sockPath = sockDir + "/anbridge_" + pkg + ".sock";
                synchronized (active) {
                    Display disp = active.get(pkg);
                    if (disp == null) {
                        disp = new Display();
                        disp.create(w, h, dpi, sockPath);
                        active.put(pkg, disp);
                    }
                    Bridges.grantPermissions(pkg); // pre-grant runtime perms so the headless app doesn't block on a prompt
                    launchOnDisplay(pkg, disp.displayId);
                    String resp = "OK " + disp.width + " " + disp.height + " " + sockPath;
                    writePacket(out, resp.getBytes(StandardCharsets.UTF_8));
                }
            } else if ("STOP".equals(op) && parts.length >= 2) {
                String pkg = parts[1];
                synchronized (active) {
                    Display disp = active.remove(pkg);
                    if (disp != null) disp.close();
                }
                runShell("am force-stop " + pkg);
                writePacket(out, "OK".getBytes(StandardCharsets.UTF_8));
            } else if ("NOTIFS".equals(op) && parts.length >= 2) {
                // active notifications of the hosted app, mirrored to HarmonyOS
                writePacket(out, Bridges.activeNotificationsJson(parts[1]).getBytes(StandardCharsets.UTF_8));
            } else if ("MEDIA".equals(op)) {
                // current media-session now-playing state (for HarmonyOS AVSession)
                writePacket(out, Bridges.mediaStateJson().getBytes(StandardCharsets.UTF_8));
            } else if ("MEDIACMD".equals(op) && parts.length >= 2) {
                // transport control from the HarmonyOS AVSession: play/pause/toggle/next/prev/stop
                Bridges.mediaDispatch(parts[1]);
                writePacket(out, "OK".getBytes(StandardCharsets.UTF_8));
            } else {
                writePacket(out, "ERR bad_cmd".getBytes(StandardCharsets.UTF_8));
            }
        } catch (Throwable t) {
            System.err.println("anbridge: client err " + t);
        }
    }

    private static void writePacket(DataOutputStream out, byte[] data) throws Exception {
        out.writeInt(data.length);
        out.write(data);
        out.flush();
    }
}

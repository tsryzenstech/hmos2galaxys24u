package com.anbridge.producer;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;
import java.util.Set;

/**
 * One UI side capability bridges for anbridge, driven over the control socket
 * (see Main.cmdAgent): permission pre-grant, notification mirror, media session.
 *
 * All of this runs in the headless One UI (app_process) as root, so it reads
 * system state with `dumpsys`/`cmd` and grants with `pm grant`. That avoids a
 * separate NotificationListenerService APK; the robust upgrade (a tiny signed
 * listener helper enabled with `cmd notification allow_listener`) is noted in
 * BACKEND.md. Parsing is best-effort against the dumpsys text format and is the
 * part most likely to need tweaks per One UI version.
 */
final class Bridges {

    // Runtime (user-grant) Android permissions worth pre-granting so a headless
    // app does not block on a prompt. Mirrors permission_map.json 'dangerous'.
    static final Set<String> DANGEROUS = new HashSet<>(Arrays.asList(
        "android.permission.CAMERA",
        "android.permission.RECORD_AUDIO",
        "android.permission.ACCESS_FINE_LOCATION",
        "android.permission.ACCESS_COARSE_LOCATION",
        "android.permission.ACCESS_BACKGROUND_LOCATION",
        "android.permission.READ_CONTACTS",
        "android.permission.WRITE_CONTACTS",
        "android.permission.READ_CALENDAR",
        "android.permission.WRITE_CALENDAR",
        "android.permission.READ_EXTERNAL_STORAGE",
        "android.permission.READ_MEDIA_IMAGES",
        "android.permission.READ_MEDIA_VIDEO",
        "android.permission.READ_MEDIA_AUDIO",
        "android.permission.WRITE_EXTERNAL_STORAGE",
        "android.permission.ACTIVITY_RECOGNITION",
        "android.permission.BODY_SENSORS",
        "android.permission.BLUETOOTH_CONNECT",
        "android.permission.BLUETOOTH_SCAN",
        "android.permission.POST_NOTIFICATIONS",
        "android.permission.READ_PHONE_STATE",
        "android.permission.GET_ACCOUNTS"
    ));

    private Bridges() {}

    // ---- 1. permissions: pre-grant the app's requested runtime permissions ----
    static void grantPermissions(String pkg) {
        try {
            String dump = Main.runShell("dumpsys package " + pkg + " | sed -n '/requested permissions:/,/install permissions:/p'");
            List<String> toGrant = new ArrayList<>();
            for (String line : dump.split("\n")) {
                String p = line.trim();
                int sp = p.indexOf(':');
                if (sp > 0) p = p.substring(0, sp).trim(); // strip ": granted=false"
                if (DANGEROUS.contains(p)) toGrant.add(p);
            }
            for (String p : toGrant) {
                // pm grant fails harmlessly if the perm is not grantable; ignore output.
                Main.runShell("pm grant " + pkg + " " + p + " 2>/dev/null");
            }
            System.err.println("anbridge: granted " + toGrant.size() + " perms to " + pkg);
        } catch (Throwable t) {
            System.err.println("anbridge: grantPermissions " + pkg + " failed: " + t);
        }
    }

    // ---- 2. notifications: mirror the hosted app's active notifications ----
    // Returns JSON array [{title,text}] parsed from dumpsys. Icon is supplied
    // HarmonyOS-side from the app icon (per-notification small icons are not
    // reliably extractable without a real listener).
    static String activeNotificationsJson(String pkg) {
        StringBuilder js = new StringBuilder("[");
        try {
            String dump = Main.runShell("dumpsys notification --noredact 2>/dev/null");
            String[] lines = dump.split("\n");
            boolean inPkg = false;
            String title = null, text = null;
            int n = 0;
            for (String raw : lines) {
                String line = raw.trim();
                if (line.startsWith("NotificationRecord(")) {
                    // flush previous record
                    if (inPkg && (title != null || text != null)) {
                        if (n++ > 0) js.append(',');
                        js.append("{\"title\":\"").append(esc(title)).append("\",\"text\":\"").append(esc(text)).append("\"}");
                    }
                    inPkg = line.contains("pkg=" + pkg + " ") || line.contains("pkg=" + pkg + "|");
                    title = null; text = null;
                } else if (inPkg) {
                    if (line.startsWith("android.title=")) title = extractExtra(line);
                    else if (line.startsWith("android.text=")) text = extractExtra(line);
                }
            }
            if (inPkg && (title != null || text != null)) {
                if (n++ > 0) js.append(',');
                js.append("{\"title\":\"").append(esc(title)).append("\",\"text\":\"").append(esc(text)).append("\"}");
            }
        } catch (Throwable t) {
            System.err.println("anbridge: notifications parse failed: " + t);
        }
        js.append("]");
        return js.toString();
    }

    // "android.title=String (Spotify)" -> "Spotify" ; "android.text=Hello" -> "Hello"
    private static String extractExtra(String line) {
        String v = line.substring(line.indexOf('=') + 1).trim();
        int op = v.indexOf('(');
        int cp = v.lastIndexOf(')');
        if (op >= 0 && cp > op) return v.substring(op + 1, cp).trim();
        return v;
    }

    // ---- 3. media session: now-playing of the active session (any app) ----
    // Returns JSON {pkg,title,artist,playing} or {} if none.
    static String mediaStateJson() {
        try {
            String dump = Main.runShell("dumpsys media_session 2>/dev/null");
            String pkg = "", title = "", artist = "";
            boolean playing = false;
            for (String raw : dump.split("\n")) {
                String line = raw.trim();
                if (line.startsWith("package=")) {
                    pkg = line.substring("package=".length()).trim();
                } else if (line.startsWith("metadata:")) {
                    // metadata: size=.. description=Title, Artist, Album
                    int d = line.indexOf("description=");
                    if (d >= 0) {
                        String desc = line.substring(d + "description=".length()).trim();
                        String[] p = desc.split(",");
                        if (p.length > 0) title = p[0].trim();
                        if (p.length > 1) artist = p[1].trim();
                    }
                } else if (line.contains("state=PlaybackState") || line.startsWith("state=")) {
                    // state=3(PLAYING) / state=PlaybackState {state=3
                    playing = line.contains("state=3") || line.contains("PLAYING");
                }
            }
            if (title.isEmpty() && pkg.isEmpty()) return "{}";
            return "{\"pkg\":\"" + esc(pkg) + "\",\"title\":\"" + esc(title)
                 + "\",\"artist\":\"" + esc(artist) + "\",\"playing\":" + (playing ? "true" : "false") + "}";
        } catch (Throwable t) {
            System.err.println("anbridge: media parse failed: " + t);
            return "{}";
        }
    }

    // ---- media transport control (HarmonyOS AVSession -> Android) ----
    static void mediaDispatch(String cmd) {
        String c;
        switch (cmd) {
            case "play":  c = "play"; break;
            case "pause": c = "pause"; break;
            case "toggle": c = "play-pause"; break;
            case "next":  c = "next"; break;
            case "prev":  c = "previous"; break;
            case "stop":  c = "stop"; break;
            default:      c = cmd; break;
        }
        try {
            Main.runShell("cmd media_session dispatch " + c + " 2>/dev/null");
        } catch (Throwable t) {
            System.err.println("anbridge: media dispatch " + c + " failed: " + t);
        }
    }

    private static String esc(String s) {
        if (s == null) return "";
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.length(); i++) {
            char ch = s.charAt(i);
            if (ch == '\\' || ch == '"') sb.append('\\').append(ch);
            else if (ch < 0x20) sb.append(' ');
            else sb.append(ch);
        }
        return sb.toString();
    }
}

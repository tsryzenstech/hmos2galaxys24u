#!/system/bin/sh
# anbridge_supervisor.sh <sockDir> <prodDir>
#
# Long-lived OWNER of the One UI VirtualDisplay agent. Started ONCE (detached via
# setsid) by anbridge_up.sh and never per request. It launches the agent, monitors
# it, restarts it ONLY if it actually dies, and publishes a "ready" marker once the
# agent is listening. Bring-up requests (DroiTong's getRunningStatus polling + the
# launcher's queryDesktopApps) never touch the agent anymore, so it stops churning
# (the per-request relaunch/stray-kill churned it to death — root-caused 2026-12-11/12).
set -u
SOCK_DIR="${1:-/data/session/sock}"
PROD_DIR="${2:-/data/local/tmp/oneios/anbridge}"
SESSION_DIR="${SOCK_DIR%/*}"
CTL_SOCK="$SOCK_DIR/anbridge_ctl.sock"
READY="$SESSION_DIR/anbridge_ready"
LOG_FILE="$SESSION_DIR/anbridge_agent.log"
log() { echo "anbridge_sup: $(date '+%H:%M:%S') $*"; }

# hmos-host spawns our parent (anbridge_up) with a MINIMAL env lacking BOOTCLASSPATH;
# without it app_process's ART starts with no Android framework and the agent never
# serves. Import One UI's classpath/roots from a live One UI process (we are root).
if [ -z "${BOOTCLASSPATH:-}" ]; then
    for _src in $(pidof system_server zygote64 zygote 2>/dev/null); do
        [ -r /proc/"$_src"/environ ] || continue
        for _kv in $(tr '\0' '\n' < /proc/"$_src"/environ 2>/dev/null | grep -E '^(BOOTCLASSPATH|DEX2OATBOOTCLASSPATH|SYSTEMSERVERCLASSPATH|STANDALONE_SYSTEMSERVER_JARS|ANDROID_ROOT|ANDROID_DATA|ANDROID_ART_ROOT|ANDROID_I18N_ROOT|ANDROID_RUNTIME_ROOT|ANDROID_TZDATA_ROOT)='); do
            export "$_kv"
        done
        break
    done
fi
export CLASSPATH="$PROD_DIR/classes.dex"
export LD_LIBRARY_PATH="$PROD_DIR:${LD_LIBRARY_PATH:-}"

AGENT=0
start_agent() {
    # clear only a dead/stale producer (a healthy one keeps us from getting here)
    for p in $(pidof app_process app_process64 2>/dev/null); do
        grep -q com.anbridge.producer /proc/"$p"/cmdline 2>/dev/null && kill -9 "$p" 2>/dev/null
    done
    rm -f "$CTL_SOCK" "$READY"
    # The agent is OUR child; we are long-lived, so it persists. No per-request relaunch.
    /system/bin/app_process -Danbridge.jni.lib="$PROD_DIR/libanbridge_producer.so" / \
        com.anbridge.producer.Main agent "$SOCK_DIR" >"$LOG_FILE" 2>&1 </dev/null &
    AGENT=$!
    log "launched agent pid=$AGENT"
}

# Publish the Android app list for the agent's APPS handler. The agent itself CANNOT run
# pm/binder once it has a long-running ART (control socket + JNI display lib): any framework
# call (binder OR a ProcessBuilder fork) natively aborts it (root-caused 2026-12-12). We run
# pm/cmd here in FRESH app_process children (quiescent ART) where they work, and hand the
# agent a plain file to read. One `cmd package query-activities` gives every launchable pkg
# in a single call (no per-app fork); `pm list packages -3 -i` gives user apps + installer.
APPS_TSV="$SOCK_DIR/apps.tsv"
refresh_apps() {
    # pm/cmd here are FRESH app_process children (not our long-running agent), so they can
    # talk to the headless system_server. NOTE: `--brief` returned nothing on this build, so
    # parse the full query-activities output for `packageName=` instead (gives the launchable
    # set in one call, no per-app fork). If the launchable set comes back empty (PM still
    # scanning, or query-activities unavailable in this ns), FALL BACK to listing every user
    # app so apps.tsv is never stuck at just the Play Store.
    pkgs=$(pm list packages -3 -i 2>/dev/null)
    launch=$(cmd package query-activities \
        -a android.intent.action.MAIN -c android.intent.category.LAUNCHER 2>/dev/null \
        | grep -oE 'packageName=[A-Za-z0-9_.]+' | sed 's/packageName=//' | sort -u)
    npk=$(printf '%s\n' "$pkgs" | grep -c '^package:')
    nla=$(printf '%s\n' "$launch" | grep -c .)
    [ -z "$pkgs" ] && { echo "anbridge_sup: refresh: pm empty, keep old apps.tsv" >&2; return 0; }
    tmp="$APPS_TSV.$$"
    : > "$tmp"
    printf '%s\n' "$pkgs" | while IFS= read -r line; do
        case "$line" in package:*) ;; *) continue;; esac
        rest=${line#package:}
        pkg=${rest%% *}
        inst=""
        case "$rest" in *installer=*) inst=${rest#*installer=}; inst=${inst%% *};; esac
        [ "$inst" = "null" ] && inst=""
        case "$pkg" in com.samsung.*|com.sec.*) continue;; esac
        # filter by launchable only when we actually have a launchable set
        if [ -n "$launch" ]; then
            printf '%s\n' "$launch" | grep -qx "$pkg" || continue
        fi
        printf '%s\t%s\n' "$pkg" "$inst" >> "$tmp"
    done
    printf '%s\n' "$pkgs" | grep -q 'com.android.vending$' \
        && printf '%s\t\n' "com.android.vending" >> "$tmp"
    if [ -s "$tmp" ]; then
        mv -f "$tmp" "$APPS_TSV" 2>/dev/null
        chmod 0644 "$APPS_TSV" 2>/dev/null
        echo "anbridge_sup: refresh: pm=$npk launch=$nla -> $(wc -l <"$APPS_TSV") apps" >&2
    else
        rm -f "$tmp"
        echo "anbridge_sup: refresh: pm=$npk launch=$nla -> 0 (kept old)" >&2
    fi
}

# Keep One UI's headless framework out of AOD / DOZE_SUSPEND while HarmonyOS owns the panel:
# without this, Keyguard times out in 5 s, drops panel0-backlight to ~100 and sets sec/tsp/enabled=0.
keep_panel_awake() {
    cmd power suppress-ambient-display anbridge all >/dev/null 2>&1 || true
    cmd power set-wakelock list 2>/dev/null | grep -q "SCREEN_BRIGHT_WAKE_LOCK" \
        || cmd power set-wakelock acquire SCREEN_BRIGHT_WAKE_LOCK >/dev/null 2>&1 || true
    _bl=$(cat /sys/class/backlight/panel0-backlight/brightness 2>/dev/null || echo 0)
    _tsp=$(cat /sys/class/sec/tsp/enabled 2>/dev/null || echo 1)
    if [ "${_bl:-0}" -gt 0 ] 2>/dev/null && [ "$_tsp" = "0" ]; then
        log "panel awake ($_bl) but tsp disabled (OneUI Doze); waking OneUI"
        cmd power wakeup >/dev/null 2>&1 || true
    fi
}

log "supervisor start (sock=$SOCK_DIR prod=$PROD_DIR bcp=${BOOTCLASSPATH:+ok})"
start_agent
keep_panel_awake
refresh_apps
REFRESH_EVERY=4   # loop is sleep 3 => refresh ~every 12s
tick=0
while :; do
    if ! kill -0 "$AGENT" 2>/dev/null; then
        rm -f "$READY"
        log "agent $AGENT gone; restarting"
        start_agent
        sleep 2
        continue
    fi
    if [ -S "$CTL_SOCK" ]; then
        if [ ! -f "$READY" ]; then
            chmod 0666 "$CTL_SOCK" 2>/dev/null
            echo "$AGENT" > "$READY"
            log "agent $AGENT ready (listening at $CTL_SOCK)"
        fi
    fi
    _bl=$(cat /sys/class/backlight/panel0-backlight/brightness 2>/dev/null || echo 0)
    _tsp=$(cat /sys/class/sec/tsp/enabled 2>/dev/null || echo 1)
    if [ "${_bl:-0}" -gt 0 ] 2>/dev/null && [ "$_tsp" = "0" ]; then
        keep_panel_awake
    fi
    tick=$((tick + 1))
    if [ "$tick" -ge "$REFRESH_EVERY" ]; then tick=0; refresh_apps; fi
    sleep 3
done

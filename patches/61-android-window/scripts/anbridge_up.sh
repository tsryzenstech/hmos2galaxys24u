#!/system/bin/sh
# anbridge_up.sh [asset dir] [socket dir] - bring One UI's Android framework up
# HEADLESS, next to the running HarmonyOS, WITHOUT letting SurfaceFlinger seize the
# physical panel, and start the Anbridge VirtualDisplay agent (classes.dex +
# libanbridge_producer.so). hmos-host runs it on the guest's request (DroiTong's
# startContainer) with the guest's /vendor/etc/anbridge and the session's socket
# directory (the guest's /dev/hmos); by hand it falls back to the defaults below.
set -u
log() { echo "anbridge_up: $(date '+%H:%M:%S') $*"; }
sp() { setprop "$1" "$2"; }
gp() { getprop "$1"; }

SRC_DIR="${1:-}"
SOCK_DIR="${2:-/data/local/tmp/oneios/session/sock}"
SESSION_DIR="${SOCK_DIR%/*}"
PID_FILE="$SESSION_DIR/anbridge_agent.pid"
LOG_FILE="$SESSION_DIR/anbridge_agent.log"
# The agent runs from a copy in One UI's /data: the guest's image is only mounted in
# hmos-host's namespace, and Native.java looks here first.
PROD_DIR="/data/local/tmp/oneios/anbridge"
# OneOS's stop loop (oneios_switch.sh --stop-loop) ctl.stops One UI's zygote within a
# second of any start; it leaves running what control/stop-loop.allow names.
ONEIOS_CTL="${ANBRIDGE_ONEIOS_CTL:-/data/local/tmp/oneios/control}"
ALLOW_SET=""
ONEUI_UP=""
STARTED_ONEUI=""
CTL_SOCK="$SOCK_DIR/anbridge_ctl.sock"
LOCK_DIR="$SESSION_DIR/anbridge_up.lock"

# Idempotent fast-path: if the agent is already listening, there is nothing to do.
# DroiTong polls getRunningStatus every ~6 s and the napi may ask for bring-up
# repeatedly, so this runs often once we are up.
if [ -S "$CTL_SOCK" ]; then
    # Check for ANY live producer process, not the PID_FILE: churned relaunches
    # overwrite PID_FILE with a dead pid, so a PID_FILE check wrongly relaunches a
    # perfectly good agent and the socket churns (root-caused live 2026-12-11).
    for _p in $(pidof app_process app_process64 2>/dev/null); do
        if grep -q com.anbridge.producer /proc/"$_p"/cmdline 2>/dev/null; then
            echo "$_p" > "$PID_FILE"
            log "agent already listening (pid $_p); nothing to do"
            exit 0
        fi
    done
fi

# Serialize bring-up: only ONE instance at a time. Concurrent invocations used to
# stray-kill each other's freshly-launched agent (line below), so every agent died
# and the bring-up never converged (root-caused live 2026-12-11). Atomic mkdir lock;
# a lock whose owner pid is gone is stale and stolen.
if [ -d "$LOCK_DIR" ]; then
    _lp=$(cat "$LOCK_DIR/pid" 2>/dev/null)
    { [ -z "$_lp" ] || ! kill -0 "$_lp" 2>/dev/null; } && rm -rf "$LOCK_DIR" 2>/dev/null
fi
if ! mkdir "$LOCK_DIR" 2>/dev/null; then
    log "another anbridge_up is running; skipping this request"
    exit 0
fi
echo $$ > "$LOCK_DIR/pid"

# If the bring-up fails BEFORE One UI's framework is up, hand zygote back to the stop loop
# so nothing half-started lingers. But once system_server is up, KEEP it up even if the
# agent step fails: the agent crashes when started against a still-cold runtime, and the
# next bring-up (now warm) starts it fine — tearing One UI down on every agent miss made it
# restart cold forever and never converge (seen live 2026-12-10). anbridge_down.sh / a new
# session still remove the allow. The lock is always released.
trap 'rc=$?; rm -rf "$LOCK_DIR" 2>/dev/null; if [ $rc -ne 0 ] && [ -n "$ALLOW_SET" ] && [ -z "$ONEUI_UP" ]; then rm -f "$ONEIOS_CTL/stop-loop.allow" "$SESSION_DIR/stop-loop.allow"; log "failed ($rc) before One UI up: zygote back to the stop loop"; fi' EXIT

if [ -n "$SRC_DIR" ] && [ -f "$SRC_DIR/classes.dex" ] && [ -f "$SRC_DIR/libanbridge_producer.so" ]; then
    mkdir -p "$PROD_DIR"
    # Also copy the supervisor + this script so a NEW build's versions reach PROD_DIR (the
    # agent runs SUP_SH from PROD_DIR; without this, PROD kept a stale supervisor across
    # builds — fixed 2026-12-12). The .sh files are optional (don't block on their absence).
    for f in classes.dex libanbridge_producer.so; do
        cmp -s "$SRC_DIR/$f" "$PROD_DIR/$f" 2>/dev/null || cp -f "$SRC_DIR/$f" "$PROD_DIR/$f"
    done
    for f in anbridge_supervisor.sh anbridge_up.sh; do
        [ -f "$SRC_DIR/$f" ] && { cmp -s "$SRC_DIR/$f" "$PROD_DIR/$f" 2>/dev/null || cp -f "$SRC_DIR/$f" "$PROD_DIR/$f"; chmod 0755 "$PROD_DIR/$f" 2>/dev/null; }
    done
    chmod 0644 "$PROD_DIR/classes.dex"; chmod 0755 "$PROD_DIR/libanbridge_producer.so"
fi
if [ ! -f "$PROD_DIR/classes.dex" ] || [ ! -f "$PROD_DIR/libanbridge_producer.so" ]; then
    PROD_DIR=""
    for d in /data/local/tmp/anbridge /vendor/etc/anbridge; do
        if [ -f "$d/classes.dex" ] && [ -f "$d/libanbridge_producer.so" ]; then
            PROD_DIR="$d"
            break
        fi
    done
fi

# 0. Sanity: One UI native SurfaceFlinger must be alive.
pidof surfaceflinger >/dev/null 2>&1 || { log "FATAL surfaceflinger (native) not running"; exit 1; }
pidof composer_host >/dev/null 2>&1 || log "WARN HarmonyOS composer_host not seen"

# 1. Start headless One UI framework if not already up.
if [ "$(gp init.svc.zygote)" != running ] || ! pidof system_server >/dev/null 2>&1; then
    sp debug.sf.hwc.canbypass 0
    sp debug.sf.disable_hwc_vds 0
    sp debug.sf.enable_hwc_vds 1

    log "starting audioserver/media/netd/zygote (headless, no composer handoff)"
    # The stop loop runs in the host mount ns and reads control/stop-loop.allow there, but
    # this script runs in hmos-host's ns where control/ is NOT mounted (confirmed live
    # 2026-12-10) — so a write to $ONEIOS_CTL never reaches the loop. The session dir, in
    # contrast, is the SAME inode in both namespaces (bidirectional, verified live), so also
    # drop the allow there; the switcher's read_allowed reads $SESSION/stop-loop.allow too.
    if [ -d "$ONEIOS_CTL" ]; then
        echo "zygote zygote_secondary" > "$ONEIOS_CTL/stop-loop.allow" && ALLOW_SET=1
    fi
    echo "zygote zygote_secondary" > "$SESSION_DIR/stop-loop.allow" && ALLOW_SET=1
    log "stop loop told to leave zygote running (ctl + $SESSION_DIR/stop-loop.allow)"
    sleep 1.2   # its next look (one a second) reads the file before zygote starts
    sp ctl.start installd
    for svc in audioserver media mediaextractor; do sp ctl.start "$svc"; done
    sp ctl.restart netd 2>/dev/null
    sp ctl.start zygote
    n=0; while [ $n -lt 40 ] && [ "$(gp init.svc.zygote)" != running ]; do sleep 0.5; n=$((n+1)); done
    [ "$(gp init.svc.zygote)" = running ] || { log "FATAL zygote did not start"; exit 2; }
    log "zygote up; waiting for system_server"

    t=0; ss=""
    while [ $t -lt 90 ]; do
        ss=$(pidof system_server 2>/dev/null); case "$ss" in *" "*) ss="";; esac
        [ -n "$ss" ] && break; sleep 1; t=$((t+1))
    done
    [ -n "$ss" ] || { log "FATAL system_server did not start in 90s"; exit 3; }
    log "system_server $ss up"
    STARTED_ONEUI=1
    ONEUI_UP=1
else
    log "One UI framework already running"
    ONEUI_UP=1
fi

if ! pidof composer_host >/dev/null 2>&1; then
    log "WARN composer_host gone — SurfaceFlinger may have taken the panel (Crux 2 FAIL)"
fi

# 2. Start Anbridge VirtualDisplay agent if not already alive.
if [ -f "$PID_FILE" ]; then
    OLD_PID=$(cat "$PID_FILE" 2>/dev/null)
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        log "anbridge agent already running (pid $OLD_PID)"
        exit 0
    fi
fi

[ -n "$PROD_DIR" ] || { log "FATAL classes.dex / libanbridge_producer.so not found"; exit 4; }
mkdir -p "$SOCK_DIR"
# The agent's sockets only: anbridge_up.sock in the same directory is hmos-host's bring-up
# broker, and deleting it cuts DroiTong off from every later bring-up (seen live 2026-12-09).
for f in "$SOCK_DIR"/anbridge_*.sock; do
    case "${f##*/}" in anbridge_up.sock) ;; *) rm -f "$f" ;; esac
done

# system_server's pid shows up long before its services are registered; an agent started
# then dies inside the Android runtime with nothing on stdout/stderr (seen live 2026-12-09:
# "agent exited early", empty log). Wait for the services the agent uses.
t=0
for svc in package activity display power; do
    while ! service check "$svc" 2>/dev/null | grep -q ": found"; do
        [ $t -lt 120 ] || { log "FATAL service $svc not registered after 120s"; exit 7; }
        sleep 1; t=$((t+1))
    done
done
log "system services ready after ${t}s"

# Prevent One UI's headless Keyguard/DozeService from dimming the physical panel to
# AOD brightness (100) and disabling /sys/class/sec/tsp/enabled after 5s of idle.
cmd power suppress-ambient-display anbridge all >/dev/null 2>&1 || true
cmd power set-wakelock list 2>/dev/null | grep -q "SCREEN_BRIGHT_WAKE_LOCK" \
    || cmd power set-wakelock acquire SCREEN_BRIGHT_WAKE_LOCK >/dev/null 2>&1 || true
cmd power wakeup >/dev/null 2>&1 || true

# ---- Agent: owned by a long-lived supervisor, NOT relaunched per request ----
# Relaunching the agent on every bring-up request churned it to death. A single
# detached supervisor now owns it (starts once, monitors, restarts only on real
# death, publishes a ready marker). This script just ensures the supervisor runs
# and waits for ready.
READY="$SESSION_DIR/anbridge_ready"
SUP_LOCK="$SESSION_DIR/anbridge_sup.lock"
# Resolve the supervisor script. hmos-host passes SRC_DIR=the guest's /vendor/etc/anbridge,
# but this script runs in the ANDROID/One UI context where /vendor is One UI's vendor (our
# baked files are NOT there) — so /vendor/etc/anbridge is empty here and the old fallback
# failed with "No such file" (root-caused live 2026-12-12). PROD_DIR is the copy in One UI's
# /data that is always reachable; prefer it.
SUP_SH="$SRC_DIR/anbridge_supervisor.sh"
[ -f "$SUP_SH" ] || SUP_SH="$PROD_DIR/anbridge_supervisor.sh"
[ -f "$SUP_SH" ] || SUP_SH="/vendor/etc/anbridge/anbridge_supervisor.sh"

agent_up() {
    [ -S "$CTL_SOCK" ] || return 1
    for _p in $(pidof app_process app_process64 2>/dev/null); do
        grep -q com.anbridge.producer /proc/"$_p"/cmdline 2>/dev/null && return 0
    done
    return 1
}

if agent_up && [ -f "$READY" ]; then
    log "agent already up (supervisor); ready"
    exit 0
fi

# ensure ONE supervisor is running (atomic lock; steal a dead owner's lock)
if [ -d "$SUP_LOCK" ]; then
    _sp=$(cat "$SUP_LOCK/pid" 2>/dev/null)
    { [ -z "$_sp" ] || ! kill -0 "$_sp" 2>/dev/null; } && rm -rf "$SUP_LOCK" 2>/dev/null
fi
if mkdir "$SUP_LOCK" 2>/dev/null; then
    rm -f "$READY"
    SETSID=$(command -v setsid 2>/dev/null) || SETSID=""
    $SETSID /system/bin/sh "$SUP_SH" "$SOCK_DIR" "$PROD_DIR" >>"$SESSION_DIR/anbridge.log" 2>&1 </dev/null &
    _supid=$!
    echo "$_supid" > "$SUP_LOCK/pid"
    log "started anbridge supervisor (pid $_supid, $SUP_SH)"
fi

# wait for the supervisor to bring the agent up (cold One UI can take 1-2 min)
n=0
while [ $n -lt 240 ]; do
    if agent_up && [ -f "$READY" ]; then
        log "agent ready (supervisor)"
        exit 0
    fi
    sleep 1; n=$((n+1))
done
log "FATAL agent not ready after 240s (supervisor); see $LOG_FILE"
exit 5

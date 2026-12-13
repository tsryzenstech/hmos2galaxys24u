#!/system/bin/sh
# anbridge_down.sh — stop the anbridge VirtualDisplay agent and One UI framework,
# leaving HarmonyOS unaffected.
set -u
log() { echo "anbridge_down: $*"; }

SOCK_DIR="${2:-/data/local/tmp/oneios/session/sock}"
PID_FILE="${SOCK_DIR%/*}/anbridge_agent.pid"
# OneOS's stop loop (oneios_switch.sh --stop-loop) ctl.stops One UI's zygote within a
# second of any start; it leaves running what control/stop-loop.allow names.
ONEIOS_CTL="${ANBRIDGE_ONEIOS_CTL:-/data/local/tmp/oneios/control}"

log "stopping anbridge agent + One UI framework"
if [ -f "$PID_FILE" ]; then
    P=$(cat "$PID_FILE" 2>/dev/null)
    [ -n "$P" ] && kill "$P" 2>/dev/null
    rm -f "$PID_FILE"
fi
pkill -f "com.anbridge.producer.Main" 2>/dev/null || true
# The agent's sockets only: anbridge_up.sock in the same directory is hmos-host's bring-up
# broker, and deleting it cuts DroiTong off from every later bring-up (seen live 2026-12-09).
for f in "$SOCK_DIR"/anbridge_*.sock; do
    case "${f##*/}" in anbridge_up.sock) ;; *) rm -f "$f" ;; esac
done

rm -f "$ONEIOS_CTL/stop-loop.allow"   # the stop loop keeps zygote stopped again
cmd power set-wakelock release SCREEN_BRIGHT_WAKE_LOCK >/dev/null 2>&1 || true
cmd power suppress-ambient-display anbridge none >/dev/null 2>&1 || true
setprop ctl.stop zygote
setprop ctl.stop zygote_secondary 2>/dev/null
n=0; while [ $n -lt 20 ] && pidof system_server >/dev/null 2>&1; do sleep 0.5; n=$((n+1)); done
for svc in media mediaextractor audioserver; do setprop ctl.stop "$svc"; done
for p in debug.sf.hwc.canbypass debug.sf.disable_hwc_vds debug.sf.enable_hwc_vds; do
    setprop "$p" "" 2>/dev/null
done
if pidof system_server >/dev/null 2>&1; then
    log "WARN system_server still alive ($(pidof system_server)) — check HarmonyOS display"
else
    log "anbridge agent + One UI framework down; HarmonyOS unaffected"
fi

#!/bin/bash
# Hotswap patches/61-android-window/scripts/*.sh into a currently running HarmonyOS
# session (bind-mounts over /data/session/root/vendor/etc/anbridge and restarts
# anbridge_supervisor.sh cleanly without stopping HarmonyOS).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SDIR="$HERE/scripts"
ADB="${ADB:-/home/ryzen/hmos-build/adbwrap.sh}"
command -v "$ADB" >/dev/null 2>&1 || ADB=adb

"$ADB" shell "mkdir -p /data/local/tmp/anbridge-hotswap"
for f in anbridge_up.sh anbridge_supervisor.sh anbridge_down.sh anbridge_launch.sh; do
    [ -f "$SDIR/$f" ] && "$ADB" push "$SDIR/$f" /data/local/tmp/anbridge-hotswap/
done

"$ADB" shell su <<'REMOTE'
set -eu
DEST=/data/local/tmp/oneios/anbridge
HS=/data/local/tmp/oneios/session/hotswap
mkdir -p "$DEST" "$HS"
cp -f /data/local/tmp/anbridge-hotswap/*.sh "$DEST/"
cp -f /data/local/tmp/anbridge-hotswap/*.sh "$HS/"
chmod 0755 "$DEST"/*.sh "$HS"/*.sh
rm -rf /data/local/tmp/anbridge-hotswap

GPID=$(grep -l "hmos-host" /proc/[0-9]*/comm 2>/dev/null | head -n1 | cut -d/ -f3 || true)
[ -n "$GPID" ] || { echo "No active HarmonyOS session; staged into $DEST only"; exit 0; }

OLD_SUP=$(pgrep -f "anbridge_supervisor\.sh" || true)
[ -n "$OLD_SUP" ] && { kill $OLD_SUP 2>/dev/null || true; sleep 1; }
rm -rf /data/local/tmp/oneios/session/anbridge_sup.lock /data/local/tmp/oneios/session/anbridge_ready 2>/dev/null || true

nsenter -t "$GPID" -m /system/bin/sh <<'NS'
set -u
VDIR=/data/session/root/vendor/etc/anbridge
HS=/data/session/hotswap
for f in anbridge_up.sh anbridge_supervisor.sh anbridge_down.sh anbridge_launch.sh; do
    if [ -f "$HS/$f" ] && [ -f "$VDIR/$f" ]; then
        umount "$VDIR/$f" 2>/dev/null || true
        mount -o bind "$HS/$f" "$VDIR/$f"
    fi
done
mkdir -p /data/session/anbridge_sup.lock
setsid /system/bin/sh "$VDIR/anbridge_supervisor.sh" /data/session/sock /data/local/tmp/oneios/anbridge >>/data/session/anbridge.log 2>&1 </dev/null &
echo "$!" > /data/session/anbridge_sup.lock/pid
NS
echo "hotswap applied to GPID=$GPID"
REMOTE

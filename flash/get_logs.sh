#!/bin/sh
# Pull the logs of the last HarmonyOS sessions (One UI running, USB debugging on, root through KernelSU).
#   ./get_logs.sh [folder]
# What: the session log hmos-host wrote (session/xnuhost.log, logs/xnuhost-*.log), the OneOS fork's own
# switch and return logs, hmos-audio's output, the kernel log (hmos_compat lines) and, when a session is
# running, HarmonyOS' hilog.
set -e
OUT=${1:-hmos-logs-$(date +%Y%m%d-%H%M%S)}
STAGE=/data/local/tmp/oneios
mkdir -p "$OUT"
adb wait-for-device
adb shell su -c "'mkdir -p /data/local/tmp/hmos-logs && cd $STAGE && \
  for f in session/xnuhost.log logs/xnuhost-*.log switch.log return.log return.outcome control/display.log; do \
    [ -f \$f ] && cp \$f /data/local/tmp/hmos-logs/\$(echo \$f | tr / _); done; \
  dmesg > /data/local/tmp/hmos-logs/dmesg.txt; \
  P=\$(cat session/xnuhost.pid 2>/dev/null); \
  if [ -n \"\$P\" ] && [ -d /proc/\$P ]; then \
    G=\$(ls /proc/\$P/task/*/children 2>/dev/null | head -1 | xargs cat 2>/dev/null | cut -d\" \" -f1); \
    [ -n \"\$G\" ] && nsenter -t \$G -m -p -n -- chroot /proc/\$G/root /system/bin/hilog -x > /data/local/tmp/hmos-logs/hilog.txt 2>&1; \
  fi; chmod -R a+r /data/local/tmp/hmos-logs'"
adb pull /data/local/tmp/hmos-logs/. "$OUT/"
adb shell su -c "'rm -rf /data/local/tmp/hmos-logs'"
echo "logs in $OUT"

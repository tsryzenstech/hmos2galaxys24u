#!/system/bin/sh
# On the phone, as root, during a HarmonyOS session: the guest's processes (init and its descendants),
# HarmonyOS' own lines from the kernel log and the state of the session.
#   adb push tools/session-diag.sh /data/local/tmp/ && adb shell su -c "sh /data/local/tmp/session-diag.sh"
STAGE=/data/local/tmp/oneios
INIT=$(cat /sys/module/hmos_compat/parameters/ns_pid 2>/dev/null)
echo "session state: $(cat $STAGE/control/state 2>/dev/null), guest init: ${INIT:-none}"
[ -n "$INIT" ] && [ "$INIT" != 0 ] || exit 0
# descendants of init, by walking ppid
LIST=" $INIT "
changed=1
while [ $changed = 1 ]; do
  changed=0
  for st in /proc/[0-9]*/stat; do
    read -r pid comm state ppid rest < "$st" 2>/dev/null || continue
    case "$LIST" in *" $pid "*) continue;; esac
    case "$LIST" in *" $ppid "*) LIST="$LIST$pid "; changed=1;; esac
  done
done
n=0
for pid in $LIST; do
  [ -r /proc/$pid/cmdline ] || continue
  n=$((n + 1))
  printf "%6s %-5s %s\n" "$pid" "$(cut -d' ' -f3 /proc/$pid/stat)" "$(tr '\0' ' ' < /proc/$pid/cmdline | cut -c1-90)"
done
echo "guest processes: $n"
echo "--- kernel log (HarmonyOS)"
dmesg | grep -vE "Control message: Could not find|kiwi_v2|fps_qfs|cpufreq_hw" | grep -iE "\[init|init\[|ueventd|samgr|foundation|render_service|composer|hmos|hilog|appspawn" | tail -40

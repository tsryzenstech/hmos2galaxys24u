#!/system/bin/sh
# anbridge_launch.sh <android.package.name>
# Launch an installed One UI app onto the anbridge virtual display. Requires
# anbridge_up.sh to have started the framework + producer.
set -u
PKG="${1:?usage: anbridge_launch.sh <package>}"
VD=$(dumpsys display 2>/dev/null | grep -A2 -i "anbridge" | grep -oE "mDisplayId=[0-9]+" | head -1 | cut -d= -f2)
if [ -z "$VD" ]; then echo "anbridge_launch: virtual display not found (is the producer up?)"; exit 1; fi
echo "anbridge_launch: $PKG -> display $VD"
# --display is honoured by `am start` on Android 10+; the producer also sets
# launchDisplayId for apps that ignore the shell flag.
am start --display "$VD" -n "$(cmd package resolve-activity --brief "$PKG" | tail -1)" 2>/dev/null \
  || am start --display "$VD" "$PKG" 2>/dev/null \
  || echo "anbridge_launch: could not launch $PKG"

@echo off
setlocal
REM Pull the logs of the last HarmonyOS sessions (One UI running, USB debugging on, root through KernelSU).
REM Same as get_logs.sh: session log, the OneOS fork's logs, dmesg, hilog of a running session.
set OUT=%~1
if "%OUT%"=="" set OUT=hmos-logs
set STAGE=/data/local/tmp/oneios
if not exist "%OUT%" mkdir "%OUT%"
adb wait-for-device
adb shell su -c "'mkdir -p /data/local/tmp/hmos-logs && cd %STAGE% && for f in session/xnuhost.log logs/xnuhost-*.log switch.log return.log return.outcome control/display.log; do [ -f $f ] && cp $f /data/local/tmp/hmos-logs/$(echo $f | tr / _); done; dmesg > /data/local/tmp/hmos-logs/dmesg.txt; chmod -R a+r /data/local/tmp/hmos-logs'"
adb pull /data/local/tmp/hmos-logs/. "%OUT%"
adb shell su -c "'rm -rf /data/local/tmp/hmos-logs'"
echo logs in %OUT%

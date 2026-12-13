#!/bin/sh
# Label the staged HarmonyOS images so that the kernel's loop driver may read them (run on the PC, phone on adb).
#
# hmos-host attaches the image set's files to loop devices. The loop's reads run in the kernel's SELinux
# domain, which One UI's policy (a user build) does not let read shell_data_file, the label of everything
# under /data/local/tmp: every read then fails with EIO. vold_data_file (vold's own loop images) can be read
# and written. In a session the fork binds /data/image read-only, so hmos-host cannot relabel them itself:
# run this once after staging a new image set.
#
#   tools/stage-label.sh [stage]      (default stage: /data/local/tmp/oneios)
STAGE=${1:-/data/local/tmp/oneios}
adb shell "su -c 'chcon u:object_r:vold_data_file:s0 $STAGE/image/*.img && ls -Z $STAGE/image/*.img'"

#!/bin/bash
# Static aarch64 programs (no HarmonyOS or Android libraries): hmos-host (the runtime's session process),
# hmos-oobedone, sqlite3, the idle placeholder.
# Needs: aarch64-linux-gnu-gcc (glibc static), git.
set -e
. "$(dirname "$0")/env.sh"
CC="aarch64-linux-gnu-gcc -static -O2"
STRIP=aarch64-linux-gnu-strip
P=$REPO/patches
S=$REPO/src
B=$WORK/static; mkdir -p "$B" "$REPO/prebuilt/runtime/bin" "$P/00-core/files/bin" "$P/53-region-bypass-cn/files/bin"

$CC -Wall -Wno-unused-result -Wno-format-truncation -o "$REPO/prebuilt/runtime/bin/hmos-host" "$S/host/hmos-host.c" -lpthread
$CC -Wall -Wextra -o "$P/53-region-bypass-cn/files/bin/hmos-user-tweaks" "$S/region/hmos-user-tweaks.c"
$CC -o "$P/22-camera-daemon-idle/files/bin/CameraDaemon" "$S/idle/idle.c"

# sqlite (public domain) for hmos-oobedone and the debug shell
cd "$B"
[ -f sqlite/sqlite3.c ] || git clone -q --depth 1 https://github.com/azadkuh/sqlite-amalgamation sqlite
F="-DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=0 -DSQLITE_DEFAULT_MEMSTATUS=0 -Isqlite"
$CC -w $F -o "$P/50-remove-setup-wizard/files/bin/hmos-oobedone" "$S/oobe/hmos-oobedone.c" sqlite/sqlite3.c
$CC -w $F -o "$P/00-core/files/bin/hmos-sync-tokens" "$S/tokensync/hmos-sync-tokens.c" sqlite/sqlite3.c
$CC -w $F -o "$P/60-debug-tools/files/bin/sqlite3" sqlite/shell.c sqlite/sqlite3.c

$STRIP "$REPO/prebuilt/runtime/bin/hmos-host" "$P"/00-core/files/bin/* "$P"/22-camera-daemon-idle/files/bin/* \
  "$P"/50-remove-setup-wizard/files/bin/* "$P"/53-region-bypass-cn/files/bin/* "$P"/60-debug-tools/files/bin/*
echo "static programs rebuilt"

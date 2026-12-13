#!/usr/bin/env bash
# Builds the anbridge producer into a single classes.dex runnable via app_process.
# Run in WSL. Uses WSL javac + the Windows Android SDK's android.jar and d8.jar.
set -euo pipefail

SDK="/mnt/c/Users/alezz/AppData/Local/Android/Sdk"
ANDROID_JAR="$SDK/platforms/android-36/android.jar"   # compile target (stable stubs)
D8_JAR="$SDK/build-tools/36.0.0/lib/d8.jar"
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/java"
OUT="$HERE/out"
MIN_API=34

rm -rf "$OUT"; mkdir -p "$OUT/classes"
echo "== javac =="
find "$SRC" -name '*.java' > "$OUT/sources.txt"
javac -source 17 -target 17 -cp "$ANDROID_JAR" -d "$OUT/classes" @"$OUT/sources.txt"

echo "== d8 =="
CLASSES=$(find "$OUT/classes" -name '*.class')
java -cp "$D8_JAR" com.android.tools.r8.D8 \
    --min-api "$MIN_API" --output "$OUT" --lib "$ANDROID_JAR" $CLASSES

echo "built: $OUT/classes.dex"
ls -l "$OUT/classes.dex"

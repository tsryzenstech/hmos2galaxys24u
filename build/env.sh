# Settings for the build scripts. Edit or export before running build/*.sh.
#
#   S24U_KERNEL   the phone's kernel source, configured and built once (Samsung's SM-S928B release for the
#                 firmware on the phone, opensource.samsung.com; see build_kmod.sh)
#   NDK           Android NDK (r28 tested) for hmos-audio
#   OH_SRC        OpenHarmony 5.1 sources (created by fetch_oh_sources.sh)
#   SYSROOT       HarmonyOS sysroot (created by make_sysroot.sh)
#   MESA_SRC      Mesa 26.1 source tree (any 26.1-devel snapshot with freedreno/kgsl)
REPO=$(cd "$(dirname "${BASH_SOURCE:-$0}")/.." && pwd)
: "${WORK:=$REPO/build/work}"
: "${S24U_KERNEL:=$WORK/kernel-sm-s928b}"
: "${NDK:=${ANDROID_NDK_HOME:-$HOME/Android/Sdk/ndk/28.2.13676358}}"
: "${OH_SRC:=$WORK/openharmony}"
: "${SYSROOT:=$WORK/sysroot}"
: "${MESA_SRC:=$WORK/mesa}"
export REPO WORK S24U_KERNEL NDK OH_SRC SYSROOT MESA_SRC
# clang/lld: the system's, or the NDK's when the system has no ld.lld (it also knows the aarch64-linux-ohos target)
command -v ld.lld >/dev/null 2>&1 || PATH="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin:$PATH"
export PATH="$REPO/build:$PATH"
mkdir -p "$WORK"

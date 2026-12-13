/*
 * libhmos_pid1.so: HarmonyOS' init refuses to run unless getpid() is 1 (startup_init services/init/main.c,
 * "Process id error"). One UI's kernel has no PID namespaces (CONFIG_PID_NS is off), so hmos-host starts
 * init as an ordinary process with this library in LD_PRELOAD: getpid() answers 1 in that process only.
 *
 * The library removes LD_PRELOAD from the environment as it loads, so init's children never get it, and a
 * process that forks from init gets its own pid again (the pid is compared with the one init started with).
 * Signals init sends to "itself" by pid 1 would reach One UI's init: hmos_compat refuses every signal from
 * the guest to a process that is not the guest's.
 *
 * Built with ohos-clang against the HarmonyOS sysroot (build/build_ohos.sh). License: Apache-2.0
 */
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static pid_t init_pid;

__attribute__((constructor)) static void hmos_pid1_init(void)
{
	init_pid = (pid_t)syscall(SYS_getpid);
	unsetenv("LD_PRELOAD");
}

pid_t getpid(void)
{
	pid_t p = (pid_t)syscall(SYS_getpid);
	return p == init_pid ? 1 : p;
}

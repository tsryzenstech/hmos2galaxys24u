/*
 * hmos-host: runs the HarmonyOS userspace next to One UI on the Galaxy S24 Ultra (SM-S928B, e3q, SM8650),
 * as the guest process of the OneOS fork's takeover session (session ABI 1, `oneos/interface.md`).
 *
 * The fork stops One UI's zygote and system_server, then starts this program, as root, in a new mount
 * namespace in which the stage is /data:
 *
 *   hmos-host --session-abi 1 --mode takeover --runtime /data/runtime --image /data/image \
 *             --data /data/data --session /data/session
 *
 * What it does:
 *   1. loads hmos_compat.ko (the kernel features OpenHarmony needs on One UI's kernel, src/kmod);
 *   2. serves <session>/display.sock to the fork's display helper and learns the panel mode from it;
 *   3. attaches the image set's erofs images and the guest's data image to loop devices and builds the
 *      HarmonyOS root in <session>/root: system as /, vendor, sys_prod, chip_prod, ... and /data;
 *      a /dev of its own (an allow-list of the phone's nodes, permissions from HarmonyOS' ueventd.config),
 *      binderfs, a read-only /sys with a few writable nodes, the sockets of the bridges in /dev/hmos;
 *   4. starts the host-side bridges (hmos-audio: AAudio; a QRTR socket broker; an hdc TCP relay);
 *   5. starts HarmonyOS' init (second stage) as PID 1 of new PID, UTS, IPC and network namespaces,
 *      chrooted in the root; moves the phone's wlan0 into that network namespace;
 *   6. relays the composer's frames to the display helper, writes <session>/ready at the first one;
 *   7. HarmonyOS "restart" (reboot(2) in the PID namespace kills its init with SIGHUP) starts it again in
 *      place; "power off" (SIGINT) or SIGTERM from the fork ends the session: exit means return to One UI.
 *
 * It writes only under the data and session folders, never grabs an input device, uses no realtime
 * thread and never reboots (oneos/interface.md, section 5).
 *
 * License: Apache-2.0
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <glob.h>
#include <limits.h>
#include <linux/bpf.h>
#include <linux/genetlink.h>
#include <linux/input.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#include "xhd.h"

#define VERSION "0.1.0"
#define KMOD_NAME "hmos_compat"
#define MAX_RESTARTS 8
#define AF_QIPCRTR_ 42

/* ------------------------------------------------------------------ log */

static struct timespec t_start;

static void hlog(char level, const char *fmt, ...)
{
	struct timespec now;
	char buf[1024];
	va_list ap;
	clock_gettime(CLOCK_MONOTONIC, &now);
	long ms = (now.tv_sec - t_start.tv_sec) * 1000 + (now.tv_nsec - t_start.tv_nsec) / 1000000;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	/* the framing of the OneOS fork's session log reader (oneos/interface.md section 8) */
	if (level == 'G') /* a line of the guest's own: the fork's "guest" framing */
		printf("[%ld.%03ld] guest     %s\n", ms / 1000, ms % 1000, buf);
	else
		printf("[%ld.%03ld] xnuhost %c %s\n", ms / 1000, ms % 1000, level, buf);
	fflush(stdout);
}
#define LOGI(...) hlog('I', __VA_ARGS__)
#define LOGE(...) hlog('E', __VA_ARGS__)
#define LOGD(...) do { if (verbose) hlog('D', __VA_ARGS__); } while (0)

/* --------------------------------------------------------------- config */

static int verbose, check_only;
static const char *opt_runtime = "/data/runtime", *opt_image = "/data/image", *opt_data = "/data/data",
		  *opt_session = "/data/session";
static char root_dir[PATH_MAX], sock_dir[PATH_MAX];

#define MAX_CONF 128
static struct { char key[64]; char val[1024]; } conf[MAX_CONF];
static int nconf;

static void conf_load(const char *path)
{
	FILE *f = fopen(path, "re");
	char line[1200];
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char *s = line, *eq;
		while (*s == ' ' || *s == '\t')
			s++;
		if (*s == '#' || !(eq = strchr(s, '=')))
			continue;
		*eq = 0;
		char *v = eq + 1, *k = s;
		v[strcspn(v, "\r\n")] = 0;
		for (char *e = eq - 1; e >= k && (*e == ' ' || *e == '\t'); e--)
			*e = 0;
		int i;
		for (i = 0; i < nconf && strcmp(conf[i].key, k); i++)
			;
		if (i == MAX_CONF)
			continue;
		snprintf(conf[i].key, sizeof(conf[i].key), "%s", k);
		snprintf(conf[i].val, sizeof(conf[i].val), "%s", v);
		if (i == nconf)
			nconf++;
	}
	fclose(f);
	LOGI("config: %s", path);
}

static const char *cget(const char *k, const char *def)
{
	for (int i = 0; i < nconf; i++)
		if (!strcmp(conf[i].key, k))
			return conf[i].val;
	return def;
}

static long cgeti(const char *k, long def)
{
	const char *v = cget(k, NULL);
	return v && *v ? strtol(v, NULL, 0) : def;
}

/* ---------------------------------------------------------------- utils */

static int mkdirs(const char *path, mode_t mode)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++)
		if (*p == '/') {
			*p = 0;
			mkdir(tmp, mode);
			*p = '/';
		}
	return (mkdir(tmp, mode) == 0 || errno == EEXIST) ? 0 : -1;
}

static int write_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC | O_CREAT | O_TRUNC, 0644);
	if (fd < 0)
		return -1;
	ssize_t n = write(fd, s, strlen(s));
	close(fd);
	return n == (ssize_t)strlen(s) ? 0 : -1;
}

static int read_str(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, len - 1);
	close(fd);
	if (n < 0)
		return -1;
	buf[n] = 0;
	buf[strcspn(buf, "\n")] = 0;
	return 0;
}

static int run(char *const argv[])
{
	pid_t p = fork();
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0);
		execv(argv[0], argv);
		_exit(127);
	}
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int pathf(char *out, size_t len, const char *a, const char *b)
{
	return snprintf(out, len, "%s/%s", a, b[0] == '/' ? b + 1 : b) >= (int)len ? -1 : 0;
}

/* --------------------------------------------------------------- kernel */

static int kmod_load(void)
{
	char ko[PATH_MAX], params[1400], cmdline[1024];
	struct stat st;
	if (stat("/sys/module/" KMOD_NAME, &st) == 0) {
		/* left by an earlier session: this runtime's own version, unless it cannot be unloaded */
		write_str("/sys/module/" KMOD_NAME "/parameters/ns_pid", "0");
		if (syscall(SYS_delete_module, KMOD_NAME, O_NONBLOCK) != 0) {
			LOGI("kernel module " KMOD_NAME " of an earlier session still in use: reused");
			goto cmd;
		}
		LOGI("kernel module " KMOD_NAME " of an earlier session unloaded");
	}
	pathf(ko, sizeof(ko), opt_runtime, cget("kmod", "lib/modules/" KMOD_NAME ".ko"));
	int fd = open(ko, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		LOGE("no kernel module %s: %s", ko, strerror(errno));
		return -1;
	}
	snprintf(params, sizeof(params), "%s", cget("kmod_params", ""));
	if (syscall(SYS_finit_module, fd, params, 0) != 0 && errno != EEXIST) {
		LOGE("loading %s failed: %s (the module must be built for this phone's kernel, docs/BUILDING.md)",
		     ko, strerror(errno));
		close(fd);
		return -1;
	}
	close(fd);
	LOGI("kernel module " KMOD_NAME " loaded");
cmd:
	/* the command line HarmonyOS' init reads from /proc/cmdline (ohos.boot.*, hardware=) */
	/* a last word of our own: HarmonyOS keeps the newline of /proc/cmdline in the last value (seen on the
	 * phone: "Illegal param value HMOSE3Q\n" for ohos.boot.sn) */
	snprintf(cmdline, sizeof(cmdline), "%s hmos.guest=1", cget("cmdline", "hardware=e3q"));
	if (write_str("/sys/module/" KMOD_NAME "/parameters/cmdline", cmdline))
		LOGE("setting the guest's /proc/cmdline failed: %s", strerror(errno));
	return 0;
}

static void kmod_register(pid_t pid)
{
	char s[32];
	snprintf(s, sizeof(s), "%d", (int)pid);
	if (write_str("/sys/module/" KMOD_NAME "/parameters/ns_pid", s))
		LOGE("registering the guest's PID namespace failed: %s", strerror(errno));
	else
		LOGI("guest PID namespace registered with " KMOD_NAME " (init is pid %d)", (int)pid);
}

static void kmod_unload(void)
{
	write_str("/sys/module/" KMOD_NAME "/parameters/ns_pid", "0");
	if (!cgeti("kmod_unload", 1))
		return;
	/* the guest's last processes may still hold /dev/access_token_id for a moment */
	for (int i = 0; i < 30; i++) {
		if (syscall(SYS_delete_module, KMOD_NAME, O_NONBLOCK) == 0) {
			LOGI("kernel module " KMOD_NAME " unloaded");
			return;
		}
		usleep(100000);
	}
	LOGE("kernel module " KMOD_NAME " still in use: left loaded (%s)", strerror(errno));
}

/* ----------------------------------------------------------------- loop */

static int loop_fds[16], nloop_fds;

static void loop_release(void)
{
	while (nloop_fds > 0)
		close(loop_fds[--nloop_fds]);
}

static int loop_attach(const char *file, int ro, char *dev, size_t len)
{
	int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) {
		LOGE("/dev/loop-control: %s", strerror(errno));
		return -1;
	}
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	close(ctl);
	if (n < 0) {
		LOGE("no free loop device: %s", strerror(errno));
		return -1;
	}
	/* our own node: no wait for One UI's ueventd, nothing written to its /dev */
	snprintf(dev, len, "%s/dev/loop%d", opt_session, n);
	unlink(dev);
	/* the real major:minor from sysfs: with loop.max_part the minor is not n (ENXIO on the phone) */
	char sysdev[64], mm[32];
	unsigned ma = 7, mi = (unsigned)n;
	snprintf(sysdev, sizeof(sysdev), "/sys/block/loop%d/dev", n);
	for (int i = 0; i < 20 && read_str(sysdev, mm, sizeof(mm)); i++)
		usleep(50000);
	if (read_str(sysdev, mm, sizeof(mm)) == 0)
		sscanf(mm, "%u:%u", &ma, &mi);
	if (mknod(dev, S_IFBLK | 0600, makedev(ma, mi))) {
		LOGE("mknod %s: %s", dev, strerror(errno));
		return -1;
	}
	/* the loop's reads and writes run in the kernel's domain, which One UI's policy (a user build) does not
	 * let touch shell_data_file, the label of everything under /data/local/tmp: unrelabelled, every read of
	 * the loop device fails with EIO. Tested on the phone (2026-12-04): staging/apex_data_file read only,
	 * vold_data_file (vold's own loop images) reads and writes, so an ext4 image mounts read-write. */
	const char *label = cget("loop_label", "u:object_r:vold_data_file:s0");
	char cur[128] = "";
	ssize_t cl = lgetxattr(file, "security.selinux", cur, sizeof(cur) - 1);
	if (cl > 0 && cur[cl - 1] == 0)
		cl--;
	cur[cl > 0 ? cl : 0] = 0;
	/* in a session /data/image is read-only: tools/stage-label.sh (or chcon) labels the staged images first */
	if (*label && strcmp(cur, label) && lsetxattr(file, "security.selinux", label, strlen(label) + 1, 0))
		LOGE("labelling %s as %s (it is %s): %s; label the staged images first (chcon %s)", file, label, cur,
		     strerror(errno), label);
	int ffd = open(file, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	int lfd = open(dev, (ro ? O_RDONLY : O_RDWR) | O_CLOEXEC);
	if (ffd < 0 || lfd < 0) {
		LOGE("loop %s -> %s: %s", file, dev, strerror(errno));
		goto fail;
	}
	struct loop_config lc;
	memset(&lc, 0, sizeof(lc));
	lc.fd = ffd;
	lc.info.lo_flags = LO_FLAGS_AUTOCLEAR | (ro ? LO_FLAGS_READ_ONLY : 0);
	snprintf((char *)lc.info.lo_file_name, LO_NAME_SIZE, "hmos:%s", strrchr(file, '/') + 1);
	if (ioctl(lfd, LOOP_CONFIGURE, &lc)) {
		if (ioctl(lfd, LOOP_SET_FD, ffd) || ioctl(lfd, LOOP_SET_STATUS64, &lc.info)) {
			LOGE("loop setup %s: %s", dev, strerror(errno));
			goto fail;
		}
	}
	/* direct I/O would avoid caching the images twice, but on the phone's /data (f2fs with file-based
	 * encryption) the loop's reads then fail with EIO: off unless loop_dio=1 */
	if (cgeti("loop_dio", 0))
		ioctl(lfd, LOOP_SET_DIRECT_IO, 1UL);
	close(ffd);
	/* kept open until the root is unmounted: with LO_FLAGS_AUTOCLEAR the last close of an unmounted loop
	 * device detaches it (seen on the phone: "cannot find valid erofs superblock") */
	if (nloop_fds < (int)(sizeof(loop_fds) / sizeof(loop_fds[0])))
		loop_fds[nloop_fds++] = lfd;
	else
		close(lfd);
	return 0;
fail:
	if (ffd >= 0)
		close(ffd);
	if (lfd >= 0)
		close(lfd);
	return -1;
}

/* ------------------------------------------------------------ data image */

static int data_image(char *path, size_t len)
{
	struct stat st;
	pathf(path, len, opt_data, "userdata.img");
	if (stat(path, &st) == 0 && st.st_size > 0)
		return 0;
	long mb = cgeti("data_size_mb", 32768);
	LOGI("first start: making the guest's data image (%ld MiB, sparse) %s", mb, path);
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0 || ftruncate(fd, (off_t)mb << 20)) {
		LOGE("%s: %s", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	close(fd);
	/* One UI's mke2fs (/system is the phone's in this namespace). encrypt and verity: HarmonyOS' storage
	 * daemon sets fscrypt policies on el2..el4, installd enables fs-verity on native libraries. */
	char *full[] = { "/system/bin/mke2fs", "-q", "-t", "ext4", "-b", "4096", "-L", "userdata", "-O",
			 "encrypt,verity,quota", path, NULL };
	char *plain[] = { "/system/bin/mke2fs", "-q", "-t", "ext4", "-b", "4096", "-L", "userdata", path, NULL };
	if (run(full) == 0 || run(plain) == 0)
		return 0;
	LOGE("mke2fs failed on %s", path);
	unlink(path);
	return -1;
}

/* ---------------------------------------------------------------- /dev */

/* the phone's nodes the guest may see. Never: block devices (One UI's partitions), the watchdog,
 * Android's binder, property and socket nodes. */
static const char *const dev_allow[] = {
	"null", "zero", "full", "random", "urandom", "tty", "kmsg", "ashmem*", "uinput", "uhid", "fuse",
	"kgsl-3d0", "rtc0", "hw_random", "ttyHS*", "btpower", "cpu_dma_latency", "access_token_id",
	"haptics",
	"udmabuf", "input/event*", "input/mice", "dri/card*", "dri/renderD*", "dma_heap/*", "snd/*",
	"net/tun", "video*", "media*", "v4l-subdev*", NULL,
};

static int dev_allowed(const char *rel)
{
	/* /dev/dri is One UI's display (msm_drm). The guest's composer goes through hmos-host (shm), and a CPU
	 * mapping of an msm_drm dumb buffer from the guest panicked the kernel in msm_gem_fault: hidden unless
	 * dev_dri=1 */
	if (!strncmp(rel, "dri/", 4) && !cgeti("dev_dri", 0))
		return 0;
	for (int i = 0; dev_allow[i]; i++)
		if (!fnmatch(dev_allow[i], rel, FNM_PATHNAME))
			return 1;
	return 0;
}

static void dev_copy_dir(const char *host, const char *guest, const char *rel)
{
	char hp[PATH_MAX], gp[PATH_MAX], r[PATH_MAX];
	DIR *d = opendir(host);
	struct dirent *e;
	if (!d)
		return;
	while ((e = readdir(d))) {
		struct stat st;
		if (e->d_name[0] == '.')
			continue;
		snprintf(hp, sizeof(hp), "%s/%s", host, e->d_name);
		snprintf(gp, sizeof(gp), "%s/%s", guest, e->d_name);
		snprintf(r, sizeof(r), "%s%s", rel, e->d_name);
		if (lstat(hp, &st))
			continue;
		if (S_ISDIR(st.st_mode)) {
			if (!strcmp(r, "input") || !strcmp(r, "dri") || !strcmp(r, "dma_heap") || !strcmp(r, "snd") ||
			    !strcmp(r, "net")) {
				mkdir(gp, 0755);
				char sub[PATH_MAX];
				snprintf(sub, sizeof(sub), "%s/", r);
				dev_copy_dir(hp, gp, sub);
			}
		} else if (S_ISCHR(st.st_mode) && dev_allowed(r)) {
			if (mknod(gp, st.st_mode, st.st_rdev) == 0)
				chown(gp, 0, 0); /* HarmonyOS' ueventd.config decides below */
		}
	}
	closedir(d);
}

/* misc devices whose /dev node One UI's ueventd may not have made yet */
static void dev_from_sysfs(const char *name, const char *cls)
{
	char p[256], v[32], gp[PATH_MAX];
	unsigned ma, mi;
	snprintf(p, sizeof(p), "/sys/class/%s/%s/dev", cls, name);
	snprintf(gp, sizeof(gp), "%s/dev/%s", root_dir, name);
	if (access(gp, F_OK) == 0 || read_str(p, v, sizeof(v)) || sscanf(v, "%u:%u", &ma, &mi) != 2)
		return;
	mknod(gp, S_IFCHR | 0600, makedev(ma, mi));
}

static int idlookup(const char *file, const char *name)
{
	if (!*name)
		return -1;
	char *end;
	long v = strtol(name, &end, 10);
	if (!*end)
		return (int)v;
	FILE *f = fopen(file, "re");
	char line[512];
	int id = -1;
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *c1 = strchr(line, ':');
		if (!c1 || (size_t)(c1 - line) != strlen(name) || strncmp(line, name, c1 - line))
			continue;
		char *c2 = strchr(c1 + 1, ':');
		if (c2)
			id = atoi(c2 + 1);
		break;
	}
	fclose(f);
	return id;
}

/* nodes that already have their rule: in HarmonyOS' ueventd the first matching rule wins, system's file
 * before vendor's (GetDeviceNodePermissions). Applying every rule let the vendor's /dev/ashmem 0664 root:3090
 * win over the system's 0666, and render_service could not create ashmem (seen on the phone). */
static char *dev_done[1024];
static int dev_ndone;

static int dev_seen(const char *node)
{
	for (int i = 0; i < dev_ndone; i++)
		if (!strcmp(dev_done[i], node))
			return 1;
	if (dev_ndone < (int)(sizeof(dev_done) / sizeof(dev_done[0])))
		dev_done[dev_ndone++] = strdup(node);
	return 0;
}

/* HarmonyOS' ueventd.config: "/dev/node mode uid gid [...]" lines */
static void dev_apply_perms(const char *cfg)
{
	char path[PATH_MAX], pw[PATH_MAX], gr[PATH_MAX], line[512];
	pathf(path, sizeof(path), root_dir, cfg);
	/* /system/etc, not /etc: in HarmonyOS' root /etc is an absolute link to /system/etc, which from here
	 * would be One UI's (seen on the phone: no rule applied, /dev/urandom 0600, samgr aborted) */
	pathf(pw, sizeof(pw), root_dir, "/system/etc/passwd");
	pathf(gr, sizeof(gr), root_dir, "/system/etc/group");
	FILE *f = fopen(path, "re");
	if (!f)
		return;
	int n = 0;
	while (fgets(line, sizeof(line), f)) {
		char node[256], mode[16], uid[64], gid[64], pat[PATH_MAX];
		/* /dev lines of any section (the patches append theirs at the end of the file) */
		if (sscanf(line, "%255s %15s %63s %63s", node, mode, uid, gid) != 4 || strncmp(node, "/dev/", 5))
			continue;
		pathf(pat, sizeof(pat), root_dir, node);
		glob_t g;
		if (glob(pat, GLOB_NOSORT, NULL, &g) == 0) {
			int u = idlookup(pw, uid), gi = idlookup(gr, gid);
			for (size_t i = 0; i < g.gl_pathc; i++) {
				if (dev_seen(g.gl_pathv[i]))
					continue;
				chmod(g.gl_pathv[i], (mode_t)strtol(mode, NULL, 8));
				chown(g.gl_pathv[i], u, gi);
				n++;
			}
		}
		globfree(&g);
	}
	fclose(f);
	LOGI("/dev: permissions of %d nodes from %s", n, cfg);
}

static int setup_dev(void)
{
	char p[PATH_MAX], q[PATH_MAX];
	pathf(p, sizeof(p), root_dir, "/dev");
	if (mount("tmpfs", p, "tmpfs", MS_NOSUID | MS_NOEXEC, "mode=0755,size=65536k")) {
		LOGE("tmpfs on %s: %s", p, strerror(errno));
		return -1;
	}
	dev_copy_dir("/dev", p, "");
	dev_from_sysfs("access_token_id", "misc");
	dev_from_sysfs("haptics", "misc");
	dev_from_sysfs("uinput", "misc");
	dev_from_sysfs("btpower", "btpower");
	static const char *const dirs[] = { "pts", "shm", "binderfs", "block", "hmos", "unix", "unix/socket" };
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		pathf(q, sizeof(q), p, dirs[i]);
		mkdir(q, 0755);
	}
	pathf(q, sizeof(q), p, "pts");
	mount("devpts", q, "devpts", MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620,gid=5");
	pathf(q, sizeof(q), p, "ptmx");
	symlink("pts/ptmx", q);
	pathf(q, sizeof(q), p, "shm");
	mount("tmpfs", q, "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
	/* a binderfs instance of its own: HarmonyOS' samgr is the context manager there, One UI's
	 * servicemanager keeps /dev/binderfs of the phone */
	pathf(q, sizeof(q), p, "binderfs");
	if (mount("binder", q, "binder", MS_NOSUID | MS_NOEXEC, "stats=global")) {
		LOGE("binderfs: %s", strerror(errno));
		return -1;
	}
	static const char *const binders[] = { "binder", "hwbinder", "vndbinder" };
	for (size_t i = 0; i < 3; i++) {
		char t[PATH_MAX];
		snprintf(t, sizeof(t), "binderfs/%s", binders[i]);
		pathf(q, sizeof(q), p, binders[i]);
		symlink(t, q);
		snprintf(t, sizeof(t), "%s/binderfs/%s", p, binders[i]);
		chmod(t, 0666);
	}
	/* the bridges' sockets (they outlive a restart of the guest) */
	pathf(q, sizeof(q), p, "hmos");
	mount(sock_dir, q, NULL, MS_BIND, NULL);
	/* the data image's loop node, for the fstab's check entry */
	dev_apply_perms("/system/etc/ueventd.config");
	dev_apply_perms("/vendor/etc/ueventd.config");
	dev_apply_perms("/vendor/etc/ueventd_factory.config");
	return 0;
}

/* ---------------------------------------------------------------- /sys */

/* sysfs is read-only for the guest (no governors, no /sys/power, no hotplug: those are One UI's) except
 * for these files, each a writable bind of itself */
/* HarmonyOS' services check each other with libselinux (samgr: security_check_context, then
 * selinux_check_access, for every GetSystemAbility and AddSystemAbility). Without a selinuxfs those checks
 * fail; with One UI's, One UI's policy answers and knows none of HarmonyOS' types (seen on the phone:
 * "GetSaWrap SA:5100 selinux denied", render_service never got its composer). So the guest gets a
 * selinuxfs of its own, permissive and without classes: a tmpfs that hmos_compat reports as selinuxfs to
 * the guest's statfs() (libselinux only takes a folder whose f_type is SELINUX_MAGIC). Every check then
 * ends in "unknown class, deny_unknown 0: allowed", as on a device whose policy is not loaded yet.
 * The kernel's SELinux still applies to every process of the guest, with the session's label. */
static void setup_selinuxfs(void)
{
	char d[PATH_MAX], f[PATH_MAX];
	static const struct { const char *name, *text; mode_t mode; } files[] = {
		{ "enforce", "0", 0644 },	{ "deny_unknown", "0", 0444 }, { "reject_unknown", "0", 0444 },
		{ "mls", "1", 0444 },		{ "policyvers", "33", 0444 },  { "checkreqprot", "0", 0644 },
		{ "context", "", 0666 },	{ "access", "", 0666 },
	};
	if (!cgeti("selinuxfs", 1))
		return;
	pathf(d, sizeof(d), root_dir, "/sys/fs/selinux");
	if (mount("hmos-selinuxfs", d, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755,size=64k")) {
		LOGE("selinuxfs: %s", strerror(errno));
		return;
	}
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(f, sizeof(f), "%s/%s", d, files[i].name);
		int fd = open(f, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, files[i].mode);
		if (fd >= 0) {
			write(fd, files[i].text, strlen(files[i].text));
			close(fd);
			chmod(f, files[i].mode);
		}
	}
	struct stat st;
	char v[32];
	snprintf(v, sizeof(v), "%u", stat(d, &st) == 0 ? (unsigned)st.st_dev : 0u);
	if (write_str("/sys/module/" KMOD_NAME "/parameters/selinuxfs_dev", v))
		LOGE("selinuxfs: hmos_compat does not know selinuxfs_dev (an older module): the guest's checks fail");
	else
		LOGI("selinuxfs: the guest's own, permissive, no policy (dev %s)", v);
}

/*
 * The writable /sys nodes (sys_rw) belong to One UI's users (backlight: system 0664): HarmonyOS' services
 * that write them run as their own uids (composer_host for the backlight), so for the session they are
 * 0666; the modes are put back at the end.
 */
#define SYS_PERMS_MAX 32
static struct { char path[160]; mode_t mode; } sys_perms[SYS_PERMS_MAX];
static int sys_perms_n;

static void sys_open_perms(void)
{
	char list[1024];
	snprintf(list, sizeof(list), "%s",
		 cget("sys_rw", "/sys/class/backlight/*/brightness /sys/class/sec/tsp*/enabled "
				"/sys/class/leds/vibrator/* /sys/class/camera/flash/rear_flash"));
	for (char *tok = strtok(list, " "); tok; tok = strtok(NULL, " ")) {
		glob_t g;
		if (glob(tok, GLOB_NOSORT, NULL, &g))
			continue;
		for (size_t i = 0; i < g.gl_pathc && sys_perms_n < SYS_PERMS_MAX; i++) {
			struct stat st;
			if (stat(g.gl_pathv[i], &st) || !S_ISREG(st.st_mode) || (st.st_mode & 0222) == 0 ||
			    (st.st_mode & 0666) == 0666)
				continue;
			if (chmod(g.gl_pathv[i], 0666) == 0) {
				snprintf(sys_perms[sys_perms_n].path, sizeof(sys_perms[0].path), "%s", g.gl_pathv[i]);
				sys_perms[sys_perms_n++].mode = st.st_mode & 07777;
			}
		}
		globfree(&g);
	}
	if (sys_perms_n)
		LOGI("/sys: %d writable nodes opened to HarmonyOS' services for the session", sys_perms_n);
}

/* the phone's Bluetooth address for the guest's vendor library (Samsung keeps it in efs, ro.bt.bdaddr_path): without it the
 * controller would keep the NVM's placeholder */
static void bt_address(void)
{
	char a[32], p[PATH_MAX];
	const char *src = cget("bt_addr_file", "/mnt/vendor/efs/bluetooth/bt_addr");
	if (read_str(src, a, sizeof(a)) || strlen(a) < 17)
		return;
	pathf(p, sizeof(p), sock_dir, "bt_addr");
	if (write_str(p, a) == 0) {
		chmod(p, 0644);
		LOGI("bluetooth: the phone's address is the guest's (%s)", src);
	}
}

static void sys_restore_perms(void)
{
	for (int i = 0; i < sys_perms_n; i++)
		chmod(sys_perms[i].path, sys_perms[i].mode);
	sys_perms_n = 0;
}

static void setup_sys(void)
{
	char p[PATH_MAX];
	pathf(p, sizeof(p), root_dir, "/sys");
	if (mount("sysfs", p, "sysfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) {
		LOGE("sysfs: %s", strerror(errno));
		return;
	}
	char list[1024];
	snprintf(list, sizeof(list), "%s",
		 cget("sys_rw", "/sys/class/backlight/*/brightness /sys/class/sec/tsp*/enabled "
				"/sys/class/leds/vibrator/* /sys/class/camera/flash/rear_flash"));
	int n = 0;
	for (char *tok = strtok(list, " "); tok; tok = strtok(NULL, " ")) {
		char pat[PATH_MAX];
		glob_t g;
		pathf(pat, sizeof(pat), root_dir, tok);
		if (glob(pat, GLOB_NOSORT, NULL, &g) == 0)
			for (size_t i = 0; i < g.gl_pathc; i++)
				if (mount(g.gl_pathv[i], g.gl_pathv[i], NULL, MS_BIND, NULL) == 0)
					n++;
		globfree(&g);
	}
	setup_selinuxfs();
	if (mount(NULL, p, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL))
		LOGE("read-only /sys: %s", strerror(errno));
	LOGI("/sys: read-only, %d writable nodes", n);
}

/* ------------------------------------------------------------------ root */

static const struct { const char *img, *mnt; int required; } parts[] = {
	{ "system.img", "/", 1 },          { "vendor.img", "/vendor", 1 },  { "sys_prod.img", "/sys_prod", 0 },
	{ "chip_prod.img", "/chip_prod", 0 }, { "cust.img", "/cust", 0 },  { "patch.img", "/patch_hw", 0 },
	{ "version.img", "/version", 0 },  { "preload.img", "/preload", 0 },
};

static void teardown_root(void)
{
	char p[PATH_MAX];
	pathf(p, sizeof(p), root_dir, "/data");
	int fd = open(p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) {
		syncfs(fd);
		close(fd);
	}
	if (umount2(root_dir, MNT_DETACH) == 0)
		LOGI("guest root unmounted");
	loop_release();
}

/* the guest's frame: the panel mode the display helper reports (display_setup) */
static uint32_t fw = 1440, fh = 3120, fhz = 120;

/* every number of s scaled by f (dpi, cutout area, cutout path) */
static void scale_numbers(const char *s, char *out, size_t n, double f)
{
	size_t o = 0;
	while (*s && o + 16 < n) {
		if (*s >= '0' && *s <= '9') {
			char *end;
			double v = strtod(s, &end);
			o += snprintf(out + o, n - o, "%ld", (long)(v * f + 0.5));
			s = end;
		} else {
			out[o++] = *s++;
		}
	}
	out[o] = 0;
}

/* patch 12 writes the window manager's display config for the panel's native 1440x3120. One UI can run the
 * panel at another resolution (FHD+ 1080x2340 by default on the S24 Ultra), and the guest's frame is the
 * mode the helper reports: dpi and cutout are scaled to its width, so the guest keeps the same layout in vp
 * (keyboard, status bar around the punch hole). geometry_width: the width patch 12 wrote for. */
static void display_geometry(void)
{
	static const char *const rel = "/vendor/etc/hmos/display_manager_config.xml";
	static const char *const dst = "/sys_prod/etc/window/resources/display_manager_config.xml";
	char src[PATH_MAX], out[PATH_MAX], mnt[PATH_MAX], in[16384], res[20480];
	long base = cgeti("geometry_width", 1440);
	pathf(src, sizeof(src), root_dir, rel);
	pathf(mnt, sizeof(mnt), root_dir, dst);
	if (!fw || fw == (unsigned)base || base <= 0 || access(mnt, F_OK))
		return;
	FILE *f = fopen(src, "re");
	if (!f)
		return;
	size_t len = fread(in, 1, sizeof(in) - 1, f);
	fclose(f);
	in[len] = 0;
	double k = (double)fw / (double)base;
	static const char *const tags[] = { "dpi", "cutoutArea", "defaultDisplayCutoutPath" };
	size_t o = 0;
	const char *s = in;
	while (*s && o + 1 < sizeof(res)) {
		int done = 0;
		for (size_t t = 0; t < 3 && !done; t++) {
			char open[64], close[64];
			snprintf(open, sizeof(open), "<%s>", tags[t]);
			snprintf(close, sizeof(close), "</%s>", tags[t]);
			size_t ol = strlen(open);
			const char *e;
			if (strncmp(s, open, ol) || !(e = strstr(s + ol, close)))
				continue;
			char val[1024], scaled[1024];
			snprintf(val, sizeof(val), "%.*s", (int)(e - s - ol), s + ol);
			scale_numbers(val, scaled, sizeof(scaled), k);
			o += snprintf(res + o, sizeof(res) - o, "%s%s%s", open, scaled, close);
			s = e + strlen(close);
			done = 1;
		}
		if (!done)
			res[o++] = *s++;
	}
	res[o < sizeof(res) ? o : sizeof(res) - 1] = 0;
	pathf(out, sizeof(out), opt_session, "display_manager_config.xml");
	if (write_str(out, res) || mount(out, mnt, NULL, MS_BIND, NULL)) {
		LOGE("display geometry for %u px: %s", fw, strerror(errno));
		return;
	}
	mount(NULL, mnt, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	LOGI("display geometry: patch 12's config scaled from %ld to %u px wide", base, fw);
}

/*
 * configfs is global: the guest's /config would be One UI's, and HarmonyOS' USB jobs
 * (init.usb.configfs.cfg, run when sys.usb.config changes, hdc at boot) write
 * /config/usb_gadget/g1/UDC none and replace the gadget's functions: One UI's adb went away in the middle
 * of a session. The guest gets a tmpfs /config with an empty gadget tree instead, and the line of
 * storage_daemon.cfg that mounts configfs is taken out (a copy bound over it). Its other users, hmdfs
 * and sharefs, are HarmonyOS kernel modules the phone does not have.
 */
static void guest_config(void)
{
	char p[PATH_MAX], cfg[PATH_MAX], out[PATH_MAX], in[8192], res[8192];
	if (!cgeti("own_configfs", 1))
		return;
	pathf(p, sizeof(p), root_dir, "/config");
	if (access(p, F_OK) || mount("hmos-config", p, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755")) {
		LOGE("tmpfs on /config: %s", strerror(errno));
		return;
	}
	static const char *const dirs[] = { "usb_gadget", "usb_gadget/g1", "usb_gadget/g1/functions",
					    "usb_gadget/g1/configs", "usb_gadget/g1/configs/b.1",
					    "usb_gadget/g1/configs/b.1/strings", "usb_gadget/g1/configs/b.1/strings/0x409",
					    "usb_gadget/g1/strings", "usb_gadget/g1/strings/0x409", "hmdfs", "sharefs" };
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		char d[PATH_MAX];
		snprintf(d, sizeof(d), "%s/%s", p, dirs[i]);
		mkdir(d, 0770);
	}
	snprintf(out, sizeof(out), "%s/usb_gadget/g1/UDC", p);
	write_str(out, "none\n");
	pathf(cfg, sizeof(cfg), root_dir, "/system/etc/init/storage_daemon.cfg");
	FILE *f = fopen(cfg, "re");
	if (!f)
		return;
	size_t len = fread(in, 1, sizeof(in) - 1, f);
	fclose(f);
	in[len] = 0;
	size_t o = 0;
	int cut = 0;
	for (char *line = in, *nl; *line && o < sizeof(res) - 1; line = nl) {
		nl = strchr(line, '\n');
		nl = nl ? nl + 1 : line + strlen(line);
		if (strstr(line, "\"mount configfs ")) {
			cut++;
			continue;
		}
		size_t l = (size_t)(nl - line);
		if (o + l >= sizeof(res))
			l = sizeof(res) - 1 - o;
		memcpy(res + o, line, l);
		o += l;
	}
	res[o] = 0;
	if (!cut)
		return;
	pathf(out, sizeof(out), opt_session, "storage_daemon.cfg");
	if (write_str(out, res) || mount(out, cfg, NULL, MS_BIND, NULL)) {
		LOGE("storage_daemon.cfg without configfs: %s", strerror(errno));
		return;
	}
	mount(NULL, cfg, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	LOGI("/config: the guest's own tmpfs (One UI's USB gadget and adb stay untouched)");
}

static int setup_root(void)
{
	char img[PATH_MAX], dev[PATH_MAX], mnt[PATH_MAX];
	mkdirs(root_dir, 0700);
	umount2(root_dir, MNT_DETACH); /* a root left by a killed session */
	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		pathf(img, sizeof(img), opt_image, parts[i].img);
		if (access(img, R_OK)) {
			if (parts[i].required) {
				LOGE("the image set has no %s", parts[i].img);
				return -1;
			}
			continue;
		}
		pathf(mnt, sizeof(mnt), root_dir, parts[i].mnt);
		if (i && access(mnt, F_OK)) {
			LOGI("%s: no mount point %s in system.img, not mounted", parts[i].img, parts[i].mnt);
			continue;
		}
		if (loop_attach(img, 1, dev, sizeof(dev)) ||
		    mount(dev, mnt, "erofs", MS_RDONLY | MS_NODEV, NULL)) {
			LOGE("mounting %s on %s: %s", parts[i].img, parts[i].mnt, strerror(errno));
			return -1;
		}
		LOGD("%s -> %s (%s)", parts[i].img, parts[i].mnt, dev);
	}
	if (data_image(img, sizeof(img)) || loop_attach(img, 0, dev, sizeof(dev))) {
		LOGE("no data image");
		return -1;
	}
	pathf(mnt, sizeof(mnt), root_dir, "/data");
	if (mount(dev, mnt, "ext4", MS_NOATIME | MS_NOSUID | MS_NODEV, "discard")) {
		LOGE("mounting the data image: %s", strerror(errno));
		return -1;
	}
	/* /mnt is a tmpfs on HarmonyOS, mounted by init's first stage, which the session does not run.
	 * Without it /mnt is system.img's empty read-only directory: appspawn cannot make /mnt/sandbox
	 * (EROFS) and no app starts, SceneBoard included */
	pathf(mnt, sizeof(mnt), root_dir, "/mnt");
	if (mount("tmpfs", mnt, "tmpfs", MS_NOSUID, "mode=0755")) {
		LOGE("tmpfs on /mnt: %s", strerror(errno));
		return -1;
	}
	/* the rest of init's MountBasicFs (OpenHarmony startup_init, services/init/standard/device.c): a shared
	 * tmpfs on /mnt/data and a tmpfs on /storage. storage_daemon's PrepareStartUser makes
	 * /mnt/data/<user>/... and /storage/media/<user> with a plain mkdir: without them unlocking with a
	 * PIN fails after the PIN matched (accountmgr "Failed to activate user key"), and the lock screen
	 * says the PIN is wrong */
	char mp[PATH_MAX];
	if (mount(NULL, mnt, NULL, MS_SLAVE, NULL))
		LOGE("/mnt slave: %s", strerror(errno));
	pathf(mp, sizeof(mp), root_dir, "/mnt/data");
	if (mkdir(mp, 0755) && errno != EEXIST)
		LOGE("mkdir %s: %s", mp, strerror(errno));
	else if (mount("tmpfs", mp, "tmpfs", MS_NOSUID, "mode=0755") || mount(NULL, mp, NULL, MS_SHARED, NULL))
		LOGE("tmpfs on /mnt/data: %s", strerror(errno));
	pathf(mp, sizeof(mp), root_dir, "/storage");
	if (mount("tmpfs", mp, "tmpfs", MS_NOEXEC | MS_NODEV | MS_NOSUID, "mode=0755"))
		LOGE("tmpfs on /storage: %s", strerror(errno));
	/* parts of the phone's own /vendor the guest reads (Bluetooth firmware, ...): "phone:guest" pairs,
	 * read-only binds onto mount points the patches made in the guest's vendor.img. A source that starts
	 * with '@' is a path in the guest's own root ("@/vendor/etc/hmos/x:/sys_prod/etc/x"): a patched copy
	 * of a file that init reads before its post-fs binds (the default parameters, ...) */
	char binds[2048];
	snprintf(binds, sizeof(binds), "%s", cget("host_binds", ""));
	for (char *tok = strtok(binds, " "); tok; tok = strtok(NULL, " ")) {
		char *colon = strchr(tok, ':');
		char src[PATH_MAX];
		if (!colon)
			continue;
		*colon = 0;
		if (tok[0] == '@')
			pathf(src, sizeof(src), root_dir, tok + 1);
		else
			snprintf(src, sizeof(src), "%s", tok);
		pathf(mnt, sizeof(mnt), root_dir, colon + 1);
		if (access(src, F_OK) || access(mnt, F_OK)) {
			LOGD("bind %s -> %s: not on this phone or not in the images", tok, colon + 1);
			continue;
		}
		if (mount(src, mnt, NULL, MS_BIND | MS_REC, NULL) == 0)
			mount(NULL, mnt, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
		else
			LOGE("bind %s -> %s: %s", tok, colon + 1, strerror(errno));
	}
	display_geometry();
	guest_config();
	if (setup_dev())
		return -1;
	/* the data loop's node at a fixed name for fstab.e3q's check entry */
	pathf(mnt, sizeof(mnt), root_dir, "/dev/block/userdata");
	struct stat st;
	if (stat(dev, &st) == 0)
		mknod(mnt, S_IFBLK | 0600, st.st_rdev);
	LOGI("guest root ready: %s", root_dir);
	return 0;
}

/* ------------------------------------------------------------ the guest */

static pid_t guest_pid = -1;
static int guest_netns = -1;

static int guest_main(int sync_fd)
{
	char c;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	setsid(); /* a session of its own: kill(0) from the guest reaches only the guest */
	if (read(sync_fd, &c, 1) != 1 || c != 'g')
		_exit(2);
	close(sync_fd);
	/* a mount namespace of its own whose root is HarmonyOS' root, not a chroot: HarmonyOS' init saves its
	 * mount namespace and setns()es back into it (mksandbox), and setns() resets the root to the
	 * namespace's root, which in the session's namespace is One UI's (seen on the phone: init then could
	 * not find /system/bin/sa_main). The guest's processes are killed by hmos_compat when hmos-host ends. */
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		fprintf(stderr, "guest mount namespace: %s\n", strerror(errno));
		_exit(2);
	}
	/* sysfs is mounted here, in the guest's network namespace: /sys/class/net shows its interfaces */
	setup_sys();
	if (chdir(root_dir) || syscall(SYS_pivot_root, ".", ".") || umount2(".", MNT_DETACH) || chdir("/")) {
		fprintf(stderr, "pivot_root %s: %s\n", root_dir, strerror(errno));
		_exit(2);
	}
	mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);
	/* /proc/sys and the sysrq trigger are the phone's: the guest may read, not write. /proc/sys/net is the
	 * exception with a network namespace of its own: those files are the namespace's (the phone-wide ones
	 * are not shown there), and netsys sets accept_ra, forwarding... on them (EROFS left IPv6 half set up) */
	mount("/proc/sys", "/proc/sys", NULL, MS_BIND | MS_REC, NULL);
	if (strcmp(cget("netns", "own"), "host") != 0)
		mount("/proc/sys/net", "/proc/sys/net", NULL, MS_BIND, NULL);
	mount(NULL, "/proc/sys", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
	mount("/dev/null", "/proc/sysrq-trigger", NULL, MS_BIND, NULL);
	/* Samsung's /proc/cmdline is 0440 root:radio: HarmonyOS' services that are not root could not read it
	 * (seen on the phone: "ReadPort /proc/cmdline Permission denied"). A copy for everyone, with the guest's
	 * line (this task is already the guest's init, hmos_compat answers it). */
	{
		char line[4096];
		ssize_t len = -1;
		int in = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
		if (in >= 0) {
			len = read(in, line, sizeof(line));
			close(in);
		}
		int out = len > 0 ? open("/dev/hmos/cmdline", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0444) : -1;
		if (out >= 0) {
			write(out, line, len);
			close(out);
			chmod("/dev/hmos/cmdline", 0444);
			mount("/dev/hmos/cmdline", "/proc/cmdline", NULL, MS_BIND, NULL);
		}
	}
	sethostname("localhost", 9);
	struct ifreq ifr;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s >= 0) {
		memset(&ifr, 0, sizeof(ifr));
		strcpy(ifr.ifr_name, "lo");
		if (ioctl(s, SIOCGIFFLAGS, &ifr) == 0) {
			ifr.ifr_flags |= IFF_UP;
			ioctl(s, SIOCSIFFLAGS, &ifr);
		}
		close(s);
	}
	char up[32];
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	snprintf(up, sizeof(up), "%lld", (long long)now.tv_sec * 1000000 + now.tv_nsec / 1000);
	char initv[256];
	snprintf(initv, sizeof(initv), "%s", cget("init", "/bin/init --second-stage"));
	char *argv[8] = { 0 };
	int argc = 0;
	for (char *t = strtok(initv, " "); t && argc < 6; t = strtok(NULL, " "))
		argv[argc++] = t;
	argv[argc++] = up;
	char *envp[] = { "PATH=/bin:/system/bin:/vendor/bin", "HOME=/", "TERM=linux",
			 "LD_PRELOAD=/dev/hmos/libhmos_pid1.so", NULL };
	sigset_t none;
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	execve(argv[0], argv, envp);
	if (!strcmp(argv[0], "/bin/init"))
		execve("/system/bin/init", argv, envp);
	fprintf(stderr, "exec %s: %s\n", argv[0], strerror(errno));
	_exit(2);
}

/* ------------------------------------------------------ wlan0 -> guest */

static int nl_send_recv(int fd, struct nlmsghdr *h, char *reply, size_t len)
{
	if (send(fd, h, h->nlmsg_len, 0) < 0)
		return -errno;
	ssize_t n = recv(fd, reply, len, 0);
	if (n < (ssize_t)sizeof(struct nlmsghdr))
		return -EIO;
	struct nlmsghdr *r = (struct nlmsghdr *)reply;
	if (r->nlmsg_type == NLMSG_ERROR)
		return ((struct nlmsgerr *)NLMSG_DATA(r))->error;
	return (int)n;
}

static void nla_put(struct nlmsghdr *h, uint16_t type, const void *data, uint16_t len)
{
	struct nlattr *a = (struct nlattr *)((char *)h + NLMSG_ALIGN(h->nlmsg_len));
	a->nla_type = type;
	a->nla_len = NLA_HDRLEN + len;
	memcpy((char *)a + NLA_HDRLEN, data, len);
	h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + NLA_ALIGN(a->nla_len);
}

static int wifi_to_guest(pid_t pid)
{
	char v[32], path[128];
	const char *ifn = cget("wifi_if", "wlan0");
	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211/index", ifn);
	for (int i = 0; i < 50 && read_str(path, v, sizeof(v)); i++)
		usleep(100000);
	if (read_str(path, v, sizeof(v))) {
		LOGI("wifi: no %s (Wi-Fi off in One UI at the switch?): the guest has no Wi-Fi", ifn);
		return -1;
	}
	uint32_t phy = (uint32_t)atoi(v), upid = (uint32_t)pid;
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0)
		return -1;
	char buf[1024], reply[4096];
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	memset(buf, 0, sizeof(buf));
	h->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	h->nlmsg_type = GENL_ID_CTRL;
	h->nlmsg_flags = NLM_F_REQUEST;
	((struct genlmsghdr *)NLMSG_DATA(h))->cmd = CTRL_CMD_GETFAMILY;
	nla_put(h, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	int n = nl_send_recv(fd, h, reply, sizeof(reply));
	int family = -1;
	if (n > 0) {
		struct nlmsghdr *r = (struct nlmsghdr *)reply;
		struct nlattr *a = (struct nlattr *)((char *)NLMSG_DATA(r) + GENL_HDRLEN);
		int rem = r->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
		while (rem >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= rem) {
			if (a->nla_type == CTRL_ATTR_FAMILY_ID)
				family = *(uint16_t *)((char *)a + NLA_HDRLEN);
			rem -= NLA_ALIGN(a->nla_len);
			a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len));
		}
	}
	if (family < 0) {
		close(fd);
		LOGE("wifi: no nl80211 family");
		return -1;
	}
	memset(buf, 0, sizeof(buf));
	h->nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	h->nlmsg_type = (uint16_t)family;
	h->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	((struct genlmsghdr *)NLMSG_DATA(h))->cmd = NL80211_CMD_SET_WIPHY_NETNS;
	nla_put(h, NL80211_ATTR_WIPHY, &phy, 4);
	nla_put(h, NL80211_ATTR_PID, &upid, 4);
	n = nl_send_recv(fd, h, reply, sizeof(reply));
	close(fd);
	if (n < 0) {
		LOGE("wifi: moving phy%u (%s) into the guest failed: %s", phy, ifn, strerror(-n));
		return -1;
	}
	LOGI("wifi: phy%u (%s) is the guest's until the session ends", phy, ifn);
	return 0;
}

/* -------------------------------------------------------- QRTR broker */

/* AF_QIPCRTR only works in the phone's first network namespace: the sensor VDI asks for its sockets here */
static int sock_listen(const char *name, int type)
{
	char p[PATH_MAX];
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	pathf(p, sizeof(p), sock_dir, name);
	unlink(p);
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", p);
	int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
	if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 8)) {
		LOGE("socket %s: %s", p, strerror(errno));
		if (fd >= 0)
			close(fd);
		return -1;
	}
	chmod(p, 0666);
	return fd;
}

static int send_fd(int sock, const void *msg, size_t len, int fd)
{
	char ctl[CMSG_SPACE(sizeof(int))];
	struct iovec iov = { (void *)msg, len };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	if (fd >= 0) {
		memset(ctl, 0, sizeof(ctl));
		m.msg_control = ctl;
		m.msg_controllen = sizeof(ctl);
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		c->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(c), &fd, sizeof(int));
	}
	return sendmsg(sock, &m, MSG_NOSIGNAL) < 0 ? -1 : 0;
}

static void *qrtr_broker(void *arg)
{
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		char req[16] = { 0 };
		if (recv(c, req, sizeof(req) - 1, 0) > 0 && !strncmp(req, "qrtr", 4)) {
			int q = socket(AF_QIPCRTR_, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			send_fd(c, q >= 0 ? "ok" : "no", 2, q);
			if (q >= 0)
				close(q);
		}
		close(c);
	}
	return NULL;
}

/* ------------------------------------------------------ hdc over TCP */

/* hdcd listens in the guest's network namespace; adb forward reaches only the phone's: relay
 * 127.0.0.1:<port> of the phone to 127.0.0.1:<port> of the guest */
static int hdc_port;

static void *hdc_pipe(void *arg)
{
	int *fds = arg;
	char buf[16384];
	ssize_t n;
	while ((n = read(fds[0], buf, sizeof(buf))) > 0)
		if (write(fds[1], buf, n) != n)
			break;
	shutdown(fds[1], SHUT_WR);
	shutdown(fds[0], SHUT_RD);
	free(fds);
	return NULL;
}

static void *hdc_relay(void *arg)
{
	(void)arg;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(hdc_port),
				 .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) || listen(lfd, 4)) {
		LOGE("hdc relay on 127.0.0.1:%d: %s", hdc_port, strerror(errno));
		return NULL;
	}
	LOGI("hdc: adb forward tcp:%d tcp:%d, then hdc tconn 127.0.0.1:%d", hdc_port, hdc_port, hdc_port);
	for (;;) {
		int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0)
			continue;
		int self = open("/proc/self/ns/net", O_RDONLY | O_CLOEXEC), g = -1;
		/* a socket keeps the namespace it was made in */
		if (guest_netns >= 0 && setns(guest_netns, CLONE_NEWNET) == 0) {
			g = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			setns(self, CLONE_NEWNET);
		}
		close(self);
		if (g < 0 || connect(g, (struct sockaddr *)&a, sizeof(a))) {
			close(c);
			if (g >= 0)
				close(g);
			continue;
		}
		pthread_t t;
		int *f1 = malloc(2 * sizeof(int)), *f2 = malloc(2 * sizeof(int));
		f1[0] = c, f1[1] = g, f2[0] = g, f2[1] = c;
		pthread_create(&t, NULL, hdc_pipe, f1);
		pthread_detach(t);
		pthread_create(&t, NULL, hdc_pipe, f2);
		pthread_detach(t);
	}
	return NULL;
}

/* ------------------------------------------------------------ display */

static int disp_listen = -1, helper_fd = -1, comp_listen = -1, comp_fd = -1, frame_fd = -1;
static int ready_done;

static int recv_panel(int fd, int timeout_ms)
{
	struct pollfd p = { fd, POLLIN, 0 };
	struct xhd_message m;
	if (poll(&p, 1, timeout_ms) != 1 || recv(fd, &m, sizeof(m), 0) != sizeof(m) ||
	    memcmp(m.magic, XHD_MAGIC_PANEL, 4) || !m.a || !m.b || m.a > XHD_MAX_SIDE || m.b > XHD_MAX_SIDE)
		return -1;
	fw = m.a, fh = m.b, fhz = m.c ? m.c : 60;
	return 0;
}

static void send_hello(int fd)
{
	struct xhd_message h = { .a = fw, .b = fh, .c = fw * 4, .d = XHD_FORMAT_BGRX };
	memcpy(h.magic, XHD_MAGIC_HELLO, 4);
	if (send_fd(fd, &h, sizeof(h), frame_fd))
		LOGE("display: hello failed: %s", strerror(errno));
}

/* The helper's hello, then how it presents. Through the layer's window (Surface::lock) it gets two CPU-cached
 * buffers: each lock waits about three vsyncs for the other one and cleans the CPU caches over 10 MB, so frames
 * reached the panel at 31-37 a second (lock 25 ms; 2026-12-05). display-present=ahb (the default) asks a helper of
 * 2026-11-25 or later for its write-only buffers instead; "window" keeps the old way. */
static void send_helper_hello(int fd)
{
	send_hello(fd);
	const char *present = cget("display-present", "ahb");
	struct xhd_message o = { .a = strcmp(present, "window") ? XHD_OPTION_PRESENT_AHB : 0 };
	memcpy(o.magic, XHD_MAGIC_OPTIONS, 4);
	if (send(fd, &o, sizeof(o), MSG_NOSIGNAL) != (ssize_t)sizeof(o))
		LOGE("display: options failed: %s", strerror(errno));
	else
		LOGI("display: helper asked to present through %s", o.a ? "write-only buffers" : "its window");
}

static void display_setup(void)
{
	char p[PATH_MAX];
	pathf(p, sizeof(p), opt_session, "display.sock");
	unlink(p);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", p);
	disp_listen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (bind(disp_listen, (struct sockaddr *)&a, sizeof(a)) || listen(disp_listen, 2))
		LOGE("display: %s: %s", p, strerror(errno));
	long cw = cgeti("width", 0), ch = cgeti("height", 0), chz = cgeti("hz", 0);
	if (cw && ch && chz) {
		fw = cw, fh = ch, fhz = chz;
		LOGI("display: the mode is the configured one, %ux%u at %u Hz", fw, fh, fhz);
	} else {
		struct pollfd pf = { disp_listen, POLLIN, 0 };
		if (poll(&pf, 1, 10000) == 1 && (helper_fd = accept4(disp_listen, NULL, NULL, SOCK_CLOEXEC)) >= 0 &&
		    recv_panel(helper_fd, 8000) == 0) {
			LOGI("display: the display helper reports the panel at %ux%u, %u Hz", fw, fh, fhz);
		} else {
			LOGI("display: no panel report from a helper: %ux%u at %u Hz assumed", fw, fh, fhz);
		}
	}
	frame_fd = (int)syscall(SYS_memfd_create, "hmos-frame", 1u /* MFD_CLOEXEC */);
	if (frame_fd < 0 || ftruncate(frame_fd, (off_t)fw * fh * 4)) {
		LOGE("display: memfd: %s", strerror(errno));
		return;
	}
	if (helper_fd >= 0)
		send_helper_hello(helper_fd);
	comp_listen = sock_listen("display.sock", SOCK_SEQPACKET);
	LOGI("display: shm, guest frame %ux%u at %u Hz", fw, fh, fhz);
}

static void mark_ready(const char *why)
{
	char p[PATH_MAX];
	if (ready_done)
		return;
	ready_done = 1;
	pathf(p, sizeof(p), opt_session, "ready");
	write_str(p, why);
	LOGI("guest ready: first frame (%s)", why);
}

static void display_event(int fd)
{
	struct xhd_message m;
	if (fd == disp_listen) {
		int c = accept4(disp_listen, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0)
			return;
		if (helper_fd >= 0)
			close(helper_fd);
		helper_fd = c;
		if (recv_panel(c, 8000) == 0)
			LOGI("display: helper connected, panel %ux%u (the guest frame stays %ux%u)", fw, fh, fw, fh);
		send_helper_hello(c);
		return;
	}
	if (fd == comp_listen) {
		int c = accept4(comp_listen, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0)
			return;
		if (comp_fd >= 0)
			close(comp_fd);
		comp_fd = c;
		send_hello(c);
		LOGI("display: the guest's composer connected");
		return;
	}
	ssize_t n = recv(fd, &m, sizeof(m), MSG_DONTWAIT);
	if (n <= 0) {
		close(fd);
		if (fd == helper_fd)
			helper_fd = -1, LOGI("display: helper left");
		if (fd == comp_fd)
			comp_fd = -1, LOGI("display: composer left");
		return;
	}
	if (fd == comp_fd && n == sizeof(m) && !memcmp(m.magic, XHD_MAGIC_FLUSH, 4)) {
		if (helper_fd >= 0)
			send(helper_fd, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT);
		mark_ready("composer");
	}
}

/* --------------------------------------------------------------- bridges */

static pid_t audio_pid = -1;
static pid_t camera_pid = -1;
static pid_t nfc_pid = -1;
static pid_t fp_pid = -1;

/* HarmonyOS' init and services log to /dev/kmsg ("[pid=N][Init][INFO]..."); One UI's vendor half floods the
 * ring buffer, so their lines are copied from the start into this log as "guest" lines (the fork's framing) */
static void *guest_kmsg(void *arg)
{
	(void)arg;
	int fd = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return NULL;
	lseek(fd, 0, SEEK_END);
	char rec[2048];
	for (;;) {
		ssize_t n = read(fd, rec, sizeof(rec) - 1);
		if (n < 0) {
			if (errno == EPIPE || errno == EINTR)
				continue;
			break;
		}
		rec[n] = 0;
		char *msg = strchr(rec, ';');
		if (!msg)
			continue;
		msg++;
		msg[strcspn(msg, "\n")] = 0;
		/* also the guest's own drivers (RIL, Bluetooth, sensors, OOBE), which write to kmsg too: the ring
		 * buffer is gone a few minutes after the session, and their hilog lines are not persisted */
		int ours = !strncmp(msg, "sweet-ril: ", 11) || !strncmp(msg, "hmos-bt: ", 9) ||
			   !strncmp(msg, "hmos-sensors: ", 14) || !strncmp(msg, "hmos-oobedone", 13) ||
			   !strncmp(msg, "hmos-nfc: ", 10) || !strncmp(msg, "hmos-fp: ", 9) ||
			   !strncmp(msg, "hmos-camera: ", 13);
		if (!ours && (!strstr(msg, "[pid=") || strstr(msg, "Kickdog")))
			continue;
		hlog('G', "%s", msg);
	}
	close(fd);
	return NULL;
}

static void start_audio_bridge(void)
{
	char bin[PATH_MAX], sock[PATH_MAX];
	pathf(bin, sizeof(bin), opt_runtime, "bin/hmos-audio");
	if (access(bin, X_OK)) {
		LOGI("audio: no hmos-audio in the runtime: the guest has no sound");
		return;
	}
	pathf(sock, sizeof(sock), sock_dir, "audio.sock");
	audio_pid = fork();
	if (audio_pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		char *argv[] = { bin, "--socket", sock, NULL };
		execv(bin, argv);
		_exit(127);
	}
	LOGI("audio: hmos-audio started (pid %d, AAudio through One UI's audioserver)", (int)audio_pid);
}

static void start_sock_bridge(const char *bin_rel, const char *sock_name, pid_t *out_pid, const char *desc)
{
	char bin[PATH_MAX], sock[PATH_MAX];
	pathf(bin, sizeof(bin), opt_runtime, bin_rel);
	if (access(bin, X_OK)) {
		LOGI("%s: no %s in the runtime", desc, bin_rel);
		return;
	}
	pathf(sock, sizeof(sock), sock_dir, sock_name);
	pid_t p = fork();
	if (p == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		char *argv[] = { bin, "--socket", sock, NULL };
		execv(bin, argv);
		_exit(127);
	}
	*out_pid = p;
	LOGI("%s: started (pid %d, socket %s)", desc, (int)p, sock_name);
}

static void stop_bridge_pid(pid_t *pid_p)
{
	if (*pid_p <= 0)
		return;
	kill(*pid_p, SIGTERM);
	int i;
	for (i = 0; i < 10 && waitpid(*pid_p, NULL, WNOHANG) == 0; i++)
		usleep(100000);
	if (i == 10) {
		kill(*pid_p, SIGKILL);
		waitpid(*pid_p, NULL, 0);
	}
	*pid_p = -1;
}

/* The cameras: hmos-camera is a client of Samsung's camera provider HAL (as One UI's cameraserver is) and
 * serves HarmonyOS' camera VDI (patch 47) on /dev/hmos/camera.sock. */
static void start_camera_bridge(void)
{
	char bin[PATH_MAX], sock[PATH_MAX];
	if (!cgeti("camera", 1))
		return;
	pathf(bin, sizeof(bin), opt_runtime, "bin/hmos-camera");
	if (access(bin, X_OK)) {
		LOGI("camera: no hmos-camera in the runtime: the guest has no camera");
		return;
	}
	pathf(sock, sizeof(sock), sock_dir, "camera.sock");
	camera_pid = fork();
	if (camera_pid == 0) {
		prctl(PR_SET_PDEATHSIG, SIGTERM);
		char *argv[] = { bin, "--socket", sock, NULL };
		execv(bin, argv);
		_exit(127);
	}
	LOGI("camera: hmos-camera started (pid %d, Samsung's camera provider HAL)", (int)camera_pid);
}

/*
 * Android apps in HarmonyOS windows (patch 61, "anbridge"): DroiTong's fusion backend in the guest asks here,
 * over /dev/hmos/anbridge_up.sock, to bring One UI's framework up headless with the VirtualDisplay agent, or
 * down again. The scripts ship in the guest's /vendor/etc/anbridge; they get that directory and the sockets'
 * directory as arguments. One request per connection, a line "UP" or "DOWN"; the answer is "OK" or
 * "ERR <exit status>". The script runs in a grandchild whose status comes back through a pipe: the main loop
 * reaps every child of ours with waitpid(-1).
 */
static int anbridge_run(const char *script)
{
	char dir[PATH_MAX], sh[PATH_MAX], log[PATH_MAX];
	pathf(dir, sizeof(dir), root_dir, "/vendor/etc/anbridge");
	pathf(sh, sizeof(sh), dir, script);
	pathf(log, sizeof(log), opt_session, "anbridge.log");
	if (access(sh, R_OK)) {
		LOGE("anbridge: no %s in the guest", sh);
		return 127;
	}
	int pf[2];
	if (pipe2(pf, O_CLOEXEC))
		return 126;
	pid_t p = fork();
	if (p == 0) {
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL); /* ours has SIGCHLD blocked for the signalfd */
		pid_t q = fork();
		if (q == 0) {
			int nul = open("/dev/null", O_RDONLY | O_CLOEXEC);
			int lf = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
			if (nul >= 0)
				dup2(nul, 0);
			if (lf >= 0) {
				dup2(lf, 1);
				dup2(lf, 2);
			}
			char *argv[] = { "/system/bin/sh", sh, dir, sock_dir, NULL };
			char *envp[] = { "PATH=/system/bin:/system/xbin:/vendor/bin", "HOME=/data/local/tmp", NULL };
			execve(argv[0], argv, envp);
			_exit(127);
		}
		int st = 0, rc = 127;
		if (q > 0 && waitpid(q, &st, 0) == q)
			rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
		if (write(pf[1], &rc, sizeof(rc)) != sizeof(rc))
			_exit(1);
		_exit(0);
	}
	close(pf[1]);
	int rc = 126;
	struct pollfd pp = { pf[0], POLLIN, 0 };
	if (p > 0 && poll(&pp, 1, 180000) > 0 && read(pf[0], &rc, sizeof(rc)) != sizeof(rc))
		rc = 126;
	close(pf[0]);
	return rc;
}

static void *anbridge_broker(void *arg)
{
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		char req[16] = { 0 }, ans[32];
		if (recv(c, req, sizeof(req) - 1, 0) > 0) {
			int up = !strncmp(req, "UP", 2), down = !strncmp(req, "DOWN", 4);
			if (up || down) {
				LOGI("anbridge: %s requested by the guest", up ? "up" : "down");
				int rc = anbridge_run(up ? "anbridge_up.sh" : "anbridge_down.sh");
				LOGI("anbridge: %s %s (status %d)", up ? "up" : "down", rc ? "failed" : "done", rc);
				snprintf(ans, sizeof(ans), rc ? "ERR %d\n" : "OK\n", rc);
			} else {
				snprintf(ans, sizeof(ans), "ERR bad request\n");
			}
			if (send(c, ans, strlen(ans), MSG_NOSIGNAL) < 0)
				LOGD("anbridge: answer: %s", strerror(errno));
		}
		close(c);
	}
	return NULL;
}

/* One UI's cameraserver, the provider's other client: with One UI's system_server gone (every session mode) it
 * loops on servicemanager for "activity" once the provider calls it back (a torch status change at every open),
 * and Samsung's HAL then never returns from the sensor open (2026-12-06: configure_streams stuck in VndHAL->open,
 * the bridge's thread with it, HarmonyOS' camera_host killed by its watchdog). The Android takeover's stops already
 * include it; a hosted session stops it here and writes it to the stage's control/base/stopped, from which
 * OneOS's stop loop keeps it stopped and the return (oneios_return.sh) starts it again before One UI. */
static void stop_host_cameraserver(void)
{
	char stopped[PATH_MAX], line[128];
	if (!cgeti("camera", 1) || !cgeti("stop-cameraserver", 1))
		return;
	snprintf(stopped, sizeof(stopped), "%s", opt_session);
	char *slash = strrchr(stopped, '/');
	if (!slash || slash == stopped) {
		LOGE("camera: no stage folder above %s: One UI's cameraserver left running", opt_session);
		return;
	}
	snprintf(slash, sizeof(stopped) - (size_t)(slash - stopped), "/control/base/stopped");
	int listed = 0;
	FILE *f = fopen(stopped, "r");
	if (f) {
		while (fgets(line, sizeof(line), f))
			if (!strcmp(line, "cameraserver\n") || !strcmp(line, "cameraserver"))
				listed = 1;
		fclose(f);
	}
	if (!listed) {
		/* recorded before the stop, so that the return starts it again even if this process dies next */
		f = fopen(stopped, "a");
		if (!f || fputs("cameraserver\n", f) < 0 || fclose(f)) {
			LOGE("camera: %s not written (%s): One UI's cameraserver left running", stopped, strerror(errno));
			return;
		}
	}
	char *argv[] = { "/system/bin/setprop", "ctl.stop", "cameraserver", NULL };
	if (run(argv) == 0)
		LOGI("camera: One UI's cameraserver stopped for the session (its HAL callbacks block without system_server; "
		     "the return starts it again)");
}

static void stop_host_supplicant(void)
{
	/* the guest's own wpa_supplicant drives wlan0; One UI's is started again by its framework on demand */
	if (!cgeti("wifi", 1))
		return;
	char *argv[] = { "/system/bin/setprop", "ctl.stop", "wpa_supplicant", NULL };
	if (run(argv) == 0)
		LOGI("wifi: One UI's wpa_supplicant stopped for the session");
}

/*
 * Mobile data for the guest (cell_bridge=1). The modem's IPA rmnet interfaces stay in One UI's network
 * namespace, so HarmonyOS' RIL cannot bring up a PDN of its own (patch 42). If One UI's cellular link is
 * up, the guest gets it through a veth pair: hmcell0 (10.199.0.1) here, rmnet_data0 (10.199.0.2) in the
 * guest, NAT (MASQUERADE) and a policy rule into the routing table of One UI's cellular interface. The
 * guest's RIL answers HarmonyOS' data call with the link described in /dev/hmos/cell. Everything is
 * undone at the end of the session (the guest's end goes away with its namespace).
 */
#define CELL_IF "hmcell0"
#define CELL_PREF_TO "17990"
#define CELL_PREF_IIF "17991"
static int cell_on;
#define CELL_TABLE "1999"
/* -------------------------------------------------------------- input boost */
/*
 * One UI's framework, which asks the CPU governor for a boost at each touch, is stopped in a session, and
 * HarmonyOS' own boosts go to Kirin kernel interfaces this kernel does not have: a tap ran on whatever
 * frequency the governor had left, which felt like input lag. For BOOST_MS after each touch or pen event the
 * threads that answer it (render_service, which draws every app's UI, composer_host, SceneBoard and the
 * app in the foreground) get a minimum utilization clamp, which the governor turns into frequency. Nothing
 * realtime, nothing grabbed: the input devices are only read. input_boost=0 in hmos.conf turns it off,
 * another value is the clamp (1-1024).
 */
#define BOOST_MS 300
#define BOOST_MAX_PIDS 32

struct sched_attr_u {
	uint32_t size, sched_policy;
	uint64_t sched_flags;
	int32_t sched_nice;
	uint32_t sched_priority;
	uint64_t sched_runtime, sched_deadline, sched_period;
	uint32_t sched_util_min, sched_util_max;
};
#define SCHED_FLAG_KEEP_POLICY_ 0x08
#define SCHED_FLAG_KEEP_PARAMS_ 0x10
#define SCHED_FLAG_UTIL_CLAMP_MIN_ 0x20

static int boost_level;
static pid_t boost_pids[BOOST_MAX_PIDS];
static int boost_npids;

static void boost_tasks(pid_t pid, unsigned v)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/task", pid);
	DIR *d = opendir(path);
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d))) {
		pid_t tid = (pid_t)atoi(e->d_name);
		if (tid <= 0)
			continue;
		struct sched_attr_u a = { .size = sizeof(a),
			.sched_flags = SCHED_FLAG_KEEP_POLICY_ | SCHED_FLAG_KEEP_PARAMS_ | SCHED_FLAG_UTIL_CLAMP_MIN_,
			.sched_util_min = v };
		syscall(SYS_sched_setattr, tid, &a, 0);
	}
	closedir(d);
}

static ino_t ns_ino(pid_t pid, const char *ns)
{
	char path[64];
	struct stat st;
	snprintf(path, sizeof(path), "/proc/%d/ns/%s", pid, ns);
	return stat(path, &st) == 0 ? st.st_ino : 0;
}

/* the guest's processes that answer a touch: by name, plus whatever HarmonyOS put in its top-app group */
static void boost_scan(void)
{
	pid_t g = guest_pid;
	ino_t uts = g > 0 ? ns_ino(g, "uts") : 0;
	boost_npids = 0;
	if (!uts)
		return;
	DIR *d = opendir("/proc");
	if (!d)
		return;
	struct dirent *e;
	while ((e = readdir(d)) && boost_npids < BOOST_MAX_PIDS) {
		pid_t pid = (pid_t)atoi(e->d_name);
		if (pid <= 0 || ns_ino(pid, "uts") != uts)
			continue;
		char path[64], buf[512];
		snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
		if (fd >= 0)
			close(fd);
		if (n <= 0)
			continue;
		buf[n] = 0;
		const char *base = strrchr(buf, '/') ? strrchr(buf, '/') + 1 : buf;
		int want = !strcmp(base, "render_service") || !strcmp(base, "composer_host") ||
			   !strcmp(buf, "com.ohos.sceneboard");
		if (!want) {
			snprintf(path, sizeof(path), "/proc/%d/cgroup", pid);
			fd = open(path, O_RDONLY | O_CLOEXEC);
			n = fd >= 0 ? read(fd, buf, sizeof(buf) - 1) : -1;
			if (fd >= 0)
				close(fd);
			if (n > 0) {
				buf[n] = 0;
				want = strstr(buf, "/top-app") != NULL;
			}
		}
		if (want)
			boost_pids[boost_npids++] = pid;
	}
	closedir(d);
}

static void boost_set(int on)
{
	for (int i = 0; i < boost_npids; i++)
		boost_tasks(boost_pids[i], on ? (unsigned)boost_level : 0);
}

static void *input_boost(void *arg)
{
	(void)arg;
	struct pollfd pf[16];
	int n = 0;
	glob_t g;
	if (glob("/dev/input/event*", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc && n < 16; i++) {
			int fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
				continue;
			unsigned long abs[(ABS_MAX + 1) / (8 * sizeof(long)) + 1] = {0};
			char name[64] = "";
			ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
			/* touchscreens (multi-touch) and pens (absolute X): not keys, not sensors */
			if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0 ||
			    !((abs[ABS_MT_POSITION_X / (8 * sizeof(long))] >> (ABS_MT_POSITION_X % (8 * sizeof(long)))) & 1 ||
			      ((abs[ABS_X / (8 * sizeof(long))] >> (ABS_X % (8 * sizeof(long)))) & 1 &&
			       (abs[ABS_PRESSURE / (8 * sizeof(long))] >> (ABS_PRESSURE % (8 * sizeof(long)))) & 1))) {
				close(fd);
				continue;
			}
			LOGI("input boost: watching %s (%s)", g.gl_pathv[i], name);
			pf[n++] = (struct pollfd){ fd, POLLIN, 0 };
		}
		globfree(&g);
	}
	if (!n)
		return NULL;
	int boosted = 0;
	time_t scanned = 0;
	for (;;) {
		int r = poll(pf, (nfds_t)n, boosted ? BOOST_MS : 5000);
		if (r < 0 && errno != EINTR)
			break;
		if (r > 0) {
			struct input_event ev[64];
			for (int i = 0; i < n; i++)
				if (pf[i].revents & POLLIN)
					while (read(pf[i].fd, ev, sizeof(ev)) > 0)
						;
			if (!boosted) {
				time_t now = time(NULL);
				if (now - scanned >= 3) {
					boost_scan();
					scanned = now;
				}
				boost_set(1);
				boosted = 1;
			}
		} else if (r == 0 && boosted) {
			boost_set(0);
			boosted = 0;
		}
	}
	return NULL;
}

/* ---------------------------------------------------------------- app network
 *
 * One UI's netd keeps its eBPF socket filter on the root cgroup, so it judges the guest's sockets too. Android 15's
 * background chain (BACKGROUND_MATCH, bit 12 of the uid rules word, key 0 of netd's configuration map) lets an app
 * uid send only once system_server has allowlisted it, and system_server is stopped in a session: every HarmonyOS
 * app (uid 20xxxxxx) got EPERM from sendto, AppGallery and Huawei's services saw no network (2026-12-05). The bit
 * is cleared for the session; One UI's system_server sets the chain again when it starts on the way back.
 * netd_background=1 in hmos.conf leaves it alone.
 */
#define NETD_CONFIG_MAP "/sys/fs/bpf/netd_shared/map_netd_configuration_map"
#define NETD_BACKGROUND_MATCH (1u << 12)

static long sys_bpf(int cmd, union bpf_attr *a)
{
	return syscall(__NR_bpf, cmd, a, sizeof(*a));
}

static void app_network_open(void)
{
	if (cgeti("netd_background", 0))
		return;
	union bpf_attr a;
	memset(&a, 0, sizeof(a));
	a.pathname = (uint64_t)(uintptr_t)NETD_CONFIG_MAP;
	int fd = (int)sys_bpf(BPF_OBJ_GET, &a);
	if (fd < 0) {
		LOGI("app network: %s: %s", NETD_CONFIG_MAP, strerror(errno));
		return;
	}
	uint32_t key = 0, old = 0, v;
	memset(&a, 0, sizeof(a));
	a.map_fd = (uint32_t)fd;
	a.key = (uint64_t)(uintptr_t)&key;
	a.value = (uint64_t)(uintptr_t)&old;
	if (sys_bpf(BPF_MAP_LOOKUP_ELEM, &a) < 0) {
		LOGI("app network: reading netd's uid rules: %s", strerror(errno));
		close(fd);
		return;
	}
	if (!(old & NETD_BACKGROUND_MATCH)) {
		LOGI("app network: netd's background chain is off (rules 0x%x)", old);
		close(fd);
		return;
	}
	v = old & ~NETD_BACKGROUND_MATCH;
	memset(&a, 0, sizeof(a));
	a.map_fd = (uint32_t)fd;
	a.key = (uint64_t)(uintptr_t)&key;
	a.value = (uint64_t)(uintptr_t)&v;
	a.flags = BPF_ANY;
	if (sys_bpf(BPF_MAP_UPDATE_ELEM, &a) < 0)
		LOGI("app network: clearing netd's background chain: %s", strerror(errno));
	else
		LOGI("app network: netd's background chain off for the session (rules 0x%x -> 0x%x)", old, v);
	close(fd);
}

/*
 * The panel's refresh rate. With system_server stopped nobody sets SurfaceFlinger's mode policy, and with no
 * frame rate vote from the display helper's layer it keeps the LTPO panel at its lowest rate (24 Hz on the
 * S24 Ultra, read 2026-12-05): HarmonyOS composed 120 frames a second and the screen showed 24. The mode at
 * the helper's resolution and panel_hz= (120; 0 leaves SurfaceFlinger alone) is forced with SurfaceFlinger's
 * debug transaction 1035 (setActiveModeFromBackdoor); system_server sets its own policy again after the session.
 */
static void panel_rate_open(void)
{
	long hz = cgeti("panel_hz", 120);
	if (hz <= 0 || access("/system/bin/dumpsys", X_OK) || access("/system/bin/service", X_OK))
		return;
	char script[768];
	snprintf(script, sizeof(script),
		 "m=$(/system/bin/timeout 5 /system/bin/dumpsys SurfaceFlinger 2>/dev/null | "
		 "/system/bin/grep -o -E '\\{id=[0-9]+, hwcId=[0-9]+, resolution=%ux%u, vsyncRate=%ld\\.00 Hz' | "
		 "/system/bin/head -1 | /system/bin/sed -e 's/^{id=\\([0-9]*\\),.*/\\1/'); "
		 "[ -n \"$m\" ] || exit 3; "
		 "/system/bin/timeout 5 /system/bin/service call SurfaceFlinger 1035 i32 $m >/dev/null || exit 4; "
		 "exit 0",
		 fw, fh, hz);
	char *const argv[] = { "/system/bin/sh", "-c", script, NULL };
	int r = run(argv);
	if (r == 0)
		LOGI("display: SurfaceFlinger set to the panel's %ux%u at %ld Hz mode", fw, fh, hz);
	else
		LOGI("display: SurfaceFlinger mode not set (%s, status %d): the panel may stay at its lowest rate",
		     r == 3 ? "no such mode" : "call failed", r);
}

static void input_boost_start(void)
{
	boost_level = (int)cgeti("input_boost", 512);
	if (boost_level <= 0)
		return;
	if (boost_level > 1024)
		boost_level = 1024;
	pthread_t t;
	if (pthread_create(&t, NULL, input_boost, NULL) == 0)
		pthread_detach(t);
}

static char cell_hw_if[IFNAMSIZ];
static int cell_pdn_up;
static char cell_rpf_saved[8];
static char cell_fwd_saved[8];
static char cell_uplink[IFNAMSIZ];
static ino_t cell_ns_ino;

static int runf(const char *fmt, ...)
{
	char line[512], *argv[32];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	int n = 0;
	for (char *t = strtok(line, " "); t && n < 31; t = strtok(NULL, " "))
		argv[n++] = t;
	argv[n] = NULL;
	return n ? run(argv) : -1;
}

/* stdout of a command, at most len-1 bytes, killed after timeout_s */
static int run_out(char *const argv[], char *buf, size_t len, int timeout_s)
{
	int pp[2];
	if (pipe2(pp, O_CLOEXEC))
		return -1;
	pid_t p = fork();
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 0);
		dup2(nul, 2);
		dup2(pp[1], 1);
		alarm((unsigned)timeout_s);
		execv(argv[0], argv);
		_exit(127);
	}
	close(pp[1]);
	size_t got = 0;
	if (p > 0) {
		struct pollfd pf = { pp[0], POLLIN, 0 };
		while (got + 1 < len && poll(&pf, 1, timeout_s * 1000) > 0) {
			ssize_t r = read(pp[0], buf + got, len - 1 - got);
			if (r <= 0)
				break;
			got += (size_t)r;
		}
		kill(p, SIGKILL);
		waitpid(p, NULL, 0);
	}
	close(pp[0]);
	buf[got] = 0;
	return p > 0 ? (int)got : -1;
}

static int if_ipv4(const char *ifn, struct in_addr *a)
{
	struct ifreq ifr = { 0 };
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifn);
	int ok = ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) && ioctl(fd, SIOCGIFADDR, &ifr) == 0;
	close(fd);
	if (!ok)
		return -1;
	*a = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr;
	return 0;
}

/* One UI's cellular interface with IPv4 and a default route in its table (netd: table = 1000 + ifindex
 * of the interface, the clat one "v4-X" routes in X's) */
static int cell_find_uplink(char *ifn, size_t len, int *table)
{
	DIR *d = opendir("/sys/class/net");
	if (!d)
		return -1;
	struct dirent *e;
	int found = -1;
	while (found < 0 && (e = readdir(d))) {
		const char *n = e->d_name;
		const char *base = strncmp(n, "v4-", 3) == 0 ? n + 3 : n;
		if (strncmp(base, "rmnet_data", 10) && strncmp(base, "rmnet", 5))
			continue;
		if (strcmp(base, "rmnet_ipa0") == 0)
			continue;
		struct in_addr a;
		if (if_ipv4(n, &a))
			continue;
		unsigned idx = if_nametoindex(base);
		if (!idx)
			continue;
		char tbl[16], out[2048];
		snprintf(tbl, sizeof(tbl), "%u", 1000 + idx);
		char *argv[] = { "/system/bin/ip", "-4", "route", "show", "table", tbl, NULL };
		if (run_out(argv, out, sizeof(out), 3) <= 0 || !strstr(out, "default"))
			continue;
		snprintf(ifn, len, "%s", n);
		*table = (int)(1000 + idx);
		found = 0;
	}
	closedir(d);
	return found;
}

/* the DNS servers One UI's resolver has (netd's dnsresolver, no system_server needed) */
static void cell_dns(char *d1, char *d2, size_t len)
{
	const char *conf = cget("cell_dns", "");
	if (*conf) {
		char tmp[128];
		snprintf(tmp, sizeof(tmp), "%s", conf);
		char *b = strchr(tmp, ',');
		if (b)
			*b++ = 0;
		snprintf(d1, len, "%s", tmp);
		snprintf(d2, len, "%s", b ? b : tmp);
		return;
	}
	static char out[65536];
	char *argv[] = { "/system/bin/dumpsys", "dnsresolver", NULL };
	*d1 = *d2 = 0;
	if (run_out(argv, out, sizeof(out), 5) > 0) {
		for (char *p = out; *p && !*d2; p++) {
			unsigned a, b, c, dd;
			int used = 0;
			if ((p == out || (!(p[-1] >= '0' && p[-1] <= '9') && p[-1] != '.')) &&
			    sscanf(p, "%3u.%3u.%3u.%3u%n", &a, &b, &c, &dd, &used) == 4 && a && a < 224 && a != 127 &&
			    !(a == 192 && b == 168) && !(a == 10 && b == 199) && b < 256 && c < 256 && dd < 256 &&
			    !(p[used] >= '0' && p[used] <= '9') && p[used] != '.') {
				char ip[20];
				snprintf(ip, sizeof(ip), "%u.%u.%u.%u", a, b, c, dd);
				if (!*d1)
					snprintf(d1, len, "%s", ip);
				else if (strcmp(d1, ip))
					snprintf(d2, len, "%s", ip);
				p += used - 1;
			}
		}
	}
	if (!*d1) {
		LOGI("cell: no DNS server from One UI's resolver: 1.1.1.1 and 8.8.8.8 (cell_dns= in hmos.conf)");
		snprintf(d1, len, "1.1.1.1");
		snprintf(d2, len, "8.8.8.8");
	} else if (!*d2) {
		snprintf(d2, len, "%s", d1);
	}
}

static void cell_write(const char *line)
{
	char p[PATH_MAX];
	pathf(p, sizeof(p), sock_dir, "cell");
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd >= 0) {
		if (write(fd, line, strlen(line)) < 0)
			LOGE("cell: writing %s: %s", p, strerror(errno));
		close(fd);
		chmod(p, 0644);
	}
}

/* the guest's end of the pair: renamed and brought up inside its namespace */
static int cell_guest_end(void)
{
	pid_t p = fork();
	if (p == 0) {
		if (setns(guest_netns, CLONE_NEWNET))
			_exit(1);
		char *a[] = { "/system/bin/ip", "link", "set", "hmcellg", "name", "rmnet_data0", NULL };
		char *b[] = { "/system/bin/ip", "link", "set", "rmnet_data0", "up", NULL };
		_exit(run(a) || run(b));
	}
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) < 0)
		return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void cell_update(void)
{
	struct stat ns;
	if (guest_netns < 0 || fstat(guest_netns, &ns))
		return;
	if (ns.st_ino != cell_ns_ino) {
		/* a new guest namespace (first start or a restart in place): a new pair */
		runf("/system/bin/ip link del " CELL_IF);
		if (runf("/system/bin/ip link add " CELL_IF " type veth peer name hmcellg") ||
		    runf("/system/bin/ip link set hmcellg netns %d", (int)guest_pid) || cell_guest_end() ||
		    runf("/system/bin/ip addr add 10.199.0.1/30 dev " CELL_IF) ||
		    runf("/system/bin/ip link set " CELL_IF " up")) {
			LOGE("cell: the veth pair to the guest could not be set up: no mobile data in HarmonyOS");
			runf("/system/bin/ip link del " CELL_IF);
			cell_ns_ino = ns.st_ino;
			cell_write("");
			return;
		}
		cell_ns_ino = ns.st_ino;
		cell_uplink[0] = 0;
		cell_write("");
	}
	if (cell_hw_if[0])
		return; /* the guest's own PDN (cell_request) */
	char up[IFNAMSIZ] = "";
	int table = 0;
	static int first = 1;
	cell_find_uplink(up, sizeof(up), &table);
	if (!strcmp(up, cell_uplink) && !(first && !*up))
		return;
	first = 0;
	runf("/system/bin/ip rule del pref " CELL_PREF_IIF);
	if (!*up) {
		LOGI("cell: One UI has no mobile data (no rmnet interface with IPv4 and a default route): "
		     "none in HarmonyOS until it comes");
		cell_uplink[0] = 0;
		cell_write("");
		return;
	}
	if (runf("/system/bin/ip rule add pref " CELL_PREF_IIF " iif " CELL_IF " lookup %d", table)) {
		LOGE("cell: policy rule into table %d failed", table);
		return;
	}
	char d1[64], d2[64], line[256];
	cell_dns(d1, d2, sizeof(d1));
	snprintf(line, sizeof(line), "rmnet_data0 10.199.0.2/30 10.199.0.1 %s %s %ld\n", d1, d2,
		 cgeti("cell_mtu", 1400));
	cell_write(line);
	snprintf(cell_uplink, sizeof(cell_uplink), "%s", up);
	LOGI("cell: HarmonyOS' mobile data goes out through One UI's %s (table %d, DNS %s %s)", up, table, d1, d2);
}

/*
 * The data call of the guest itself. One UI's framework is stopped in a session and its PDNs go with it, so
 * there is usually nothing to share: HarmonyOS' RIL starts a PDN of its own on One UI's modem, on a free
 * rmnet_data mux published here with the IPA endpoint pair (/dev/hmos/cell_hw), and asks over
 * /dev/hmos/cell.sock to put the PDN's address on that interface ("up IF ADDR/PREFIX GW DNS1 DNS2 MTU",
 * "down"). The guest's veth is routed through it (table 1999) with the same NAT. The modem ends the PDN
 * when the RIL's QMI client goes away with the session.
 */

static int cell_hw_probe(unsigned *cons, unsigned *prod, char *ifn, size_t len, int *mux)
{
	struct { uint32_t cmd; union { struct { uint32_t c, p; } ep; uint8_t pad[20]; } u; } ext;
	memset(&ext, 0, sizeof(ext));
	ext.cmd = 0x10; /* RMNET_IOCTL_GET_EP_PAIR */
	struct ifreq ifr = { 0 };
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "rmnet_ipa0");
	ifr.ifr_data = (char *)&ext;
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	int rc = fd >= 0 ? ioctl(fd, 0x89FD /* RMNET_IOCTL_EXTENDED */, &ifr) : -1;
	if (fd >= 0)
		close(fd);
	if (rc)
		return -1;
	*cons = ext.u.ep.c;
	*prod = ext.u.ep.p;
	/* the rmnet_data link with the highest index that is down and has no address: One UI's own calls use
	 * the low ones */
	int nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (nl < 0)
		return -1;
	struct { struct nlmsghdr h; struct ifinfomsg i; } rq;
	memset(&rq, 0, sizeof(rq));
	rq.h.nlmsg_len = sizeof(rq);
	rq.h.nlmsg_type = RTM_GETLINK;
	rq.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	rq.i.ifi_family = AF_UNSPEC;
	send(nl, &rq, sizeof(rq), 0);
	static char buf[65536];
	int best = -1, best_mux = -1;
	char best_name[IFNAMSIZ] = "";
	for (int done = 0; !done;) {
		int n = (int)recv(nl, buf, sizeof(buf), 0);
		if (n <= 0)
			break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) {
				done = 1;
				break;
			}
			struct ifinfomsg *ii = NLMSG_DATA(h);
			char name[IFNAMSIZ] = "";
			int m = -1, l = (int)IFLA_PAYLOAD(h);
			for (struct rtattr *a = IFLA_RTA(ii); RTA_OK(a, l); a = RTA_NEXT(a, l)) {
				if (a->rta_type == IFLA_IFNAME)
					snprintf(name, sizeof(name), "%s", (char *)RTA_DATA(a));
				if (a->rta_type != IFLA_LINKINFO)
					continue;
				int l2 = (int)RTA_PAYLOAD(a);
				for (struct rtattr *b = RTA_DATA(a); RTA_OK(b, l2); b = RTA_NEXT(b, l2)) {
					if (b->rta_type != IFLA_INFO_DATA)
						continue;
					int l3 = (int)RTA_PAYLOAD(b);
					for (struct rtattr *c = RTA_DATA(b); RTA_OK(c, l3); c = RTA_NEXT(c, l3))
						if (c->rta_type == 1 /* IFLA_RMNET_MUX_ID */)
							m = *(uint16_t *)RTA_DATA(c);
				}
			}
			struct in_addr ia;
			if (m <= 0 || strncmp(name, "rmnet_data", 10) || (ii->ifi_flags & IFF_UP) ||
			    if_ipv4(name, &ia) == 0)
				continue;
			int idx = atoi(name + 10);
			if (idx > best) {
				best = idx;
				best_mux = m;
				snprintf(best_name, sizeof(best_name), "%s", name);
			}
		}
	}
	close(nl);
	if (best < 0)
		return -1;
	snprintf(ifn, len, "%s", best_name);
	*mux = best_mux;
	return 0;
}

static int cell_valid(const char *s)
{
	for (; *s; s++)
		if (!strchr("0123456789abcdefABCDEF.:/-", *s))
			return 0;
	return 1;
}

static void cell_pdn_down(void)
{
	if (!cell_pdn_up)
		return;
	cell_pdn_up = 0;
	runf("/system/bin/ip rule del pref " CELL_PREF_IIF);
	runf("/system/bin/ip route flush table " CELL_TABLE);
	runf("/system/bin/ip addr flush dev %s", cell_hw_if);
	runf("/system/bin/ip link set %s down", cell_hw_if);
	if (*cell_rpf_saved) {
		char p[128];
		snprintf(p, sizeof(p), "/proc/sys/net/ipv4/conf/%s/rp_filter", cell_hw_if);
		write_str(p, cell_rpf_saved);
	}
	cell_write("");
	LOGI("cell: the guest's PDN on %s is down", cell_hw_if);
}

static void cell_request(int c)
{
	char line[256] = "", rep[256] = "err bad request\n";
	ssize_t n = read(c, line, sizeof(line) - 1);
	if (n <= 0)
		return;
	line[n] = 0;
	line[strcspn(line, "\r\n")] = 0;
	char ifn[IFNAMSIZ + 1] = "", addr[64], gw[64], d1[64], d2[64];
	int mtu = 0;
	if (sscanf(line, "up %16s %63s %63s %63s %63s %d", ifn, addr, gw, d1, d2, &mtu) == 6 &&
	    !strcmp(ifn, cell_hw_if) && cell_valid(addr) && cell_valid(gw) && cell_valid(d1) && cell_valid(d2) &&
	    strchr(addr, '.') && strchr(addr, '/')) {
		cell_pdn_up = 1;
		char p[128];
		runf("/system/bin/ip addr flush dev %s", ifn);
		snprintf(p, sizeof(p), "/proc/sys/net/ipv4/conf/%s/rp_filter", ifn);
		if (!*cell_rpf_saved)
			read_str(p, cell_rpf_saved, sizeof(cell_rpf_saved));
		write_str(p, "0");
		/* right after the modem's bind the interface sometimes refused the address or route (RTNETLINK:
		 * No such file or directory) and the guest's data call waited for the RIL's next try, 5 s later */
		const char *step = NULL;
		for (int attempt = 0; attempt < 6; attempt++) {
			if (attempt) {
				usleep(250000);
				runf("/system/bin/ip addr flush dev %s", ifn);
			}
			step = runf("/system/bin/ip addr replace %s dev %s", addr, ifn) ? "address" :
			       (mtu > 0 && runf("/system/bin/ip link set %s mtu %d", ifn, mtu)) ? "mtu" :
			       runf("/system/bin/ip link set %s up", ifn) ? "link up" :
			       runf("/system/bin/ip route replace default dev %s table " CELL_TABLE, ifn) ? "route" : NULL;
			if (!step)
				break;
			LOGI("cell: %s: %s failed (try %d)", ifn, step, attempt + 1);
		}
		if (step) {
			LOGE("cell: configuring %s for the guest's PDN failed", ifn);
			cell_pdn_down();
			snprintf(rep, sizeof(rep), "err setup\n");
		} else {
			runf("/system/bin/ip rule del pref " CELL_PREF_IIF);
			runf("/system/bin/ip rule add pref " CELL_PREF_IIF " iif " CELL_IF " lookup " CELL_TABLE);
			if (!strcmp(d1, "-") || !strchr(d1, '.')) {
				char f1[64], f2[64];
				cell_dns(f1, f2, sizeof(f1));
				snprintf(d1, sizeof(d1), "%s", f1);
				snprintf(d2, sizeof(d2), "%s", f2);
			} else if (!strcmp(d2, "-") || !strchr(d2, '.')) {
				snprintf(d2, sizeof(d2), "%s", d1);
			}
			int gm = mtu > 0 && mtu < 1500 ? mtu : 1500;
			char g[200];
			snprintf(g, sizeof(g), "rmnet_data0 10.199.0.2/30 10.199.0.1 %s %s %d\n", d1, d2, gm);
			cell_write(g);
			snprintf(rep, sizeof(rep), "ok %s", g);
			LOGI("cell: the guest's PDN is up on One UI's %s (DNS %s %s, mtu %d)", ifn, d1, d2, mtu);
		}
	} else if (!strcmp(line, "down")) {
		cell_pdn_down();
		snprintf(rep, sizeof(rep), "ok\n");
	}
	if (write(c, rep, strlen(rep)) < 0)
		LOGE("cell: reply: %s", strerror(errno));
}

static void *cell_server(void *arg)
{
	int l = (int)(intptr_t)arg;
	for (;;) {
		int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0)
			continue;
		struct timeval tv = { 10, 0 };
		setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		cell_request(c);
		close(c);
	}
	return NULL;
}

static void cell_start(void)
{
	if (!cgeti("cell_bridge", 1) || guest_netns < 0 || access("/system/bin/ip", X_OK) ||
	    access("/system/bin/iptables", X_OK))
		return;
	read_str("/proc/sys/net/ipv4/ip_forward", cell_fwd_saved, sizeof(cell_fwd_saved));
	write_str("/proc/sys/net/ipv4/ip_forward", "1");
	/* inserted first: One UI's netd chains (tethering, bandwidth, firewall) stay as they are */
	runf("/system/bin/iptables -w -t nat -I POSTROUTING -s 10.199.0.0/30 ! -o " CELL_IF " -j MASQUERADE");
	runf("/system/bin/iptables -w -I FORWARD -i " CELL_IF " -j ACCEPT");
	runf("/system/bin/iptables -w -I FORWARD -o " CELL_IF " -j ACCEPT");
	runf("/system/bin/iptables -w -t mangle -I FORWARD -o " CELL_IF " -p tcp --tcp-flags SYN,RST SYN -j TCPMSS "
	     "--clamp-mss-to-pmtu");
	runf("/system/bin/ip rule add pref " CELL_PREF_TO " to 10.199.0.0/30 lookup main");
	cell_on = 1;
	unsigned cons, prod;
	int mux;
	if (cgeti("cell_own_pdn", 1) && cell_hw_probe(&cons, &prod, cell_hw_if, sizeof(cell_hw_if), &mux) == 0) {
		char p[PATH_MAX], line[96];
		int l = sock_listen("cell.sock", SOCK_STREAM);
		if (l >= 0) {
			pthread_t t;
			pthread_create(&t, NULL, cell_server, (void *)(intptr_t)l);
			pthread_detach(t);
			pathf(p, sizeof(p), sock_dir, "cell_hw");
			snprintf(line, sizeof(line), "%u %u %s %d\n", cons, prod, cell_hw_if, mux);
			write_str(p, line);
			chmod(p, 0644);
			LOGI("cell: the guest's RIL may start a PDN on %s (mux %d, IPA endpoints %u/%u)", cell_hw_if, mux,
			     cons, prod);
		} else {
			cell_hw_if[0] = 0;
		}
	} else {
		cell_hw_if[0] = 0;
	}
	cell_update();
}

static void cell_stop(void)
{
	if (!cell_on)
		return;
	cell_on = 0;
	cell_pdn_down();
	runf("/system/bin/ip rule del pref " CELL_PREF_IIF);
	runf("/system/bin/ip rule del pref " CELL_PREF_TO);
	runf("/system/bin/iptables -w -t nat -D POSTROUTING -s 10.199.0.0/30 ! -o " CELL_IF " -j MASQUERADE");
	runf("/system/bin/iptables -w -D FORWARD -i " CELL_IF " -j ACCEPT");
	runf("/system/bin/iptables -w -D FORWARD -o " CELL_IF " -j ACCEPT");
	runf("/system/bin/iptables -w -t mangle -D FORWARD -o " CELL_IF " -p tcp --tcp-flags SYN,RST SYN -j TCPMSS "
	     "--clamp-mss-to-pmtu");
	runf("/system/bin/ip link del " CELL_IF);
	if (*cell_fwd_saved)
		write_str("/proc/sys/net/ipv4/ip_forward", cell_fwd_saved);
	cell_write("");
	LOGI("cell: bridge removed");
}

/*
 * One UI apps left behind by the framework stop: a daemon that detached from its app (an app_process
 * child of init with an app uid) keeps running without zygote and system_server, often in a busy loop
 * (AliExpress' "channel" took a core in a session). They are One UI's own app_process64 binary (same
 * device and inode as /proc/1/root/system/bin/app_process64), which tells them from the guest's
 * processes; One UI starts its apps again when its framework comes back.
 */
static void kill_orphan_apps(void)
{
	struct stat ap;
	if (!cgeti("kill_orphan_apps", 1) || stat("/proc/1/root/system/bin/app_process64", &ap))
		return;
	DIR *d = opendir("/proc");
	if (!d)
		return;
	struct dirent *e;
	char names[512] = "";
	int n = 0;
	while ((e = readdir(d))) {
		pid_t pid = (pid_t)atoi(e->d_name);
		if (pid <= 1 || pid == getpid())
			continue;
		char p[64], buf[512];
		snprintf(p, sizeof(p), "/proc/%d/status", pid);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		ssize_t r = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (r <= 0)
			continue;
		buf[r] = 0;
		char *pp = strstr(buf, "\nPPid:"), *uu = strstr(buf, "\nUid:");
		if (!pp || !uu || atoi(pp + 6) != 1)
			continue;
		long uid = strtol(uu + 5, NULL, 10) % 100000;
		if (!((uid >= 10000 && uid < 20000) || (uid >= 90000 && uid < 100000)))
			continue;
		struct stat st;
		snprintf(p, sizeof(p), "/proc/%d/exe", pid);
		if (stat(p, &st) || st.st_dev != ap.st_dev || st.st_ino != ap.st_ino)
			continue;
		snprintf(p, sizeof(p), "/proc/%d/cmdline", pid);
		char cmd[64] = "?";
		read_str(p, cmd, sizeof(cmd));
		if (kill(pid, SIGKILL) == 0) {
			size_t l = strlen(names);
			snprintf(names + l, sizeof(names) - l, " %s(%d)", cmd, pid);
			n++;
		}
	}
	closedir(d);
	if (n)
		LOGI("cpu: killed %d One UI app process(es) left without their framework:%s", n, names);
}

/* ------------------------------------------------------------------ main */

static int start_guest(void)
{
	int sp[2];
	if (setup_root())
		return -1;
	/* the boot flag of the previous boot is in the data image: it would mark this one ready at once */
	char flag[PATH_MAX];
	pathf(flag, sizeof(flag), root_dir, "/data/vendor/hmos/boot_completed");
	unlink(flag);
	if (pipe2(sp, O_CLOEXEC))
		return -1;
	/* no CLONE_NEWPID: One UI's kernel has CONFIG_PID_NS off (clone fails with EINVAL) */
	int flags = CLONE_NEWUTS | CLONE_NEWIPC;
	int own_net = strcmp(cget("netns", "own"), "host") != 0;
	if (own_net)
		flags |= CLONE_NEWNET;
	pid_t p = (pid_t)syscall(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0);
	if (p == 0) {
		close(sp[1]);
		_exit(guest_main(sp[0]));
	}
	close(sp[0]);
	if (p < 0) {
		LOGE("clone: %s", strerror(errno));
		close(sp[1]);
		return -1;
	}
	guest_pid = p;
	kmod_register(p);
	if (own_net) {
		char ns[64];
		snprintf(ns, sizeof(ns), "/proc/%d/ns/net", (int)p);
		if (guest_netns >= 0)
			close(guest_netns);
		guest_netns = open(ns, O_RDONLY | O_CLOEXEC);
		if (cgeti("wifi", 1))
			wifi_to_guest(p);
	}
	if (write(sp[1], "g", 1) != 1)
		LOGE("starting the guest: %s", strerror(errno));
	close(sp[1]);
	LOGI("HarmonyOS init started (pid %d, %s)", (int)p, cget("init", "/bin/init --second-stage"));
	return 0;
}

/* every process of the guest, through hmos_compat (they are the guest's init and its descendants) */
static void signal_guests(int sig)
{
	char v[8];
	snprintf(v, sizeof(v), "%d", sig);
	if (write_str("/sys/module/" KMOD_NAME "/parameters/signal_guests", v))
		LOGE("signal %d to the guest: %s", sig, strerror(errno));
}

static void kill_guest(int graceful)
{
	if (guest_pid > 0 && graceful) {
		/* SIGTERM to all of them, up to 5 s for init to end */
		signal_guests(SIGTERM);
		for (int i = 0; i < 50 && waitpid(guest_pid, NULL, WNOHANG) == 0; i++)
			usleep(100000);
	}
	signal_guests(SIGKILL);
	if (guest_pid > 0) {
		kill(guest_pid, SIGKILL);
		waitpid(guest_pid, NULL, 0);
		guest_pid = -1;
	}
	usleep(200000); /* the killed services leave their mounts in the root: let them go before the unmount */
}

static void usage(void)
{
	fprintf(stderr, "hmos-host --session-abi 1 --mode takeover --runtime DIR --image DIR --data DIR "
			"--session DIR [--verbose]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	clock_gettime(CLOCK_MONOTONIC, &t_start);
	setvbuf(stdout, NULL, _IOLBF, 0);
	/* the fork's session runs with umask 077: the guest's nodes, folders and files would be private to
	 * root (seen on the phone: /dev/unix 0700); 022 is what a kernel gives init */
	umask(022);
	const char *e;
	if ((e = getenv("ONEIOS_RUNTIME")))
		opt_runtime = e;
	if ((e = getenv("ONEIOS_IMAGE")))
		opt_image = e;
	if ((e = getenv("ONEIOS_DATA")))
		opt_data = e;
	if ((e = getenv("ONEIOS_SESSION")))
		opt_session = e;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--verbose")) {
			verbose = 1;
			continue;
		}
		if (!strcmp(a, "--check")) {
			check_only = 1;
			verbose = 1;
			continue;
		}
		if (!v)
			usage();
		if (!strcmp(a, "--session-abi")) {
			if (atoi(v) != 1) {
				fprintf(stderr, "session ABI %s not supported (this is ABI 1)\n", v);
				return 2;
			}
		} else if (!strcmp(a, "--mode")) {
			if (strcmp(v, "takeover"))
				usage();
		} else if (!strcmp(a, "--runtime")) {
			opt_runtime = v;
		} else if (!strcmp(a, "--image")) {
			opt_image = v;
		} else if (!strcmp(a, "--data")) {
			opt_data = v;
		} else if (!strcmp(a, "--session")) {
			opt_session = v;
		} else {
			usage();
		}
		i++;
	}
	LOGI("xnuhost: session ABI 1 (hmos-host %s: HarmonyOS on One UI's kernel, Galaxy S24 Ultra)", VERSION);
	char p[PATH_MAX];
	/* the fork's ABI 1 image sets all have format 1: refuse one that is not HarmonyOS (an iOS set) */
	pathf(p, sizeof(p), opt_image, "manifest.json");
	FILE *mf = fopen(p, "re");
	if (mf) {
		char mbuf[4096];
		size_t mn = fread(mbuf, 1, sizeof(mbuf) - 1, mf);
		fclose(mf);
		mbuf[mn] = 0;
		if (!strstr(mbuf, "\"HarmonyOS\"")) {
			LOGE("the image set is not a HarmonyOS one (manifest.json \"os\"): this runtime starts HarmonyOS only");
			LOGI("exit 2");
			return 2;
		}
	}
	pathf(p, sizeof(p), opt_image, "hmos.conf");
	conf_load(p);
	pathf(p, sizeof(p), opt_data, "hmos.conf");
	conf_load(p); /* the owner's overrides survive a new image set */
	verbose |= (int)cgeti("verbose", 0);
	pathf(root_dir, sizeof(root_dir), opt_session, "root");
	pathf(sock_dir, sizeof(sock_dir), opt_session, "sock");
	{
		char src[PATH_MAX], dst[PATH_MAX];
		pathf(src, sizeof(src), opt_runtime, "lib/libhmos_pid1.so");
		pathf(dst, sizeof(dst), sock_dir, "libhmos_pid1.so");
		mkdirs(sock_dir, 0755);
		int in = open(src, O_RDONLY | O_CLOEXEC), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		char b[65536];
		ssize_t n;
		while (in >= 0 && out >= 0 && (n = read(in, b, sizeof(b))) > 0)
			if (write(out, b, n) != n)
				break;
		if (in < 0)
			LOGE("no %s: HarmonyOS' init will refuse to run as pid %d", src, 0);
		if (in >= 0)
			close(in);
		if (out >= 0)
			close(out);
	}
	mkdirs(sock_dir, 0755);
	/* never in One UI's own mount namespace: the switch (or unshare -m) gives us one; make it private so
	 * nothing mounted here shows up in One UI's */
	char mine[64] = "", init_ns[64] = "";
	ssize_t l1 = readlink("/proc/self/ns/mnt", mine, sizeof(mine) - 1);
	ssize_t l2 = readlink("/proc/1/ns/mnt", init_ns, sizeof(init_ns) - 1);
	if (l1 > 0 && l2 > 0 && !strcmp(mine, init_ns)) {
		LOGE("running in One UI's mount namespace: start me through the session (or unshare -m)");
		LOGI("exit 2");
		return 2;
	}
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
		LOGE("making the mount namespace private: %s", strerror(errno));
	/* the loop nodes: /data is nodev on Android, a node made there cannot be opened (seen on the phone,
	 * "Permission denied"): they live on a tmpfs of this namespace */
	pathf(p, sizeof(p), opt_session, "dev");
	mkdirs(p, 0700);
	if (mount("hmos-dev", p, "tmpfs", MS_NOSUID | MS_NOEXEC, "mode=0700,size=64k"))
		LOGE("tmpfs on %s: %s", p, strerror(errno));
	mkdirs(opt_data, 0700);

	sigset_t ss;
	sigemptyset(&ss);
	sigaddset(&ss, SIGTERM);
	sigaddset(&ss, SIGINT);
	sigaddset(&ss, SIGHUP);
	sigaddset(&ss, SIGCHLD);
	sigprocmask(SIG_BLOCK, &ss, NULL);
	int sfd = signalfd(-1, &ss, SFD_CLOEXEC);
	signal(SIGPIPE, SIG_IGN);

	if (kmod_load() && cgeti("require_kmod", 1)) {
		LOGI("stopping: setup (reason kmod, code 2)");
		LOGI("exit 2");
		return 2;
	}
	if (check_only) {
		/* --check: the whole setup of the guest's root, then everything undone; no guest, no display, One UI
		 * keeps running. Run it in a mount namespace of its own (unshare -m). */
		int rc = setup_root();
		if (rc == 0) {
			FILE *mi = fopen("/proc/self/mountinfo", "re");
			char line[1024];
			int n = 0;
			while (mi && fgets(line, sizeof(line), mi))
				if (strstr(line, root_dir)) {
					line[strcspn(line, "\n")] = 0;
					LOGD("mount: %s", line);
					n++;
				}
			if (mi)
				fclose(mi);
			LOGI("check: guest root built, %d mounts", n);
			teardown_root();
		}
		kmod_unload();
		LOGI("check: %s", rc == 0 ? "ok" : "FAILED");
		return rc == 0 ? 0 : 2;
	}
	display_setup();
	start_audio_bridge();
	start_sock_bridge("bin/hmos-nfc", "nfc.sock", &nfc_pid, "nfc");
	start_sock_bridge("bin/hmos-fp", "fp.sock", &fp_pid, "fingerprint");
	stop_host_cameraserver();
	start_camera_bridge();
	stop_host_supplicant();
	int ql = sock_listen("qrtr.sock", SOCK_STREAM);
	if (ql >= 0) {
		pthread_t t;
		pthread_create(&t, NULL, qrtr_broker, (void *)(intptr_t)ql);
		pthread_detach(t);
	}
	if (cgeti("anbridge", 1)) {
		int al = sock_listen("anbridge_up.sock", SOCK_STREAM);
		if (al >= 0) {
			pthread_t t;
			pthread_create(&t, NULL, anbridge_broker, (void *)(intptr_t)al);
			pthread_detach(t);
		}
	}
	{
		pthread_t t;
		pthread_create(&t, NULL, guest_kmsg, NULL);
		pthread_detach(t);
	}
	if (start_guest()) {
		kmod_unload();
		LOGI("stopping: setup (reason root, code 2)");
		LOGI("exit 2");
		return 2;
	}
	hdc_port = (int)cgeti("hdc_tcp", 8710);
	if (hdc_port > 0 && guest_netns >= 0) {
		pthread_t t;
		pthread_create(&t, NULL, hdc_relay, NULL);
		pthread_detach(t);
	}

	cell_start();
	sys_open_perms();
	bt_address();
	input_boost_start();
	app_network_open();
	panel_rate_open();

	int restarts = 0, code = 0;
	const char *why = "signal";
	time_t last_sweep = 0, last_cell = time(NULL);
	for (;;) {
		time_t now = time(NULL);
		if (now - last_sweep >= 60) {
			last_sweep = now;
			kill_orphan_apps();
		}
		if (cell_on && now - last_cell >= 15) {
			last_cell = now;
			cell_update();
		}
		struct pollfd pf[5];
		int n = 0;
		pf[n++] = (struct pollfd){ sfd, POLLIN, 0 };
		if (disp_listen >= 0)
			pf[n++] = (struct pollfd){ disp_listen, POLLIN, 0 };
		if (helper_fd >= 0)
			pf[n++] = (struct pollfd){ helper_fd, POLLIN, 0 };
		if (comp_listen >= 0)
			pf[n++] = (struct pollfd){ comp_listen, POLLIN, 0 };
		if (comp_fd >= 0)
			pf[n++] = (struct pollfd){ comp_fd, POLLIN, 0 };
		if (poll(pf, n, 1000) < 0 && errno != EINTR)
			break;
		for (int i = 1; i < n; i++)
			if (pf[i].revents)
				display_event(pf[i].fd);
		if (!ready_done) {
			/* without a composer frame (no display helper, an older 10-display build): HarmonyOS' boot */
			char flag[PATH_MAX];
			pathf(flag, sizeof(flag), root_dir, "/data/vendor/hmos/boot_completed");
			if (access(flag, F_OK) == 0)
				mark_ready("bootevent.boot.completed");
		}
		if (!(pf[0].revents & POLLIN))
			continue;
		struct signalfd_siginfo si;
		if (read(sfd, &si, sizeof(si)) != sizeof(si))
			continue;
		if (si.ssi_signo != SIGCHLD) {
			LOGI("stopping: signal %u (reason XH_HALT_SIGNAL, code 0)", si.ssi_signo);
			kill_guest(1);
			why = NULL;
			code = 0;
			break;
		}
		int st;
		pid_t w;
		int guest_gone = 0;
		while ((w = waitpid(-1, &st, WNOHANG)) > 0) {
			if (w == audio_pid) {
				LOGE("audio: hmos-audio ended (status 0x%x)", st);
				audio_pid = -1;
			} else if (w == camera_pid) {
				LOGE("camera: hmos-camera ended (status 0x%x)", st);
				camera_pid = -1;
			} else if (w == nfc_pid) {
				LOGE("nfc: hmos-nfc ended (status 0x%x)", st);
				nfc_pid = -1;
			} else if (w == fp_pid) {
				LOGE("fingerprint: hmos-fp ended (status 0x%x)", st);
				fp_pid = -1;
			} else if (w == guest_pid) {
				guest_gone = 1;
				guest_pid = -1;
			}
		}
		if (!guest_gone)
			continue;
		/* reboot(2) from the guest: hmos_compat killed its init and says why (1 restart, 2 power off) */
		char ge[16] = "0";
		read_str("/sys/module/" KMOD_NAME "/parameters/guest_exit", ge, sizeof(ge));
		int asked = atoi(ge);
		signal_guests(SIGKILL); /* the services of the guest outlive its init without a PID namespace */
		usleep(200000);
		if (asked == 1) {
			/* a restart in place */
			if (!ready_done && ++restarts >= MAX_RESTARTS) {
				LOGE("the guest restarted %d times without getting ready", restarts);
				code = 3;
				why = "restarts";
				break;
			}
			LOGI("the guest asked for a restart: starting again");
			teardown_root();
			if (start_guest()) {
				code = 1;
				why = "restart setup";
				break;
			}
			continue;
		}
		if (asked == 2) {
			LOGI("stopping: the guest powered off (reason XH_HALT_POWEROFF, code 0)");
			code = 0;
		} else {
			LOGE("HarmonyOS init ended (status 0x%x)", st);
			LOGI("stopping: init exited (reason XH_HALT_CRASH, code 1)");
			code = 1;
		}
		why = NULL;
		break;
	}
	if (why)
		LOGI("stopping: %s (reason XH_HALT_ERROR, code %d)", why, code);
	kill_guest(0);
	if (audio_pid > 0) {
		/* up to 1 s, then SIGKILL: hmos-audio blocked in AAudio once kept hmos-host past the fork's 20 s,
		 * and the root and the module were left behind (seen on the phone, 2026-12-04) */
		kill(audio_pid, SIGTERM);
		int i;
		for (i = 0; i < 10 && waitpid(audio_pid, NULL, WNOHANG) == 0; i++)
			usleep(100000);
		if (i == 10) {
			kill(audio_pid, SIGKILL);
			waitpid(audio_pid, NULL, 0);
		}
		audio_pid = -1;
	}
	if (camera_pid > 0) {
		/* the same 1 s: a binder call into the camera HAL can block */
		kill(camera_pid, SIGTERM);
		int i;
		for (i = 0; i < 10 && waitpid(camera_pid, NULL, WNOHANG) == 0; i++)
			usleep(100000);
		if (i == 10) {
			kill(camera_pid, SIGKILL);
			waitpid(camera_pid, NULL, 0);
		}
		camera_pid = -1;
	}
	stop_bridge_pid(&nfc_pid);
	stop_bridge_pid(&fp_pid);
	cell_stop();
	sys_restore_perms();
	teardown_root();
	kmod_unload();
	LOGI("exit %d", code);
	return code;
}

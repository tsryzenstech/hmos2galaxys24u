// SPDX-License-Identifier: GPL-2.0
/*
 * hmos_compat: what the HarmonyOS (OpenHarmony 5.x) userspace needs from a Linux kernel, added to One UI's
 * unmodified android14-6.1 kernel of the Galaxy S24 Ultra (SM8650) as a loadable module.
 *
 * On sweet these were kernel patches (hmos2sweet src/kernel/patches 0001-0013). The bootloader of the
 * S24 Ultra stays locked, so the kernel cannot be rebuilt: the same behaviour is attached with kprobes,
 * kretprobes and tracepoints, and only ever for tasks of the guest's PID namespace (ns_pid, written by
 * hmos-host). Everything else on the phone sees the kernel as it was.
 *
 *   access_token_id    /dev/access_token_id (OpenHarmony's driver, tokens kept per task in a hash)
 *   binder             BINDER_FEATURE_SET, BINDER_GET_ACCESS_TOKEN, BINDER_GET_SENDER_INFO, and the sender
 *                      pid of one-way transactions (sweet 0001 and 0009)
 *   hmdfs, sharefs     emulated with tmpfs + bind mounts (sweet 0004/0005)
 *   fs-verity          FS_IOC_ENABLE_VERITY / FS_IOC_ENABLE_CODE_SIGN accepted, FS_VERITY_FL reported
 *                      (sweet 0006/0007)
 *   /proc/cmdline      the guest's own command line (hardware=e3q ohos.boot.*)
 *   vibrator           /sys/class/leds/vibrator (activate, duration, state) on the CS40L26 force-feedback
 *                      device, the interface HarmonyOS' vibrator HAL drove on sweet
 *   guards             the guest cannot load SELinux policy or modules, write One UI's block devices,
 *                      attach BPF programs, enable swap or kexec (One UI's state must survive the session)
 *
 * reboot(2) from the guest needs nothing here: in a PID namespace the kernel turns it into a signal to the
 * namespace's init, which hmos-host reads as "restart" or "power off" (sweet 0012/0013 are not needed).
 *
 * Kernel functions that GKI's symbol list may not export are found through kallsyms. The module must be
 * built against the phone's own kernel source (Samsung's SM-S928B release), see docs/BUILDING.md.
 */
#define pr_fmt(fmt) "hmos_compat: " fmt

#include <linux/version.h>
#include <linux/module.h>
#include <uapi/linux/magic.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/tracepoint.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/fileattr.h>
#include <linux/statfs.h>
#include <linux/utsname.h>
#include <linux/socket.h>
#include <uapi/asm-generic/socket.h>
#include <linux/namei.h>
#include <linux/mount.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/capability.h>
#include <linux/hashtable.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/seq_file.h>
#include <linux/input.h>
#include <linux/leds.h>
#include <linux/workqueue.h>
#include <linux/major.h>
#include <linux/blkdev.h>
#include <linux/bpf.h>
#include <linux/ptrace.h>
#include <linux/reboot.h>
#include <linux/mman.h>
#include <uapi/linux/mount.h>
#include <uapi/linux/android/binder.h>

#define FS_VERITY_FL_ 0x00100000

/* ------------------------------------------------------------ parameters */

static char hmos_cmdline[1024] = "hardware=e3q";
module_param_string(cmdline, hmos_cmdline, sizeof(hmos_cmdline), 0600);
MODULE_PARM_DESC(cmdline, "what the guest reads from /proc/cmdline");

static bool fsverity_stub = true;
module_param(fsverity_stub, bool, 0600);
static bool guards = true;
module_param(guards, bool, 0600);
/* hooks=0: load, resolve and register the device only (a first, harmless test on a new kernel) */
static bool hooks = true;
module_param(hooks, bool, 0400);
static bool vibrator = true;
module_param(vibrator, bool, 0400);
static char vib_input[64] = "sec_vibrator_inputff";
module_param_string(vib_input, vib_input, sizeof(vib_input), 0400);
static int vib_period_ms = 6;	/* 166 Hz, inside CS40L26's sine range (4..10 ms) */
module_param(vib_period_ms, int, 0600);
static int vib_magnitude = 0x7fff;
module_param(vib_magnitude, int, 0600);

/*
 * Who is the guest. Samsung's kernel is built without CONFIG_PID_NS (found on the phone: clone(CLONE_NEWPID)
 * fails with EINVAL), so the guest cannot be a PID namespace. It is a family instead: hmos-host registers
 * the guest's init (ns_pid=<pid>) before it runs anything, and every task it forks, and they fork, is marked
 * too (wake_up_new_task below). in_hmos() is true for exactly those tasks.
 */
static bool guests_active;
static int ns_pid_nr;
static struct pid *guest_init;
static DEFINE_MUTEX(ns_lock);
static pid_t host_tgid;	/* hmos-host: when it dies, the guest goes with it */
static int guest_exit;	/* what the guest asked for with reboot(2): 1 restart, 2 power off (0: nothing) */
module_param(guest_exit, int, 0600);
MODULE_PARM_DESC(guest_exit, "the guest's last reboot(2): 1 restart, 2 power off; hmos-host resets it");
static bool in_hmos(void);

/* ------------------------------------------------------------- kallsyms */

static unsigned long (*kln)(const char *name);

static unsigned long lookup(const char *name)
{
	if (!kln) {
		struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

		if (register_kprobe(&kp) < 0)
			return 0;
		kln = (void *)kp.addr;
		unregister_kprobe(&kp);
	}
	return kln ? kln(name) : 0;
}

static long (*copy_from_user_nofault_p)(void *dst, const void __user *src, size_t size);
static long (*copy_to_user_nofault_p)(void __user *dst, const void *src, size_t size);
static long (*strncpy_from_user_nofault_p)(char *dst, const void __user *src, long count);
/* not exported by Samsung's kernel (found on the phone: "Unknown symbol kern_path") */
static int (*kern_path_p)(const char *name, unsigned int flags, struct path *path);
static void (*path_put_p)(const struct path *path);
static int (*path_mount_p)(const char *dev_name, struct path *path, const char *type_page,
			   unsigned long flags, void *data_page);
static struct dentry *(*kern_path_create_p)(int dfd, const char *pathname, struct path *path,
					     unsigned int lookup_flags);
static void (*done_path_create_p)(struct path *path, struct dentry *dentry);
static int (*vfs_mkdir_p)(struct user_namespace *mnt_userns, struct inode *dir, struct dentry *dentry,
			  umode_t mode);
static void (*for_each_kernel_tracepoint_p)(void (*fct)(struct tracepoint *tp, void *priv), void *priv);
static struct pid *(*find_vpid_p)(int nr);
static int (*send_sig_p)(int sig, struct task_struct *p, int priv);
static struct task_struct *init_task_p;
static struct task_struct *(*pid_task_p)(struct pid *pid, enum pid_type type);
/* exported by the input core but not in GKI's symbol list (KMI): found like the others */
static int (*input_ff_upload_p)(struct input_dev *dev, struct ff_effect *effect, struct file *file);
static int (*input_ff_erase_p)(struct input_dev *dev, int effect_id, struct file *file);
static void (*input_inject_event_p)(struct input_handle *handle, unsigned int type, unsigned int code, int value);
static unsigned long (*vm_mmap_p)(struct file *file, unsigned long addr, unsigned long len,
				  unsigned long prot, unsigned long flag, unsigned long offset);
static int (*vm_munmap_p)(unsigned long start, size_t len);
static struct class **leds_class_p;

#define RESOLVE(var, name) do { \
	*(void **)&(var) = (void *)lookup(name); \
	if (!(var)) { pr_err("kernel symbol %s not found\n", name); return -ENOENT; } \
} while (0)

static int resolve_all(void)
{
	RESOLVE(copy_from_user_nofault_p, "copy_from_user_nofault");
	RESOLVE(copy_to_user_nofault_p, "copy_to_user_nofault");
	RESOLVE(strncpy_from_user_nofault_p, "strncpy_from_user_nofault");
	RESOLVE(path_mount_p, "path_mount");
	RESOLVE(kern_path_p, "kern_path");
	RESOLVE(path_put_p, "path_put");
	RESOLVE(kern_path_create_p, "kern_path_create");
	RESOLVE(done_path_create_p, "done_path_create");
	RESOLVE(vfs_mkdir_p, "vfs_mkdir");
	RESOLVE(for_each_kernel_tracepoint_p, "for_each_kernel_tracepoint");
	RESOLVE(send_sig_p, "send_sig");
	RESOLVE(init_task_p, "init_task");
	RESOLVE(find_vpid_p, "find_vpid");
	RESOLVE(pid_task_p, "pid_task");
	*(void **)&input_ff_upload_p = (void *)lookup("input_ff_upload");
	*(void **)&input_ff_erase_p = (void *)lookup("input_ff_erase");
	*(void **)&input_inject_event_p = (void *)lookup("input_inject_event");
	*(void **)&vm_mmap_p = (void *)lookup("vm_mmap");
	*(void **)&vm_munmap_p = (void *)lookup("vm_munmap");
	*(void **)&leds_class_p = (void *)lookup("leds_class");
	if (!input_ff_upload_p || !input_ff_erase_p || !input_inject_event_p || !vm_mmap_p || !vm_munmap_p) {
		pr_warn("input force-feedback functions not found: vibrator off\n");
		vibrator = false;
	}
	return 0;
}

/* a kprobe at a function's first instruction that answers instead of the function: the return value goes
 * to x0 and execution continues at the caller (nothing of the callee's prologue has run yet) */
static inline int answer(struct pt_regs *regs, long ret)
{
	regs->regs[0] = (u64)ret;
	instruction_pointer_set(regs, regs->regs[30]);
	return 1;
}

/* ...or that runs another function of the same signature in its place */
static inline int divert(struct pt_regs *regs, void *fn)
{
	instruction_pointer_set(regs, (unsigned long)fn);
	return 1;
}

/* -------------------------------------------------------- per-task state */

struct hmos_task {
	struct hlist_node node;
	struct task_struct *task;
	u64 token, ftoken;		/* access_token_id */
	u64 sender_token, first_token;	/* tokens of the transaction this thread handles now */
	u64 sender_pid;			/* its sender's pid, in this thread's namespace */
	u32 rx_seq;
	bool guest;			/* the guest's init or one of its descendants */
};

static DEFINE_HASHTABLE(tasks, 12);
static DEFINE_SPINLOCK(tasks_lock);
static struct kmem_cache *task_cache;

static struct hmos_task *task_find(struct task_struct *t)
{
	struct hmos_task *e;

	hash_for_each_possible(tasks, e, node, (unsigned long)t)
		if (e->task == t)
			return e;
	return NULL;
}

static struct hmos_task *task_get(struct task_struct *t, bool create)
{
	struct hmos_task *e = task_find(t);

	if (!e && create) {
		e = kmem_cache_zalloc(task_cache, GFP_ATOMIC);
		if (e) {
			e->task = t;
			hash_add(tasks, &e->node, (unsigned long)t);
		}
	}
	return e;
}

static bool task_is_guest(struct task_struct *t)
{
	struct hmos_task *e;
	unsigned long flags;
	bool g;

	spin_lock_irqsave(&tasks_lock, flags);
	e = task_find(t);
	g = e && e->guest;
	spin_unlock_irqrestore(&tasks_lock, flags);
	return g;
}

static bool in_hmos(void)
{
	return READ_ONCE(guests_active) && task_is_guest(current);
}

/* fork: the child of a guest task is a guest task; it starts with its parent's token and no first-caller
 * token (sweet 0001, kernel/fork.c) */
static int wake_up_new_task_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct task_struct *child = (struct task_struct *)regs->regs[0];
	struct hmos_task *p, *c;
	unsigned long flags;

	if (!READ_ONCE(guests_active))
		return 0;
	spin_lock_irqsave(&tasks_lock, flags);
	p = task_find(current);
	if (p && (p->guest || p->token)) {
		c = task_get(child, true);
		if (c) {
			c->guest = p->guest;
			c->token = p->token;
			c->ftoken = 0;
		}
	}
	spin_unlock_irqrestore(&tasks_lock, flags);
	return 0;
}

static void clear_guest_flags(void)
{
	struct hmos_task *e;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&tasks_lock, flags);
	hash_for_each(tasks, i, e, node)
		e->guest = false;
	spin_unlock_irqrestore(&tasks_lock, flags);
}

static int ns_pid_set(const char *val, const struct kernel_param *kp)
{
	struct task_struct *t;
	struct hmos_task *e;
	struct pid *pid = NULL, *old;
	unsigned long flags;
	int nr, ret = kstrtoint(val, 10, &nr);

	if (ret)
		return ret;
	if (nr > 0) {
		pid = find_get_pid(nr);
		if (!pid)
			return -ESRCH;
		t = get_pid_task(pid, PIDTYPE_PID);
		if (!t || t->pid <= 1 || !t->mm) {	/* never the phone's init, never a kernel thread */
			if (t)
				put_task_struct(t);
			put_pid(pid);
			return -EINVAL;
		}
		spin_lock_irqsave(&tasks_lock, flags);
		e = task_get(t, true);
		if (e)
			e->guest = true;
		spin_unlock_irqrestore(&tasks_lock, flags);
		put_task_struct(t);
		if (!e) {
			put_pid(pid);
			return -ENOMEM;
		}
	}
	mutex_lock(&ns_lock);
	old = guest_init;
	guest_init = pid;
	ns_pid_nr = nr > 0 ? nr : 0;
	host_tgid = nr > 0 ? current->tgid : 0;
	guest_exit = 0;
	WRITE_ONCE(guests_active, nr > 0);
	if (nr <= 0)
		clear_guest_flags();
	mutex_unlock(&ns_lock);
	put_pid(old);
	pr_info("guest %s (init %d)\n", nr > 0 ? "registered" : "cleared", ns_pid_nr);
	return 0;
}

static const struct kernel_param_ops ns_pid_ops = {
	.set = ns_pid_set,
	.get = param_get_int,
};
module_param_cb(ns_pid, &ns_pid_ops, &ns_pid_nr, 0600);
MODULE_PARM_DESC(ns_pid, "pid of the guest's init; its descendants are the guest. 0 = no guest");

/* signal_guests=<sig>: that signal to every process of the guest (hmos-host's stop and restart: without a
 * PID namespace the guest's services do not die with its init) */

static int signal_guests_set(const char *val, const struct kernel_param *kp)
{
	struct task_struct *p;
	int sig, n = 0, ret = kstrtoint(val, 10, &sig);

	if (ret || sig <= 0 || sig > 64)
		return ret ? ret : -EINVAL;
	rcu_read_lock();
	for (p = init_task_p; (p = list_entry_rcu(p->tasks.next, struct task_struct, tasks)) != init_task_p;) {
		if (task_is_guest(p)) {
			send_sig_p(sig, p, 1);
			n++;
		}
	}
	rcu_read_unlock();
	pr_info("signal %d to %d guest processes\n", sig, n);
	return 0;
}

static const struct kernel_param_ops signal_guests_ops = { .set = signal_guests_set };
module_param_cb(signal_guests, &signal_guests_ops, NULL, 0200);

static int put_task_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct task_struct *t = (struct task_struct *)regs->regs[0];
	struct hmos_task *e;
	unsigned long flags;

	spin_lock_irqsave(&tasks_lock, flags);
	e = task_find(t);
	if (e)
		hash_del(&e->node);
	spin_unlock_irqrestore(&tasks_lock, flags);
	if (e)
		kmem_cache_free(task_cache, e);
	return 0;
}

static struct kprobe kp_fork = { .symbol_name = "wake_up_new_task", .pre_handler = wake_up_new_task_pre };
static struct kprobe kp_free = { .symbol_name = "__put_task_struct", .pre_handler = put_task_pre };

/* ------------------------------------------------------ access_token_id */

#define ACCESS_TOKEN_ID_IOCTL_BASE 'A'
#define MAX_PERM_GROUP_NUM 64
#define MAX_NODE_NUM 2048
#define ACCESS_TOKEN_UID KUIDT_INIT(3020)
#define NWEBSPAWN_UID KUIDT_INIT(3081)

enum { GET_TOKEN_ID = 1, SET_TOKEN_ID, GET_FTOKEN_ID, SET_FTOKEN_ID, ADD_PERMISSIONS, REMOVE_PERMISSIONS,
       GET_PERMISSION, SET_PERMISSION, ACCESS_TOKENID_MAX_NR };

typedef struct {
	unsigned int token_uniqueid : 20;
	unsigned int res : 5;
	unsigned int render_flag : 1;
	unsigned int dlp_flag : 1;
	unsigned int type : 2;
	unsigned int version : 3;
} access_tokenid_inner;

typedef struct {
	u32 token;
	u32 op_code;
	bool is_granted;
} ioctl_set_get_perm_data;

typedef struct {
	u32 token;
	u32 perm[MAX_PERM_GROUP_NUM];
} ioctl_add_perm_data;

struct token_perm_node {
	ioctl_add_perm_data perm_data;
	struct token_perm_node *left, *right;
};

static DEFINE_RWLOCK(perm_lock);
static struct kmem_cache *perm_cache;
static struct token_perm_node *perm_root;
static size_t perm_nodes;

static u64 cur_token(bool first)
{
	struct hmos_task *e;
	unsigned long flags;
	u64 v = 0;

	spin_lock_irqsave(&tasks_lock, flags);
	e = task_find(current);
	if (e)
		v = first ? e->ftoken : e->token;
	spin_unlock_irqrestore(&tasks_lock, flags);
	return v;
}

static int set_cur_token(bool first, u64 v)
{
	struct hmos_task *e;
	unsigned long flags;

	spin_lock_irqsave(&tasks_lock, flags);
	e = task_get(current, true);
	if (e) {
		if (first)
			e->ftoken = v;
		else
			e->token = v;
	}
	spin_unlock_irqrestore(&tasks_lock, flags);
	return e ? 0 : -ENOMEM;
}

static bool may_set_tokenid(struct file *file, u64 tokenid)
{
	kuid_t uid = current_uid();
	access_tokenid_inner *inner = (access_tokenid_inner *)&tokenid;

	return uid_eq(uid, GLOBAL_ROOT_UID) || uid_eq(uid, file_inode(file)->i_uid) ||
	       (uid_eq(uid, NWEBSPAWN_UID) && inner->render_flag == 1);
}

static bool may_ftokenid(struct file *file)
{
	struct group_info *gi;
	bool ok = false;
	int i;

	if (uid_eq(current_uid(), GLOBAL_ROOT_UID))
		return true;
	gi = get_current_groups();
	for (i = 0; i < gi->ngroups && !ok; i++)
		ok = gid_eq(gi->gid[i], file_inode(file)->i_gid);
	put_group_info(gi);
	return ok;
}

static void perm_find(u32 token, struct token_perm_node **target, struct token_perm_node **parent)
{
	struct token_perm_node *n = perm_root;

	*target = *parent = NULL;
	while (n) {
		if (n->perm_data.token == token) {
			*target = n;
			return;
		}
		*parent = n;
		n = n->perm_data.token > token ? n->left : n->right;
	}
}

static long perm_add(void __user *uarg)
{
	struct token_perm_node *node, *t, *p;
	int ret = 0;

	if (!uid_eq(current_uid(), ACCESS_TOKEN_UID))
		return -EPERM;
	node = kmem_cache_zalloc(perm_cache, GFP_KERNEL);
	if (!node)
		return -ENOMEM;
	if (copy_from_user(&node->perm_data, uarg, sizeof(node->perm_data))) {
		kmem_cache_free(perm_cache, node);
		return -EFAULT;
	}
	write_lock(&perm_lock);
	perm_find(node->perm_data.token, &t, &p);
	if (t) {
		t->perm_data = node->perm_data;
		ret = 1;
	} else if (perm_nodes >= MAX_NODE_NUM) {
		ret = -EDQUOT;
	} else {
		if (!p)
			perm_root = node;
		else if (p->perm_data.token > node->perm_data.token)
			p->left = node;
		else
			p->right = node;
		perm_nodes++;
	}
	write_unlock(&perm_lock);
	if (ret)
		kmem_cache_free(perm_cache, node);
	return ret < 0 ? ret : 0;
}

static long perm_remove(void __user *uarg)
{
	struct token_perm_node *t, *p, **link;
	u32 token;

	if (!uid_eq(current_uid(), ACCESS_TOKEN_UID))
		return -EPERM;
	if (copy_from_user(&token, uarg, sizeof(token)))
		return -EFAULT;
	write_lock(&perm_lock);
	perm_find(token, &t, &p);
	if (t) {
		link = !p ? &perm_root : (p->perm_data.token > token ? &p->left : &p->right);
		if (t->right) {
			struct token_perm_node *tail = t->right;

			*link = t->right;
			while (tail->left)
				tail = tail->left;
			tail->left = t->left;
		} else {
			*link = t->left;
		}
		perm_nodes--;
	}
	write_unlock(&perm_lock);
	if (t)
		kmem_cache_free(perm_cache, t);
	return 0;
}

static long perm_getset(void __user *uarg, bool set)
{
	ioctl_set_get_perm_data d;
	struct token_perm_node *t, *p;
	u32 idx, bit;
	long ret;

	if (set && !uid_eq(current_uid(), ACCESS_TOKEN_UID))
		return -EPERM;
	if (copy_from_user(&d, uarg, sizeof(d)))
		return -EFAULT;
	idx = d.op_code / 32;
	bit = d.op_code % 32;
	if (idx >= MAX_PERM_GROUP_NUM)
		return -EINVAL;
	if (set)
		write_lock(&perm_lock);
	else
		read_lock(&perm_lock);
	perm_find(d.token, &t, &p);
	if (!t) {
		ret = -ENODATA;
	} else if (set) {
		if (d.is_granted)
			t->perm_data.perm[idx] |= 1u << bit;
		else
			t->perm_data.perm[idx] &= ~(1u << bit);
		ret = 0;
	} else {
		ret = (t->perm_data.perm[idx] >> bit) & 1;
	}
	if (set)
		write_unlock(&perm_lock);
	else
		read_unlock(&perm_lock);
	return ret;
}

static long token_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;
	u64 v;

	if (!uarg || _IOC_TYPE(cmd) != ACCESS_TOKEN_ID_IOCTL_BASE)
		return -EINVAL;
	switch (_IOC_NR(cmd)) {
	case GET_TOKEN_ID:
		v = cur_token(false);
		return copy_to_user(uarg, &v, sizeof(v)) ? -EFAULT : 0;
	case SET_TOKEN_ID:
		if (copy_from_user(&v, uarg, sizeof(v)))
			return -EFAULT;
		if (!may_set_tokenid(file, v))
			return -EPERM;
		return set_cur_token(false, v);
	case GET_FTOKEN_ID:
		if (!may_ftokenid(file))
			return -EPERM;
		v = cur_token(true);
		return copy_to_user(uarg, &v, sizeof(v)) ? -EFAULT : 0;
	case SET_FTOKEN_ID:
		if (!may_ftokenid(file))
			return -EPERM;
		if (copy_from_user(&v, uarg, sizeof(v)))
			return -EFAULT;
		return set_cur_token(true, v);
	case ADD_PERMISSIONS:
		return perm_add(uarg);
	case REMOVE_PERMISSIONS:
		return perm_remove(uarg);
	case GET_PERMISSION:
		return perm_getset(uarg, false);
	case SET_PERMISSION:
		return perm_getset(uarg, true);
	}
	return -EINVAL;
}

static const struct file_operations token_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = token_ioctl,
	.compat_ioctl = token_ioctl,
};

static struct miscdevice token_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "access_token_id",
	.fops = &token_fops,
	.mode = 0666,
};

/* ---------------------------------------------------------------- binder */

/* OpenHarmony's binder extensions (sweet 0001, include/uapi/linux/android/binder.h) */
struct ohos_feature_set { __u64 feature_set; };
struct ohos_access_token { __u64 sender_tokenid, first_tokenid, reserved[2]; };
struct ohos_sender_info { struct ohos_access_token tokens; __u64 sender_pid_nr; };
#define OHOS_BINDER_FEATURE_SET _IOWR('b', 30, struct ohos_feature_set)
#define OHOS_BINDER_GET_ACCESS_TOKEN _IOWR('b', 31, struct ohos_access_token)
#define OHOS_BINDER_GET_SENDER_INFO _IOWR('b', 32, struct ohos_sender_info)
#define OHOS_FEATURES ((1ull << 0) | (1ull << 2))	/* access token, sender info */

struct binder_transaction;
struct binder_node;

/* what the sender of a transaction was, from the moment it sent it to the moment a thread takes it */
struct txn_rec {
	struct hlist_node node;
	const void *t;
	u64 token, ftoken;
	struct pid *sender;
	unsigned long jiffies;
};

static DEFINE_HASHTABLE(txns, 10);
static DEFINE_SPINLOCK(txns_lock);

static void txn_free(struct txn_rec *r)
{
	hash_del(&r->node);
	put_pid(r->sender);
	kfree(r);
}

static void probe_transaction(void *data, bool reply, struct binder_transaction *t, struct binder_node *target)
{
	struct txn_rec *r, *e;
	struct hlist_node *tmp;
	unsigned long flags;

	if (!in_hmos())
		return;
	r = kzalloc(sizeof(*r), GFP_ATOMIC);
	if (!r)
		return;
	r->t = t;
	r->token = cur_token(false);
	r->ftoken = cur_token(true);
	r->sender = get_pid(task_tgid(current));
	r->jiffies = jiffies;
	spin_lock_irqsave(&txns_lock, flags);
	/* the same address again (the old one was freed), or records nobody took within 30 s */
	hash_for_each_possible_safe(txns, e, tmp, node, (unsigned long)t)
		if (e->t == t || time_after(jiffies, e->jiffies + 30 * HZ))
			txn_free(e);
	hash_add(txns, &r->node, (unsigned long)t);
	spin_unlock_irqrestore(&txns_lock, flags);
}

static void probe_received(void *data, struct binder_transaction *t)
{
	struct txn_rec *e, *found = NULL;
	struct hmos_task *me;
	unsigned long flags;

	if (!in_hmos())
		return;
	spin_lock_irqsave(&txns_lock, flags);
	hash_for_each_possible(txns, e, node, (unsigned long)t)
		if (e->t == t) {
			found = e;
			break;
		}
	if (found) {
		hash_del(&found->node);
	}
	spin_unlock_irqrestore(&txns_lock, flags);

	spin_lock_irqsave(&tasks_lock, flags);
	me = task_get(current, true);
	if (me) {
		me->sender_token = found ? found->token : 0;
		me->first_token = found ? found->ftoken : 0;
		me->sender_pid = found ? pid_nr_ns(found->sender, task_active_pid_ns(current)) : 0;
		me->rx_seq++;
	}
	spin_unlock_irqrestore(&tasks_lock, flags);
	if (found) {
		put_pid(found->sender);
		kfree(found);
	}
}

static struct tracepoint *tp_txn, *tp_rx, *tp_exit;

static void kill_all_guests(void)
{
	struct task_struct *p;

	rcu_read_lock();
	for (p = init_task_p; (p = list_entry_rcu(p->tasks.next, struct task_struct, tasks)) != init_task_p;)
		if (task_is_guest(p))
			send_sig_p(SIGKILL, p, 1);
	rcu_read_unlock();
}

/* without a PID namespace nothing ends the guest when its host ends: the OneOS fork's return kills the
 * session's mount namespace, the guest lives in one of its own */
static void probe_exit(void *data, struct task_struct *p)
{
	if (READ_ONCE(guests_active) && host_tgid && p->pid == host_tgid) {
		pr_info("hmos-host (%d) ended: killing the guest\n", host_tgid);
		kill_all_guests();
		WRITE_ONCE(guests_active, false);
	}
}

static void find_tp(struct tracepoint *tp, void *priv)
{
	if (!strcmp(tp->name, "binder_transaction"))
		tp_txn = tp;
	else if (!strcmp(tp->name, "binder_transaction_received"))
		tp_rx = tp;
	else if (!strcmp(tp->name, "sched_process_exit"))
		tp_exit = tp;
}

/* the new ioctls, answered before binder_ioctl() sees them */
static int binder_ioctl_pre(struct kprobe *kp, struct pt_regs *regs)
{
	unsigned int cmd = (unsigned int)regs->regs[1];
	void __user *arg = (void __user *)regs->regs[2];
	struct ohos_sender_info si = {};
	struct hmos_task *me;
	unsigned long flags;
	size_t size;

	if (cmd != OHOS_BINDER_FEATURE_SET && cmd != OHOS_BINDER_GET_ACCESS_TOKEN &&
	    cmd != OHOS_BINDER_GET_SENDER_INFO)
		return 0;
	if (!in_hmos())
		return 0;
	if (cmd == OHOS_BINDER_FEATURE_SET) {
		u64 f = OHOS_FEATURES;

		return answer(regs, copy_to_user_nofault_p(arg, &f, sizeof(f)) ? -EFAULT : 0);
	}
	spin_lock_irqsave(&tasks_lock, flags);
	me = task_find(current);
	if (me) {
		si.tokens.sender_tokenid = me->sender_token;
		si.tokens.first_tokenid = me->first_token;
		si.sender_pid_nr = me->sender_pid;
	}
	spin_unlock_irqrestore(&tasks_lock, flags);
	size = cmd == OHOS_BINDER_GET_SENDER_INFO ? sizeof(si) : sizeof(si.tokens);
	return answer(regs, copy_to_user_nofault_p(arg, &si, size) ? -EFAULT : 0);
}

static struct kprobe kp_binder_ioctl = { .symbol_name = "binder_ioctl", .pre_handler = binder_ioctl_pre };

/* one-way transactions: upstream binder reports sender_pid 0, OpenHarmony checks it for async calls too
 * (sweet 0009). After BINDER_WRITE_READ the transaction, if any, is the last thing in the read buffer. */
struct bwr_ri {
	void __user *arg;
	u32 seq;
};

static int bwr_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct bwr_ri *d = (void *)ri->data;
	struct hmos_task *me;
	unsigned long flags;

	if ((unsigned int)regs->regs[1] != BINDER_WRITE_READ || !in_hmos())
		return 1;
	d->arg = (void __user *)regs->regs[2];
	spin_lock_irqsave(&tasks_lock, flags);
	me = task_find(current);
	d->seq = me ? me->rx_seq : 0;
	spin_unlock_irqrestore(&tasks_lock, flags);
	return 0;
}

static int bwr_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct bwr_ri *d = (void *)ri->data;
	struct binder_write_read bwr;
	struct binder_transaction_data tr;
	struct hmos_task *me;
	unsigned long flags;
	u64 pid = 0;
	char __user *end, *trp;
	u32 cmd;
	int i;

	if (regs_return_value(regs) != 0)
		return 0;
	spin_lock_irqsave(&tasks_lock, flags);
	me = task_find(current);
	if (me && me->rx_seq != d->seq)
		pid = me->sender_pid;
	spin_unlock_irqrestore(&tasks_lock, flags);
	if (!pid || copy_from_user_nofault_p(&bwr, d->arg, sizeof(bwr)))
		return 0;
	end = (char __user *)(uintptr_t)bwr.read_buffer + bwr.read_consumed;
	for (i = 0; i < 2; i++) {
		size_t trsize = i ? sizeof(struct binder_transaction_data_secctx) : sizeof(tr);
		u32 want = i ? BR_TRANSACTION_SEC_CTX : BR_TRANSACTION;

		if (bwr.read_consumed < trsize + sizeof(u32))
			continue;
		trp = end - trsize;
		if (copy_from_user_nofault_p(&cmd, trp - sizeof(u32), sizeof(cmd)) || cmd != want ||
		    copy_from_user_nofault_p(&tr, trp, sizeof(tr)))
			continue;
		if ((tr.flags & TF_ONE_WAY) && tr.sender_pid == 0) {
			pid_t p = (pid_t)pid;

			copy_to_user_nofault_p(trp + offsetof(struct binder_transaction_data, sender_pid), &p,
					       sizeof(p));
		}
		break;
	}
	return 0;
}

static struct kretprobe krp_bwr = {
	.kp.symbol_name = "binder_ioctl",
	.entry_handler = bwr_entry,
	.handler = bwr_return,
	.data_size = sizeof(struct bwr_ri),
	/* an instance is held for the whole BINDER_WRITE_READ, and every idle binder thread of every guest
	 * process sleeps in one: with a few hundred processes 256 ran out, the calls that found none were
	 * missed and their one-way transactions kept sender pid 0 (render_service then refused the widget
	 * renderer's COMMIT_TRANSACTION: "non-system callingPid 0 is denied", invisible widgets) */
	.maxactive = 8192,
};

/* --------------------------------------------------------- hmdfs, sharefs */

static int mkdir_kernel(const char *path, umode_t mode)
{
	struct path parent;
	struct dentry *d = kern_path_create_p(AT_FDCWD, path, &parent, LOOKUP_DIRECTORY);
	int ret;

	if (IS_ERR(d))
		return PTR_ERR(d) == -EEXIST ? 0 : PTR_ERR(d);
	ret = vfs_mkdir_p(mnt_user_ns(parent.mnt), d_inode(parent.dentry), d, mode);
	done_path_create_p(&parent, d);
	return ret;
}

static int mount_kernel(const char *dev, const char *dir, const char *type, unsigned long flags, const char *opts)
{
	struct path p;
	char *page = NULL;
	int ret = kern_path_p(dir, LOOKUP_FOLLOW, &p);

	if (ret)
		return ret;
	if (opts) {
		/* path_mount() wants a whole page of options */
		page = (char *)get_zeroed_page(GFP_KERNEL);
		if (!page) {
			path_put_p(&p);
			return -ENOMEM;
		}
		strscpy(page, opts, PAGE_SIZE);
	}
	ret = path_mount_p(dev, &p, type, flags, page);
	if (page)
		free_page((unsigned long)page);
	path_put_p(&p);
	return ret;
}

/* runs in place of __arm64_sys_mount() for the guest's hmdfs mounts (sweet 0004/0005) */
static long hmdfs_mount(const struct pt_regs *uregs)
{
	static const char *const views[] = { "device_view/local", "merge_view", "cloud_merge_view" };
	char *dev = strndup_user((const char __user *)uregs->regs[0], PATH_MAX);
	char *dir = strndup_user((const char __user *)uregs->regs[1], PATH_MAX);
	unsigned long flags = uregs->regs[3];
	char *p = NULL;
	long ret;
	int i;

	if (IS_ERR(dev) || IS_ERR(dir)) {
		ret = IS_ERR(dev) ? PTR_ERR(dev) : PTR_ERR(dir);
		goto out;
	}
	p = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!p) {
		ret = -ENOMEM;
		goto out;
	}
	ret = mount_kernel("hmdfs", dir, "tmpfs", flags & (MS_NOSUID | MS_NODEV | MS_NOEXEC), "mode=0711");
	if (ret)
		goto out;
	snprintf(p, PATH_MAX, "%s/device_view", dir);
	mkdir_kernel(p, 0711);
	for (i = 0; i < ARRAY_SIZE(views); i++) {
		snprintf(p, PATH_MAX, "%s/%s", dir, views[i]);
		mkdir_kernel(p, 0711);
		ret = mount_kernel(dev, p, NULL, MS_BIND, NULL);
		if (ret) {
			pr_warn("hmdfs: bind %s -> %s failed %ld\n", dev, p, ret);
			break;
		}
	}
out:
	if (ret)
		pr_warn("hmdfs mount on %s failed %ld\n", IS_ERR_OR_NULL(dir) ? "?" : dir, ret);
	kfree(p);
	if (!IS_ERR(dev))
		kfree(dev);
	if (!IS_ERR(dir))
		kfree(dir);
	return ret;
}

static int sys_mount_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	char type[16];

	if (!in_hmos() || !uregs->regs[2] || (uregs->regs[3] & (MS_REMOUNT | MS_BIND)))
		return 0;
	if (strncpy_from_user_nofault_p(type, (const void __user *)uregs->regs[2], sizeof(type)) <= 0)
		return 0;
	type[sizeof(type) - 1] = 0;
	if (!strcmp(type, "sharefs")) {
		/* sharefs src -> dst: a bind mount of src */
		uregs->regs[2] = 0;
		uregs->regs[3] |= MS_BIND;
		uregs->regs[4] = 0;
		return 0;
	}
	/* HarmonyOS' init mounts selinuxfs itself; then its libselinux checks parameters and services against
	 * One UI's policy, which knows none of its types ("Forbid to set parameter", "failed to set secon"):
	 * without selinuxfs it sees SELinux as off and uses DAC only (seen on the phone, 2026-12-04) */
	if (!strcmp(type, "selinuxfs"))
		return answer(regs, -ENODEV);
	if (!strcmp(type, "hmdfs"))
		return divert(regs, hmdfs_mount);
	return 0;
}

static struct kprobe kp_mount = { .symbol_name = "__arm64_sys_mount", .pre_handler = sys_mount_pre };

/* -------------------------------------------------------------- fs-verity */

/* installd enables fs-verity on every native library and checks FS_VERITY_FL afterwards (sweet 0006/0007).
 * One UI's kernel has fs-verity, but the guest's signatures are Huawei's: accept, do not enforce. */
static int fsverity_enable_pre(struct kprobe *kp, struct pt_regs *regs)
{
	if (!fsverity_stub || !in_hmos())
		return 0;
	return answer(regs, 0);
}

static int ext4_ioctl_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct file *f = (struct file *)regs->regs[0];
	unsigned int cmd = (unsigned int)regs->regs[1];

	/* FS_IOC_ENABLE_CODE_SIGN ('f', 200), HarmonyOS only */
	if (!fsverity_stub || _IOC_TYPE(cmd) != 'f' || _IOC_NR(cmd) != 200 || _IOC_DIR(cmd) != _IOC_WRITE)
		return 0;
	if (!in_hmos() || !S_ISREG(file_inode(f)->i_mode))
		return 0;
	return answer(regs, 0);
}

struct fa_ri { struct dentry *d; struct fileattr *fa; };

static int fileattr_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fa_ri *d = (void *)ri->data;

	if (!fsverity_stub || !in_hmos())
		return 1;
	d->d = (struct dentry *)regs->regs[0];
	d->fa = (struct fileattr *)regs->regs[1];
	return 0;
}

static int fileattr_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct fa_ri *d = (void *)ri->data;

	if (regs_return_value(regs) == 0 && d_is_reg(d->d))
		d->fa->flags |= FS_VERITY_FL_;
	return 0;
}

static struct kprobe kp_verity = { .symbol_name = "fsverity_ioctl_enable", .pre_handler = fsverity_enable_pre };
static struct kprobe kp_ext4_ioctl = { .symbol_name = "ext4_ioctl", .pre_handler = ext4_ioctl_pre };
/* the guest's selinuxfs (hmos-host: setup_selinuxfs) is a tmpfs; libselinux takes it only if statfs()
 * says SELINUX_MAGIC. Only the guest's statfs("/sys/fs/selinux") is changed. */
static unsigned int selinuxfs_dev;
module_param(selinuxfs_dev, uint, 0600);
MODULE_PARM_DESC(selinuxfs_dev, "st_dev of the guest's selinuxfs (a tmpfs), set by hmos-host; 0: none");

struct statfs_ri {
	struct statfs __user *buf;
};

/* at the syscall, not at vfs_statfs: in Samsung's LTO kernel vfs_statfs is inlined into user_statfs and a
 * probe there never fires for statfs(2) (seen on the phone). libselinux asks for /sys/fs/selinux by name. */
static int statfs_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	static const char want[] = "/sys/fs/selinux";
	struct statfs_ri *d = (void *)ri->data;
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	char name[sizeof(want)];
	unsigned long left;

	if (!READ_ONCE(selinuxfs_dev) || !in_hmos())
		return 1;
	/* the exact name with its NUL (the probe cannot sleep: no fault-in, a string that is not there is
	 * not ours); strncpy_from_user_nofault is not exported to modules by the GKI */
	pagefault_disable();
	left = __copy_from_user_inatomic(name, (const void __user *)uregs->regs[0], sizeof(name));
	pagefault_enable();
	if (left || memcmp(name, want, sizeof(want)))
		return 1;
	d->buf = (struct statfs __user *)uregs->regs[1];
	return 0;
}

static int statfs_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct statfs_ri *d = (void *)ri->data;
	__kernel_long_t type = SELINUX_MAGIC;

	if (regs_return_value(regs) != 0)
		return 0;
	pagefault_disable();
	if (__copy_to_user_inatomic(&d->buf->f_type, &type, sizeof(type)))
		pr_info_ratelimited("selinuxfs: f_type of %s[%d] not changed\n", current->comm, task_pid_nr(current));
	pagefault_enable();
	return 0;
}

static struct kretprobe krp_statfs = {
	.kp.symbol_name = "__arm64_sys_statfs",
	.entry_handler = statfs_entry,
	.handler = statfs_return,
	.data_size = sizeof(struct statfs_ri),
	.maxactive = 32,
};

/* uname() of the guest: the release of a 5.10 kernel, like the phones HarmonyOS is built for. libuv takes
 * io_uring from 5.10.186 on (uv__use_io_uring, by uname's release); on One UI's 6.1 it calls io_uring_setup,
 * which the guest's own seccomp policy forbids: SIGSYS in uv__iou_init for every ArkTS app (SceneBoard,
 * settingsdata, ...) and for hianalytics (seen on the phone). Only the release field changes. */
static char *uname_release = "5.10.43";
module_param(uname_release, charp, 0400);
MODULE_PARM_DESC(uname_release, "release that the guest's uname() reports; empty: the real one");

struct uname_ri {
	struct new_utsname __user *buf;
};

static int uname_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct uname_ri *d = (void *)ri->data;
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];

	if (!uname_release || !uname_release[0] || !in_hmos())
		return 1;
	d->buf = (struct new_utsname __user *)uregs->regs[0];
	return 0;
}

static int uname_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct uname_ri *d = (void *)ri->data;
	char rel[__NEW_UTS_LEN + 1] = { 0 };

	if (regs_return_value(regs) != 0)
		return 0;
	strscpy(rel, uname_release, sizeof(rel));
	/* the syscall has just written the buffer: it is mapped, no fault-in needed */
	pagefault_disable();
	if (__copy_to_user_inatomic(d->buf->release, rel, sizeof(rel)))
		pr_info_ratelimited("uname: release of %s[%d] not changed\n", current->comm, task_pid_nr(current));
	pagefault_enable();
	return 0;
}

static struct kretprobe krp_uname = {
	.kp.symbol_name = "__arm64_sys_newuname",
	.entry_handler = uname_entry,
	.handler = uname_return,
	.data_size = sizeof(struct uname_ri),
	.maxactive = 32,
};

/* HarmonyOS' init checks its own parameter writes with getpeercon() on the fd of its local label, which is
 * not a socket (fd 0): ENOTSOCK, and every write that is not taken as pid 1's is refused ("getpeercon
 * failed: Not a socket", "Forbid to set parameter persist.sys.graphic.GpuApitype", seen on the phone). For
 * the guest's init only, SO_PEERSEC on a non-socket answers init's own context; the check then goes to the
 * guest's selinuxfs, which allows it. */
struct peersec_ri {
	char __user *optval;
	int __user *optlen;
};

static int getsockopt_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct peersec_ri *d = (void *)ri->data;
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	int nr = READ_ONCE(ns_pid_nr);

	if (!nr || current->tgid != nr || !READ_ONCE(guests_active) || (int)uregs->regs[1] != SOL_SOCKET ||
	    (int)uregs->regs[2] != SO_PEERSEC)
		return 1;
	d->optval = (char __user *)uregs->regs[3];
	d->optlen = (int __user *)uregs->regs[4];
	return 0;
}

static int getsockopt_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	static const char con[] = "u:r:init:s0";
	struct peersec_ri *d = (void *)ri->data;
	int len = 0, out = sizeof(con);

	if (regs_return_value(regs) != -ENOTSOCK)
		return 0;
	pagefault_disable();
	if (!__copy_from_user_inatomic(&len, d->optlen, sizeof(len)) && len >= (int)sizeof(con) &&
	    !__copy_to_user_inatomic(d->optval, con, sizeof(con)) &&
	    !__copy_to_user_inatomic(d->optlen, &out, sizeof(out)))
		regs_set_return_value(regs, 0);
	pagefault_enable();
	return 0;
}

static struct kretprobe krp_getsockopt = {
	.kp.symbol_name = "__arm64_sys_getsockopt",
	.entry_handler = getsockopt_entry,
	.handler = getsockopt_return,
	.data_size = sizeof(struct peersec_ri),
	.maxactive = 16,
};

static struct kretprobe krp_fileattr = {
	.kp.symbol_name = "vfs_fileattr_get",
	.entry_handler = fileattr_entry,
	.handler = fileattr_return,
	.data_size = sizeof(struct fa_ri),
	.maxactive = 64,
};

/* Samsung's LTO kernel inlines vfs_fileattr_get into ioctl_getflags, and the probe above never fires for
 * FS_IOC_GETFLAGS (installd: VerifyCodeSignature -770, CS_ERR_FSVERITY_NOT_ENABLED, for every bundle with
 * native libraries, SceneBoard among them; seen on the phone). The guest's /data is ext4, and
 * ext4_fileattr_get is reached only through inode_operations: never inlined. Setting the flag twice is
 * harmless. */
static struct kretprobe krp_ext4_fileattr = {
	.kp.symbol_name = "ext4_fileattr_get",
	.entry_handler = fileattr_entry,
	.handler = fileattr_return,
	.data_size = sizeof(struct fa_ri),
	.maxactive = 64,
};

/* HarmonyOS PixelMap::SetMemoryName calls ASHMEM_SET_NAME (0x41007701) on already-mmapped
 * /dev/ashmem buffers during Recents snapshot capture; Android's ashmem returns -EINVAL once
 * backing storage has been created, breaking RenderService/SceneBoard preview snapshots. */
#define ASHMEM_SET_NAME_CMD 0x41007701u

static int ashmem_ioctl_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	(void)ri;
	return (!in_hmos() || (unsigned int)regs->regs[1] != ASHMEM_SET_NAME_CMD) ? 1 : 0;
}

static int ashmem_ioctl_return(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	(void)ri;
	if ((long)regs_return_value(regs) == -EINVAL)
		regs_set_return_value(regs, 0);
	return 0;
}

static struct kretprobe krp_ashmem_ioctl = {
	.kp.symbol_name = "ashmem_ioctl",
	.entry_handler = ashmem_ioctl_entry,
	.handler = ashmem_ioctl_return,
	.maxactive = 64,
};
static struct kretprobe krp_ashmem_compat = {
	.kp.symbol_name = "compat_ashmem_ioctl",
	.entry_handler = ashmem_ioctl_entry,
	.handler = ashmem_ioctl_return,
	.maxactive = 64,
};

/* --------------------------------------------------------- /proc/cmdline */

static int cmdline_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s\n", hmos_cmdline);
	return 0;
}

static int cmdline_pre(struct kprobe *kp, struct pt_regs *regs)
{
	return in_hmos() ? divert(regs, cmdline_show) : 0;
}

static struct kprobe kp_cmdline = { .symbol_name = "cmdline_proc_show", .pre_handler = cmdline_pre };

/* ----------------------------------------------------------------- guards */

static int deny_pre(struct kprobe *kp, struct pt_regs *regs)
{
	if (!guards || !in_hmos())
		return 0;
	pr_info_ratelimited("refused %s from %s[%d]\n", kp->symbol_name, current->comm, task_pid_nr(current));
	return answer(regs, -EPERM);
}

/* setenforce: "done", nothing changes (the phone's mode is One UI's) */
static int enforce_pre(struct kprobe *kp, struct pt_regs *regs)
{
	if (!guards || !in_hmos())
		return 0;
	return answer(regs, (long)regs->regs[2]);
}

/* One UI's partitions: the guest may read them (blkid and the like), never write. Its own images are
 * loop devices. */
static int blkdev_get_pre(struct kprobe *kp, struct pt_regs *regs)
{
	dev_t dev = (dev_t)regs->regs[0];
	fmode_t mode = (fmode_t)regs->regs[1];

	if (!guards || !(mode & FMODE_WRITE) || MAJOR(dev) == LOOP_MAJOR || !in_hmos())
		return 0;
	pr_info_ratelimited("refused writing block device %u:%u from %s[%d]\n", MAJOR(dev), MINOR(dev),
			    current->comm, task_pid_nr(current));
	return answer(regs, (long)ERR_PTR(-EACCES));
}

/* BPF programs attached to the cgroup tree would filter One UI's traffic too */
static int sys_bpf_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	int cmd = (int)uregs->regs[0];

	if (!guards || (cmd != BPF_PROG_ATTACH && cmd != BPF_PROG_DETACH && cmd != BPF_LINK_CREATE) || !in_hmos())
		return 0;
	return answer(regs, -EPERM);
}

/* reboot(2) from the guest: never the phone's; the guest's init is killed and hmos-host reads guest_exit
 * (in a PID namespace the kernel would have done this itself) */
static long guest_reboot(const struct pt_regs *uregs)
{
	mutex_lock(&ns_lock);
	if (guest_init)
		kill_pid(guest_init, SIGKILL, 1);
	mutex_unlock(&ns_lock);
	return 0;
}

static int sys_reboot_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	unsigned int cmd = (unsigned int)uregs->regs[2];

	if (!in_hmos())
		return 0;
	if (cmd == LINUX_REBOOT_CMD_RESTART || cmd == LINUX_REBOOT_CMD_RESTART2)
		guest_exit = 1;
	else if (cmd == LINUX_REBOOT_CMD_HALT || cmd == LINUX_REBOOT_CMD_POWER_OFF)
		guest_exit = 2;
	else
		return answer(regs, 0);
	pr_info("the guest asked for %s\n", guest_exit == 1 ? "a restart" : "power off");
	return divert(regs, guest_reboot);
}

/* signals from the guest reach only the guest: kill(-1) does nothing, a pid or group of One UI's does not
 * exist for it (no PID namespace hides them) */
static bool pid_is_guest(int nr, enum pid_type type)
{
	struct task_struct *t;
	bool g = false;

	rcu_read_lock();
	t = pid_task_p(find_vpid_p(nr), type);
	if (t)
		g = task_is_guest(t);
	rcu_read_unlock();
	return g;
}

static int sys_kill_pre(struct kprobe *kp, struct pt_regs *regs)
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];
	int pid = (int)uregs->regs[0];

	if (!in_hmos() || pid == 0)
		return 0;
	if (pid == -1)
		return answer(regs, 0);
	if (!pid_is_guest(pid > 0 ? pid : -pid, pid > 0 ? PIDTYPE_PID : PIDTYPE_PGID))
		return answer(regs, -ESRCH);
	return 0;
}

static int sys_tkill_pre(struct kprobe *kp, struct pt_regs *regs)	/* tkill(tid, sig) */
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];

	if (!in_hmos() || pid_is_guest((int)uregs->regs[0], PIDTYPE_PID))
		return 0;
	return answer(regs, -ESRCH);
}

static int sys_tgkill_pre(struct kprobe *kp, struct pt_regs *regs)	/* tgkill(tgid, tid, sig) */
{
	struct pt_regs *uregs = (struct pt_regs *)regs->regs[0];

	if (!in_hmos() || pid_is_guest((int)uregs->regs[1], PIDTYPE_PID))
		return 0;
	return answer(regs, -ESRCH);
}

/* ------------------------------------------------------- guest identity */

/* getpid() == 1 for the guest's init, in the kernel: HarmonyOS' init takes its own parameter writes as
 * init's only when its label says pid 1 (param_base.c, CheckParamPermission_), and the label is filled by
 * code the LD_PRELOAD shim does not reach (seen on the phone: "Selinux check name startup.service.ctl.* info
 * [<real pid> 0 0] failed", every service start refused). getppid() == 1 for its children likewise. */
static int sys_getpid_pre(struct kprobe *kp, struct pt_regs *regs)
{
	int nr = READ_ONCE(ns_pid_nr);

	if (!nr || !READ_ONCE(guests_active) || current->tgid != nr)
		return 0;
	return answer(regs, 1);
}

static int sys_getppid_pre(struct kprobe *kp, struct pt_regs *regs)
{
	int nr = READ_ONCE(ns_pid_nr);
	pid_t ppid;

	if (!nr || !READ_ONCE(guests_active))
		return 0;
	rcu_read_lock();
	ppid = rcu_dereference(current->real_parent)->tgid;
	rcu_read_unlock();
	if (ppid != nr || !task_is_guest(current))
		return 0;
	return answer(regs, 1);
}

/* /proc/<pid>/attr/{exec,current,fscreate,sockcreate}: "done" for the guest, nothing changes. One UI's
 * policy knows none of HarmonyOS' domains, and HarmonyOS' init ends a service whose setexeccon() fails
 * (selinux_adp.c: _exit(INIT_EEXEC_CONTENT)); the guest's processes keep the session's label. */
static int setprocattr_pre(struct kprobe *kp, struct pt_regs *regs)
{
	if (!in_hmos())
		return 0;
	return answer(regs, (long)regs->regs[3]);
}

/* CAP_MAC_ADMIN for the guest: HarmonyOS labels its files with types One UI's policy does not define
 * (normal_hap_data_file, ...), and SELinux stores such a label as is only for a task with CAP_MAC_ADMIN
 * (selinux_inode_setxattr -> has_cap_mac_admin -> cap_capable); otherwise lsetfilecon() fails with EINVAL and
 * installd's HapFileRestorecon fails for every bundle (none gets installed). CAP_MAC_ADMIN serves only the MAC
 * modules; the guest's own policy is enforced in user space (its selinuxfs). */
static int cap_capable_pre(struct kprobe *kp, struct pt_regs *regs)
{
	if ((int)regs->regs[2] != CAP_MAC_ADMIN || !in_hmos())
		return 0;
	return answer(regs, 0);
}

static struct kprobe kp_ident[] = {
	{ .symbol_name = "__arm64_sys_getpid", .pre_handler = sys_getpid_pre },
	{ .symbol_name = "__arm64_sys_getppid", .pre_handler = sys_getppid_pre },
	{ .symbol_name = "security_setprocattr", .pre_handler = setprocattr_pre },
	{ .symbol_name = "cap_capable", .pre_handler = cap_capable_pre },
};

static struct kprobe kp_guards[] = {
	{ .symbol_name = "__arm64_sys_reboot", .pre_handler = sys_reboot_pre },
	{ .symbol_name = "__arm64_sys_kill", .pre_handler = sys_kill_pre },
	{ .symbol_name = "__arm64_sys_tkill", .pre_handler = sys_tkill_pre },
	{ .symbol_name = "__arm64_sys_tgkill", .pre_handler = sys_tgkill_pre },
	{ .symbol_name = "sel_write_load", .pre_handler = deny_pre },
	{ .symbol_name = "sel_write_enforce", .pre_handler = enforce_pre },
	{ .symbol_name = "__arm64_sys_init_module", .pre_handler = deny_pre },
	{ .symbol_name = "__arm64_sys_finit_module", .pre_handler = deny_pre },
	{ .symbol_name = "__arm64_sys_delete_module", .pre_handler = deny_pre },
	{ .symbol_name = "__arm64_sys_swapon", .pre_handler = deny_pre },
	{ .symbol_name = "__arm64_sys_kexec_load", .pre_handler = deny_pre },
	{ .symbol_name = "__arm64_sys_kexec_file_load", .pre_handler = deny_pre },
	{ .symbol_name = "blkdev_get_by_dev", .pre_handler = blkdev_get_pre },
	{ .symbol_name = "__arm64_sys_bpf", .pre_handler = sys_bpf_pre },
};

/* -------------------------------------------------------------- vibrator */

/* /sys/class/leds/vibrator as on sweet (aw8624: write duration, then activate), played on Samsung's
 * force-feedback wrapper of the CS40L26 (sec_vibrator_inputff: FF_PERIODIC + FF_SINE, no FF_RUMBLE) */
static struct input_handle *vib_handle;
static DEFINE_MUTEX(vib_lock);
static int vib_effect = -1;
static unsigned int vib_duration = 0;
static bool vib_on;
static void vib_off_fn(struct work_struct *w);
/* initialised statically: cleanup() cancels it even when vib_init() never ran (hooks=0) */
static DECLARE_DELAYED_WORK(vib_off_work, vib_off_fn);
static struct led_classdev vib_led;

static bool vib_registered, vib_led_registered, vib_group_added, haptics_registered;
static struct device *vib_existing_dev;

static void vib_play_ms(bool on, unsigned int ms)
{
	struct input_dev *dev;
	struct ff_effect e = {};
	int ret;

	mutex_lock(&vib_lock);
	if (!vib_handle)
		goto out;
	dev = vib_handle->dev;
	if (on) {
		s16 custom[2] = { 0, 1 };
		unsigned int dur = min_t(unsigned int, ms ? ms : 30, 10000);
		unsigned long uaddr;

		if (!current->mm || !vm_mmap_p || !vm_munmap_p)
			goto out;
		uaddr = vm_mmap_p(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, 0);
		if (IS_ERR_VALUE(uaddr)) {
			pr_warn_ratelimited("vibrator: vm_mmap failed %ld\n", (long)uaddr);
			goto out;
		}
		if (copy_to_user((void __user *)uaddr, custom, sizeof(custom))) {
			vm_munmap_p(uaddr, PAGE_SIZE);
			goto out;
		}
		e.type = FF_PERIODIC;
		e.id = vib_effect;
		e.replay.length = dur;
		e.u.periodic.waveform = FF_CUSTOM;
		e.u.periodic.period = clamp(vib_period_ms, 4, 10);
		e.u.periodic.magnitude = (s16)clamp(vib_magnitude, 0, 0x7fff);
		e.u.periodic.custom_len = 2;
		e.u.periodic.custom_data = (__force s16 __user *)uaddr;
		ret = input_ff_upload_p(dev, &e, NULL);
		vm_munmap_p(uaddr, PAGE_SIZE);
		if (ret) {
			pr_warn_ratelimited("vibrator: upload failed %d\n", ret);
			goto out;
		}
		vib_effect = e.id;
		input_inject_event_p(vib_handle, EV_FF, vib_effect, 1);
		vib_on = true;
		mod_delayed_work(system_wq, &vib_off_work, msecs_to_jiffies(e.replay.length + 20));
	} else if (vib_on && vib_effect >= 0) {
		input_inject_event_p(vib_handle, EV_FF, vib_effect, 0);
		vib_on = false;
	}
out:
	mutex_unlock(&vib_lock);
}

static void vib_play(bool on)
{
	vib_play_ms(on, vib_duration ? vib_duration : 30);
}

static void vib_off_fn(struct work_struct *w)
{
	vib_on = false;
}

static ssize_t activate_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	vib_play(v);
	return n;
}

static ssize_t activate_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", vib_on);
}

static ssize_t duration_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	unsigned int v;

	if (kstrtouint(buf, 0, &v))
		return -EINVAL;
	vib_duration = v;
	return n;
}

static ssize_t duration_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u\n", vib_duration);
}

static ssize_t state_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", vib_on);
}

static ssize_t state_store(struct device *d, struct device_attribute *a, const char *buf, size_t n)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	if (!v)
		vib_play(false);
	return n;
}

static DEVICE_ATTR_RW(activate);
static DEVICE_ATTR_RW(duration);
static DEVICE_ATTR_RW(state);
static struct attribute *vib_attrs[] = { &dev_attr_activate.attr, &dev_attr_duration.attr, &dev_attr_state.attr,
					 NULL };
ATTRIBUTE_GROUPS(vib);

static void vib_brightness(struct led_classdev *c, enum led_brightness b)
{
	/* brightness > 0 = vibrate for the last duration (the leds-vibrator convention) */
}

static int vib_connect(struct input_handler *h, struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	if (!dev->name || strcmp(dev->name, vib_input) || !test_bit(EV_FF, dev->evbit) || vib_handle)
		return -ENODEV;
	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = h;
	handle->name = "hmos_vibrator";
	ret = input_register_handle(handle);
	if (ret) {
		kfree(handle);
		return ret;
	}
	mutex_lock(&vib_lock);
	vib_handle = handle;
	mutex_unlock(&vib_lock);
	pr_info("vibrator: %s (FF effects %d)\n", dev->name, dev->ff ? dev->ff->max_effects : 0);
	return 0;
}

static void vib_disconnect(struct input_handle *handle)
{
	mutex_lock(&vib_lock);
	if (vib_effect >= 0)
		input_ff_erase_p(handle->dev, vib_effect, NULL);
	vib_effect = -1;
	vib_handle = NULL;
	mutex_unlock(&vib_lock);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id vib_ids[] = {
	{ .flags = INPUT_DEVICE_ID_MATCH_EVBIT, .evbit = { BIT_MASK(EV_FF) } },
	{},
};

static struct input_handler vib_handler = {
	.name = "hmos_vibrator",
	.connect = vib_connect,
	.disconnect = vib_disconnect,
	.id_table = vib_ids,
};

#define HAPTICS_SET_GAIN	0x5205
#define HAPTICS_START_STREAM	0x520a
#define HAPTICS_GET_F0		0x5211
#define HAPTICS_STOP_STREAM	0x5212

static ssize_t haptics_write(struct file *f, const char __user *buf, size_t len, loff_t *ppos)
{
	char kbuf[32];
	size_t n;
	int id = 0;

	if (!vibrator)
		return -ENODEV;
	n = min_t(size_t, len, sizeof(kbuf) - 1);
	if (copy_from_user(kbuf, buf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	while (n > 0 && (kbuf[n - 1] == '\n' || kbuf[n - 1] == '\r' || kbuf[n - 1] == ' '))
		kbuf[--n] = '\0';
	if (n == 0 || kstrtoint(kbuf, 10, &id))
		return -EINVAL;
	if (id == 123451 || id <= 0)
		vib_play_ms(false, 0);
	else
		vib_play_ms(true, id >= 1000000 ? 45 : 200);
	return len;
}

static long haptics_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	int f0 = 2000;

	if (!vibrator)
		return -ENODEV;
	switch (cmd) {
	case HAPTICS_GET_F0:
		if (put_user(f0, (int __user *)arg))
			return -EFAULT;
		return 0;
	case HAPTICS_SET_GAIN:
	case HAPTICS_START_STREAM:
		return 0;
	case HAPTICS_STOP_STREAM:
		vib_play_ms(false, 0);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations haptics_fops = {
	.owner = THIS_MODULE,
	.write = haptics_write,
	.unlocked_ioctl = haptics_ioctl,
	.compat_ioctl = haptics_ioctl,
};

static struct miscdevice haptics_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "haptics",
	.fops = &haptics_fops,
	.mode = 0666,
};

static int vib_match_name(struct device *dev, const void *data)
{
	return !strcmp(dev_name(dev), (const char *)data);
}

static void vib_init(void)
{
	int ret;

	if (!vibrator)
		return;
	if (input_register_handler(&vib_handler) == 0)
		vib_registered = true;
	vib_led.name = "vibrator";
	vib_led.max_brightness = 1;
	vib_led.brightness_set = vib_brightness;
	vib_led.groups = vib_groups;
	vib_led.flags = LED_CORE_SUSPENDRESUME;
	ret = led_classdev_register(NULL, &vib_led);
	if (ret == 0) {
		/* No triggers on this LED: setting one (the guest's ueventd coldboot or a vibrator HAL writes
		 * "transient") fails on our activate/duration/state, and sysfs' rollback then removes those
		 * files by name, leaving the vibrator without them. The trigger file goes; removal is by name. */
		static const struct attribute trig_attr = { .name = "trigger" };

		vib_led_registered = true;
		sysfs_remove_file(&vib_led.dev->kobj, &trig_attr);
	} else if (leds_class_p && *leds_class_p) {
		vib_existing_dev = class_find_device(*leds_class_p, NULL, "vibrator", vib_match_name);
		if (vib_existing_dev && sysfs_create_group(&vib_existing_dev->kobj, &vib_group) == 0)
			vib_group_added = true;
		else
			pr_warn("vibrator: led_classdev_register %d, existing sysfs failed\n", ret);
	}
	ret = misc_register(&haptics_dev);
	if (ret == 0)
		haptics_registered = true;
	else
		pr_warn("vibrator: /dev/haptics register failed %d\n", ret);
	if (!vib_handle)
		pr_warn("vibrator: no input device named %s with EV_FF\n", vib_input);
}

static void vib_exit(void)
{
	if (haptics_registered)
		misc_deregister(&haptics_dev);
	if (vib_group_added && vib_existing_dev)
		sysfs_remove_group(&vib_existing_dev->kobj, &vib_group);
	if (vib_existing_dev)
		put_device(vib_existing_dev);
	if (vib_led_registered)
		led_classdev_unregister(&vib_led);
	cancel_delayed_work_sync(&vib_off_work);
	if (vib_registered)
		input_unregister_handler(&vib_handler);
}

/* ------------------------------------------------------------------ init */

static struct kprobe *kprobes[32];
static int nkprobes;
static struct kretprobe *kretprobes[16];
static int nkretprobes;

static void add_kprobe(struct kprobe *kp, bool required)
{
	int ret;

	if (nkprobes >= ARRAY_SIZE(kprobes))
		return;
	ret = register_kprobe(kp);
	if (ret) {
		if (required)
			pr_err("kprobe %s: %d (that feature is off)\n", kp->symbol_name, ret);
		else
			pr_info("kprobe %s: %d (not on this kernel)\n", kp->symbol_name, ret);
		return;
	}
	kprobes[nkprobes++] = kp;
}

static void add_kretprobe(struct kretprobe *rp)
{
	int ret;

	if (nkretprobes >= ARRAY_SIZE(kretprobes))
		return;
	ret = register_kretprobe(rp);
	if (ret) {
		pr_err("kretprobe %s: %d (that feature is off)\n", rp->kp.symbol_name, ret);
		return;
	}
	kretprobes[nkretprobes++] = rp;
}

static void cleanup(void)
{
	struct hmos_task *e;
	struct txn_rec *r;
	struct hlist_node *tmp;
	int i;

	if (tp_txn)
		tracepoint_probe_unregister(tp_txn, probe_transaction, NULL);
	if (tp_rx)
		tracepoint_probe_unregister(tp_rx, probe_received, NULL);
	if (tp_exit)
		tracepoint_probe_unregister(tp_exit, probe_exit, NULL);
	tracepoint_synchronize_unregister();
	for (i = 0; i < nkretprobes; i++) {
		unregister_kretprobe(kretprobes[i]);
		if (kretprobes[i]->nmissed)
			pr_warn("kretprobe %s missed %d calls (maxactive %d)\n", kretprobes[i]->kp.symbol_name,
				kretprobes[i]->nmissed, kretprobes[i]->maxactive);
	}
	for (i = 0; i < nkprobes; i++)
		unregister_kprobe(kprobes[i]);
	vib_exit();
	misc_deregister(&token_dev);
	hash_for_each_safe(txns, i, tmp, r, node)
		txn_free(r);
	hash_for_each_safe(tasks, i, tmp, e, node) {
		hash_del(&e->node);
		kmem_cache_free(task_cache, e);
	}
	/* free the permission tree without recursion: rotate left children up, free nodes without one */
	while (perm_root) {
		struct token_perm_node *n = perm_root;

		if (n->left) {
			perm_root = n->left;
			n->left = perm_root->right;
			perm_root->right = n;
		} else {
			perm_root = n->right;
			kmem_cache_free(perm_cache, n);
		}
	}
	kmem_cache_destroy(perm_cache);
	kmem_cache_destroy(task_cache);
	put_pid(guest_init);
}

static int __init hmos_compat_init(void)
{
	int ret, i;

	ret = resolve_all();
	if (ret)
		return ret;
	task_cache = KMEM_CACHE(hmos_task, 0);
	perm_cache = kmem_cache_create("hmos_token_perm", sizeof(struct token_perm_node), 0, SLAB_HWCACHE_ALIGN,
				       NULL);
	if (!task_cache || !perm_cache) {
		kmem_cache_destroy(task_cache);
		kmem_cache_destroy(perm_cache);
		return -ENOMEM;
	}
	ret = misc_register(&token_dev);
	if (ret) {
		pr_err("/dev/access_token_id: %d\n", ret);
		kmem_cache_destroy(task_cache);
		kmem_cache_destroy(perm_cache);
		return ret;
	}
	if (!hooks) {
		pr_info("loaded without hooks (hooks=0): symbols resolved, /dev/access_token_id registered\n");
		return 0;
	}
	add_kprobe(&kp_fork, true);
	add_kprobe(&kp_free, true);
	add_kprobe(&kp_binder_ioctl, true);
	add_kretprobe(&krp_bwr);
	add_kretprobe(&krp_statfs);
	add_kretprobe(&krp_uname);
	add_kretprobe(&krp_getsockopt);
	for_each_kernel_tracepoint_p(find_tp, NULL);
	if (tp_txn && tracepoint_probe_register(tp_txn, probe_transaction, NULL))
		tp_txn = NULL;
	if (tp_rx && tracepoint_probe_register(tp_rx, probe_received, NULL))
		tp_rx = NULL;
	if (tp_exit && tracepoint_probe_register(tp_exit, probe_exit, NULL))
		tp_exit = NULL;
	if (!tp_exit)
		pr_err("sched_process_exit not found: the guest would outlive a killed hmos-host\n");
	if (!tp_txn || !tp_rx)
		pr_err("binder tracepoints not found: binder access tokens are off\n");
	add_kprobe(&kp_mount, true);
	add_kprobe(&kp_verity, false);
	add_kprobe(&kp_ext4_ioctl, false);
	add_kretprobe(&krp_fileattr);
	add_kretprobe(&krp_ext4_fileattr);
	add_kretprobe(&krp_ashmem_ioctl);
	add_kretprobe(&krp_ashmem_compat);
	add_kprobe(&kp_cmdline, true);
	for (i = 0; i < ARRAY_SIZE(kp_ident); i++)
		add_kprobe(&kp_ident[i], true);
	for (i = 0; i < ARRAY_SIZE(kp_guards); i++)
		add_kprobe(&kp_guards[i], false);
	vib_init();
	pr_info("loaded: %d kprobes, %d kretprobes, binder tracepoints %s, vibrator %s\n", nkprobes, nkretprobes,
		tp_txn && tp_rx ? "on" : "off", vib_handle ? "on" : "off");
	return 0;
}

static void __exit hmos_compat_exit(void)
{
	cleanup();
	pr_info("unloaded\n");
}

module_init(hmos_compat_init);
module_exit(hmos_compat_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("HarmonyOS userspace on One UI's kernel (hmos2galaxys24u)");
MODULE_AUTHOR("hmos2galaxys24u");

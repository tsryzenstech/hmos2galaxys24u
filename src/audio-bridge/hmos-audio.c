/*
 * hmos-audio: the One UI side of HarmonyOS' sound on the Galaxy S24 Ultra.
 *
 * Started by hmos-host before the guest, as root, with One UI's /system (so it links against the phone's
 * libaaudio.so); listens on a unix socket that the guest sees as /dev/hmos/audio.sock. Each connection is
 * one stream of the HarmonyOS audio VDI (src/audio/pcm_bridge.h has the protocol): 16-bit PCM in or out,
 * played or recorded with AAudio through One UI's audioserver, which keeps running in a OneOS session.
 *
 * No realtime thread of its own (AAudio's callback threads are not used: blocking reads and writes), no
 * grab of any device; it ends when hmos-host does.
 *
 *   hmos-audio --socket PATH        (built with the NDK: build/build_ndk.sh)
 *
 * License: Apache-2.0
 */
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAGIC 0x55414d48u /* "HMAU" */
#define MAX_CHUNK (1u << 20)

/*
 * Recording goes directly to android.hardware.audio@7.0 IDevicesFactory/IDevice/IStreamIn
 * over HIDL + FMQ instead of AAudio input: AAudioRecord calls audioserver -> AudioPolicyService ->
 * EDMNativeHelper::isMicrophoneEnabled, which blocks forever waiting for One UI's stopped
 * system_server during a OneOS session.
 */
typedef struct { uint64_t w[6]; } HidlRet;
typedef struct { void *p; uint64_t pad[2]; } HidlSpRet;
typedef struct { const char *mBuffer; uint32_t mSize; uint8_t mOwns; uint8_t pad[3]; } HidlStr;
typedef struct { void *mBuffer; uint32_t mSize; uint8_t mOwns; uint8_t pad[3]; } HidlVec;
typedef struct { int32_t version, numFds, numInts, data[]; } HidlNh;
typedef struct { const HidlNh *mHandle; uint8_t mOwns; uint8_t pad[7]; } HidlHandle;
typedef struct { uint32_t flags, fdIndex, offset, pad; uint64_t extent; } HidlGrantor;
typedef struct { HidlVec grantors; HidlHandle handle; } HidlMqDesc;
typedef struct { const void *const *vt; void *ctx; uint64_t p1, p2; void *f; uint64_t p3; } LibcxxFn;

static void *fn_clone_ret(void *s) { return s; }
static void fn_clone_to(void *s, void *d) { memcpy(d, s, 32); ((LibcxxFn *)d)->f = d; }
static void fn_destroy(void *s) { (void)s; }
static void hidl_str_set(HidlStr *h, const char *s) { h->mBuffer = s; h->mSize = s ? (uint32_t)strlen(s) : 0; h->mOwns = 0; }

typedef struct {
	int ready;
	void *(*get_svc)(const void *, uint8_t);
	HidlRet (*open_dev)(void *, const HidlStr *, const LibcxxFn *);
	HidlRet (*open_in)(void *, int32_t, const void *, const void *, const HidlVec *, const HidlVec *, const LibcxxFn *);
	HidlRet (*prep_read)(void *, uint32_t, uint32_t, const LibcxxFn *);
	HidlRet (*stream_close)(void *);
	void (*inc_strong)(const void *, const void *);
	void (*dec_strong)(const void *, const void *);
	const HidlNh *(*nh_clone)(const HidlNh *);
	int (*nh_close)(HidlNh *);
	int (*nh_delete)(HidlNh *);
	int32_t (*ef_create)(void *, void **);
	int32_t (*ef_delete)(void **);
	int32_t (*ef_wake)(void *, uint32_t);
	int32_t (*ef_wait)(void *, uint32_t, uint32_t *, int64_t, uint8_t);
	void *factory;
	void *device;
} HidlAudioApi;

static pthread_mutex_t g_hidl_mu = PTHREAD_MUTEX_INITIALIZER;
static HidlAudioApi g_hidl;

static void hidl_ref(void *obj, int inc)
{
	if (!obj)
		return;
	uintptr_t *vt = *(uintptr_t **)obj;
	intptr_t vb = (intptr_t)vt[-3];
	void (*fn)(const void *, const void *) = inc ? g_hidl.inc_strong : g_hidl.dec_strong;
	if (fn)
		fn((const char *)obj + vb, obj);
}

typedef struct { int32_t res; void *ptr; } HidlObjCb;
static void on_open_dev(void *s, const int32_t *res, void *const *sp)
{
	HidlObjCb *r = *(HidlObjCb **)((char *)s + 8);
	r->res = res ? *res : -1;
	r->ptr = sp ? *sp : NULL;
	hidl_ref(r->ptr, 1);
}
static void on_open_in(void *s, const int32_t *res, void *const *sp, const void *cfg)
{
	(void)cfg;
	HidlObjCb *r = *(HidlObjCb **)((char *)s + 8);
	r->res = res ? *res : -1;
	r->ptr = sp ? *sp : NULL;
	hidl_ref(r->ptr, 1);
}

typedef struct {
	uint8_t *map;
	size_t map_sz;
	HidlNh *nh;
	volatile uint64_t *rptr, *wptr;
	uint8_t *buf;
	uint64_t ext;
} FmqView;

typedef struct {
	int32_t res;
	HidlGrantor g[3][8];
	uint32_t n[3];
	HidlNh *nh[3];
} PrepCbRes;

static void copy_mq(const HidlMqDesc *mq, HidlGrantor *og, uint32_t *on, HidlNh **oh)
{
	*on = mq->grantors.mSize > 8 ? 8 : mq->grantors.mSize;
	if (mq->grantors.mBuffer && *on)
		memcpy(og, mq->grantors.mBuffer, (*on) * sizeof(HidlGrantor));
	*oh = (mq->handle.mHandle && g_hidl.nh_clone) ? (HidlNh *)g_hidl.nh_clone(mq->handle.mHandle) : NULL;
}

static void on_prep_read(void *s, const int32_t *res, const HidlMqDesc *c, const HidlMqDesc *d, const HidlMqDesc *st, const int32_t *tid)
{
	(void)tid;
	PrepCbRes *r = *(PrepCbRes **)((char *)s + 8);
	r->res = res ? *res : -1;
	if (c) copy_mq(c, r->g[0], &r->n[0], &r->nh[0]);
	if (d) copy_mq(d, r->g[1], &r->n[1], &r->nh[1]);
	if (st) copy_mq(st, r->g[2], &r->n[2], &r->nh[2]);
}

static int hidl_ensure_device(int reset)
{
	pthread_mutex_lock(&g_hidl_mu);
	if (reset && g_hidl.device) {
		hidl_ref(g_hidl.device, 0);
		g_hidl.device = NULL;
	}
	if (!g_hidl.ready) {
		void *hc = dlopen("/vendor/lib64/android.hardware.audio.common@7.0.so", RTLD_NOW);
		void *hh = dlopen("/system/lib64/libhidlbase.so", RTLD_NOW);
		void *hf = dlopen("/system/lib64/libfmq.so", RTLD_NOW);
		void *ha = dlopen("/vendor/lib64/android.hardware.audio@7.0.so", RTLD_NOW);
		(void)hc;
		if (hh && hf && ha) {
			g_hidl.get_svc = dlsym(ha, "_ZN7android8hardware5audio4V7_015IDevicesFactory10getServiceERKNSt3__112basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEEb");
			g_hidl.open_dev = dlsym(ha, "_ZN7android8hardware5audio4V7_018BpHwDevicesFactory10openDeviceERKNS0_11hidl_stringENSt3__18functionIFvNS2_6ResultERKNS_2spINS2_7IDeviceEEEEEE");
			g_hidl.open_in = dlsym(ha, "_ZN7android8hardware5audio4V7_010BpHwDevice15openInputStreamEiRKNS1_6common4V7_013DeviceAddressERKNS5_11AudioConfigERKNS0_8hidl_vecINS0_11hidl_stringEEERKNS5_12SinkMetadataENSt3__18functionIFvNS2_6ResultERKNS_2spINS2_9IStreamInEEESB_EEE");
			g_hidl.prep_read = dlsym(ha, "_ZN7android8hardware5audio4V7_012BpHwStreamIn17prepareForReadingEjjNSt3__18functionIFvNS2_6ResultERKNS0_12MQDescriptorINS2_9IStreamIn14ReadParametersELNS0_8MQFlavorE1EEERKNS7_IhLSA_1EEERKNS7_INS8_10ReadStatusELSA_1EEEiEEE");
			g_hidl.stream_close = dlsym(ha, "_ZN7android8hardware5audio4V7_012BpHwStreamIn5closeEv");
			g_hidl.inc_strong = dlsym(hh, "_ZNK7android7RefBase9incStrongEPKv");
			g_hidl.dec_strong = dlsym(hh, "_ZNK7android7RefBase9decStrongEPKv");
			g_hidl.nh_clone = dlsym(hh, "native_handle_clone");
			g_hidl.nh_close = dlsym(hh, "native_handle_close");
			g_hidl.nh_delete = dlsym(hh, "native_handle_delete");
			g_hidl.ef_create = dlsym(hf, "_ZN7android8hardware9EventFlag15createEventFlagEPNSt3__16atomicIjEEPPS1_");
			g_hidl.ef_delete = dlsym(hf, "_ZN7android8hardware9EventFlag15deleteEventFlagEPPS1_");
			g_hidl.ef_wake = dlsym(hf, "_ZN7android8hardware9EventFlag4wakeEj");
			g_hidl.ef_wait = dlsym(hf, "_ZN7android8hardware9EventFlag4waitEjPjlb");
			g_hidl.ready = g_hidl.get_svc && g_hidl.open_dev && g_hidl.open_in && g_hidl.prep_read &&
				       g_hidl.stream_close && g_hidl.inc_strong && g_hidl.dec_strong &&
				       g_hidl.nh_clone && g_hidl.nh_close && g_hidl.nh_delete &&
				       g_hidl.ef_create && g_hidl.ef_delete && g_hidl.ef_wake && g_hidl.ef_wait;
		}
	}
	if (g_hidl.ready && !g_hidl.device) {
		char s[24] = { 0 };
		s[0] = 7 << 1;
		memcpy(s + 1, "default", 8);
		typedef HidlSpRet (*GetFn)(const void *, uint8_t);
		g_hidl.factory = ((GetFn)(void *)g_hidl.get_svc)(s, 0).p;
		if (g_hidl.factory) {
			static const void *vt[8] = { NULL, NULL, fn_clone_ret, fn_clone_to, fn_destroy, fn_destroy, (void *)on_open_dev, NULL };
			HidlObjCb res = { -1, NULL };
			LibcxxFn cb = { .vt = vt, .ctx = &res };
			cb.f = &cb;
			HidlStr nm = { 0 };
			hidl_str_set(&nm, "primary");
			g_hidl.open_dev(g_hidl.factory, &nm, &cb);
			if (res.res == 0 && res.ptr)
				g_hidl.device = res.ptr;
		}
	}
	int ok = g_hidl.device != NULL;
	pthread_mutex_unlock(&g_hidl_mu);
	return ok ? 0 : -1;
}

typedef struct {
	void *stream;
	void *ef;
	FmqView q[3]; /* 0: cmd, 1: dat, 2: sts */
	uint32_t rate, channels, buffer_frames;
	uint64_t frames_read;
} HidlCap;

static int map_fmq(FmqView *v, const HidlGrantor *g, uint32_t n, HidlNh *nh)
{
	if (!nh || nh->numFds < 1 || n < 3)
		return -1;
	size_t max_end = 0;
	for (uint32_t i = 0; i < n; i++) {
		size_t end = (size_t)g[i].offset + (size_t)g[i].extent;
		if (end > max_end)
			max_end = end;
	}
	size_t sz = (max_end + 4095u) & ~4095u;
	void *m = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, nh->data[0], 0);
	if (m == MAP_FAILED)
		return -1;
	v->nh = nh;
	v->map = m;
	v->map_sz = sz;
	v->rptr = (volatile uint64_t *)((uint8_t *)m + g[0].offset);
	v->wptr = (volatile uint64_t *)((uint8_t *)m + g[1].offset);
	v->buf = (uint8_t *)m + g[2].offset;
	v->ext = g[2].extent;
	return 0;
}

static void hidl_cap_close(HidlCap *c)
{
	if (c->stream) {
		g_hidl.stream_close(c->stream);
		hidl_ref(c->stream, 0);
		c->stream = NULL;
	}
	if (c->ef)
		g_hidl.ef_delete(&c->ef);
	for (int i = 0; i < 3; i++) {
		if (c->q[i].map)
			munmap(c->q[i].map, c->q[i].map_sz);
		if (c->q[i].nh) {
			g_hidl.nh_close(c->q[i].nh);
			g_hidl.nh_delete(c->q[i].nh);
		}
	}
	memset(c, 0, sizeof(*c));
}

static int hidl_cap_open(HidlCap *c, uint32_t rate, uint32_t ch, uint32_t period_frames, uint32_t periods)
{
	memset(c, 0, sizeof(*c));
	if (hidl_ensure_device(0))
		return -ENODEV;
	const char *ch_str = ch == 1 ? "AUDIO_CHANNEL_IN_MONO" : "AUDIO_CHANNEL_IN_STEREO";
	uint32_t used_ch = ch == 1 ? 1 : 2;
	uint32_t used_rate = rate ? rate : 48000;
	uint32_t pframes = period_frames ? period_frames : (used_rate / 50);
	uint32_t fbytes = used_ch * 2;
	if (!periods)
		periods = 4;

	uint8_t devAddr[40] = { 0 };
	hidl_str_set((HidlStr *)(devAddr + 0), "AUDIO_DEVICE_IN_BUILTIN_MIC");
	hidl_str_set((HidlStr *)(devAddr + 24), "");

	uint8_t audioCfg[176] = { 0 };
	hidl_str_set((HidlStr *)(audioCfg + 0), "AUDIO_FORMAT_PCM_16_BIT");
	*(uint32_t *)(audioCfg + 16) = used_rate;
	hidl_str_set((HidlStr *)(audioCfg + 24), ch_str);

	uint8_t sinkTrack[104] = { 0 };
	uint8_t emptyDummy[8] = { 0 };
	hidl_str_set((HidlStr *)(sinkTrack + 0), "AUDIO_SOURCE_MIC");
	*(float *)(sinkTrack + 16) = 1.0f;
	hidl_str_set((HidlStr *)(sinkTrack + 0x48), ch_str);
	*(void **)(sinkTrack + 0x58) = emptyDummy;

	HidlVec flagsVec = { emptyDummy, 0, 0, { 0 } };
	HidlVec sinkMeta = { sinkTrack, 1, 0, { 0 } };
	static const void *vt_in[8] = { NULL, NULL, fn_clone_ret, fn_clone_to, fn_destroy, fn_destroy, (void *)on_open_in, NULL };
	HidlObjCb inRes = { -1, NULL };
	LibcxxFn cb_in = { .vt = vt_in, .ctx = &inRes };
	cb_in.f = &cb_in;
	HidlRet ret = g_hidl.open_in(g_hidl.device, 1, devAddr, audioCfg, &flagsVec, &sinkMeta, &cb_in);
	if ((int32_t)ret.w[0] != 0) {
		/* retry once in case android.hardware.audio.service_64 restarted */
		if (hidl_ensure_device(1) == 0)
			ret = g_hidl.open_in(g_hidl.device, 1, devAddr, audioCfg, &flagsVec, &sinkMeta, &cb_in);
	}
	if ((int32_t)ret.w[0] != 0 || inRes.res != 0 || !inRes.ptr)
		return -EIO;
	c->stream = inRes.ptr;

	static const void *vt_prep[8] = { NULL, NULL, fn_clone_ret, fn_clone_to, fn_destroy, fn_destroy, (void *)on_prep_read, NULL };
	PrepCbRes prep = { .res = -1 };
	LibcxxFn cb_prep = { .vt = vt_prep, .ctx = &prep };
	cb_prep.f = &cb_prep;
	uint32_t cap_frames = pframes * periods;
	ret = g_hidl.prep_read(c->stream, fbytes, cap_frames, &cb_prep);
	if ((int32_t)ret.w[0] != 0 || prep.res != 0 ||
	    map_fmq(&c->q[0], prep.g[0], prep.n[0], prep.nh[0]) ||
	    map_fmq(&c->q[1], prep.g[1], prep.n[1], prep.nh[1]) ||
	    map_fmq(&c->q[2], prep.g[2], prep.n[2], prep.nh[2]) ||
	    prep.n[1] < 4 ||
	    g_hidl.ef_create((uint32_t *)(c->q[1].map + prep.g[1][3].offset), &c->ef) != 0) {
		for (int i = 0; i < 3; i++) {
			if (!c->q[i].nh && prep.nh[i]) {
				g_hidl.nh_close(prep.nh[i]);
				g_hidl.nh_delete(prep.nh[i]);
			}
		}
		hidl_cap_close(c);
		return -EIO;
	}
	c->rate = used_rate;
	c->channels = used_ch;
	c->buffer_frames = (uint32_t)(c->q[1].ext / fbytes);
	return 0;
}

static int32_t hidl_cap_read(HidlCap *c, uint8_t *dst, int32_t frames)
{
	uint32_t fbytes = c->channels * 2;
	size_t want = (size_t)frames * fbytes, done = 0;
	while (done < want) {
		size_t chunk = want - done;
		if (chunk > c->q[1].ext)
			chunk = (size_t)c->q[1].ext;
		uint64_t cw = __atomic_load_n(c->q[0].wptr, __ATOMIC_ACQUIRE);
		uint8_t *cp = c->q[0].buf + (cw % c->q[0].ext);
		*(uint32_t *)(cp + 0) = 0; /* ReadCommand::READ */
		*(uint32_t *)(cp + 4) = 0;
		*(uint64_t *)(cp + 8) = chunk;
		__atomic_store_n(c->q[0].wptr, cw + 16, __ATOMIC_RELEASE);
		g_hidl.ef_wake(c->ef, 0x2);

		uint32_t st = 0;
		int wr;
		do {
			wr = g_hidl.ef_wait(c->ef, 0x1, &st, 2000000000LL, 0);
		} while ((wr == -11 || wr == -4) && !(st & 0x1));
		if (!(st & 0x1))
			return done ? (int32_t)(done / fbytes) : -ETIMEDOUT;

		uint64_t sr = __atomic_load_n(c->q[2].rptr, __ATOMIC_ACQUIRE);
		uint64_t sw = __atomic_load_n(c->q[2].wptr, __ATOMIC_ACQUIRE);
		if (sw < sr + 24)
			return done ? (int32_t)(done / fbytes) : -EIO;
		uint8_t *sp = c->q[2].buf + (sr % c->q[2].ext);
		int32_t retval = *(int32_t *)(sp + 0);
		uint64_t got = *(uint64_t *)(sp + 8);
		__atomic_store_n(c->q[2].rptr, sr + 24, __ATOMIC_RELEASE);
		if (retval != 0)
			return done ? (int32_t)(done / fbytes) : -EIO;

		uint64_t dr = __atomic_load_n(c->q[1].rptr, __ATOMIC_ACQUIRE);
		uint64_t dw = __atomic_load_n(c->q[1].wptr, __ATOMIC_ACQUIRE);
		uint64_t avail = dw - dr;
		if (got > avail) got = avail;
		if (got > chunk) got = chunk;
		uint64_t pos = dr % c->q[1].ext;
		uint64_t first = c->q[1].ext - pos;
		if (first > got) first = got;
		memcpy(dst + done, c->q[1].buf + pos, first);
		if (got > first)
			memcpy(dst + done + first, c->q[1].buf, got - first);
		__atomic_store_n(c->q[1].rptr, dr + got, __ATOMIC_RELEASE);
		done += (size_t)got;
		if (got == 0)
			break;
	}
	c->frames_read += done / fbytes;
	return (int32_t)(done / fbytes);
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
	va_list ap;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(stderr, "[%ld.%03ld] hmos-audio ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static int full_io(int fd, void *buf, size_t len, int rd)
{
	char *p = buf;
	while (len) {
		ssize_t n = rd ? recv(fd, p, len, 0) : send(fd, p, len, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/*
 * Call audio (control connections, dir 2). One UI's audio HAL (Samsung's AudioReach HAL) starts the
 * VoiceMMode1 session itself when the mode becomes IN_CALL and the primary output is routed; One UI's
 * telephony normally asks for that through AudioManager.setMode, but its framework is stopped in a session.
 * audioserver's AudioSystem::setPhoneState does both (AudioFlinger::setMode + the policy's call routing),
 * and audioserver lets uid 0 change settings (PermissionCache allows root).
 */
typedef int (*set_phone_state_fn)(int mode, uint32_t uid);
typedef int (*set_force_use_fn)(int usage, int config);
typedef int (*set_voice_volume_fn)(float volume);
typedef int (*mute_mic_fn)(bool mute);
static struct {
	int looked_up;
	set_phone_state_fn set_phone_state;
	set_force_use_fn set_force_use;
	set_voice_volume_fn set_voice_volume;
	mute_mic_fn mute_mic;
	int active;
	int force;
	float volume;
} g_call = { .volume = -1.f };
static pthread_mutex_t g_call_mu = PTHREAD_MUTEX_INITIALIZER;

#define AUDIO_MODE_NORMAL 0
#define AUDIO_MODE_IN_CALL 2
#define FORCE_FOR_COMMUNICATION 0
#define FORCE_NONE 0
#define FORCE_SPEAKER 1
#define FORCE_BT_SCO 3
#define AID_RADIO 1001
#define VDI_PIN_SPEAKER 0x1u
#define VDI_PIN_BT_SCO 0x40u

static void call_lookup(void)
{
	static const char *const libs[] = { "libaudiobase.so", "libaudioclient.so" };
	if (g_call.looked_up)
		return;
	g_call.looked_up = 1;
	for (size_t l = 0; l < 2 && !g_call.set_phone_state; l++) {
		void *h = dlopen(libs[l], RTLD_NOW);
		if (!h)
			continue;
		g_call.set_phone_state = (set_phone_state_fn)dlsym(h, "_ZN7android11AudioSystem13setPhoneStateE12audio_mode_tj");
		g_call.set_force_use = (set_force_use_fn)dlsym(
			h, "_ZN7android11AudioSystem11setForceUseE24audio_policy_force_use_t25audio_policy_forced_cfg_t");
		g_call.set_voice_volume = (set_voice_volume_fn)dlsym(h, "_ZN7android11AudioSystem14setVoiceVolumeEf");
		g_call.mute_mic = (mute_mic_fn)dlsym(h, "_ZN7android11AudioSystem14muteMicrophoneEb");
	}
	logf_("call: AudioSystem setPhoneState %s, setForceUse %s, setVoiceVolume %s, muteMicrophone %s",
	      g_call.set_phone_state ? "ok" : "MISSING", g_call.set_force_use ? "ok" : "MISSING",
	      g_call.set_voice_volume ? "ok" : "MISSING", g_call.mute_mic ? "ok" : "MISSING");
}

/* the policy sets the voice volume from its own (One UI's) VOICE_CALL index when it routes the call: ours
 * goes again once the routing has settled */
static void *call_volume_later(void *arg)
{
	(void)arg;
	usleep(600000);
	pthread_mutex_lock(&g_call_mu);
	if (g_call.active && g_call.set_voice_volume && g_call.volume >= 0.f)
		g_call.set_voice_volume(g_call.volume);
	pthread_mutex_unlock(&g_call_mu);
	return NULL;
}

static int call_set(int active, uint32_t pin, float volume, int mute)
{
	int st = 0;
	pthread_mutex_lock(&g_call_mu);
	call_lookup();
	if (!g_call.set_phone_state) {
		pthread_mutex_unlock(&g_call_mu);
		return -ENOSYS;
	}
	int force = pin == VDI_PIN_SPEAKER ? FORCE_SPEAKER : pin == VDI_PIN_BT_SCO ? FORCE_BT_SCO : FORCE_NONE;
	if (volume > 1.f)
		volume = 1.f;
	if (active) {
		if (g_call.set_force_use && (!g_call.active || force != g_call.force)) {
			int r = g_call.set_force_use(FORCE_FOR_COMMUNICATION, force);
			logf_("call: force use for communication -> %d: %d", force, r);
		}
		if (!g_call.active) {
			st = g_call.set_phone_state(AUDIO_MODE_IN_CALL, AID_RADIO);
			logf_("call: phone state IN_CALL (pin 0x%x): %d", pin, st);
		}
		if (g_call.set_voice_volume && volume >= 0.f) {
			g_call.set_voice_volume(volume);
			g_call.volume = volume;
		}
		g_call.active = 1;
		g_call.force = force;
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		pthread_create(&t, &at, call_volume_later, NULL);
		pthread_attr_destroy(&at);
	} else if (g_call.active) {
		st = g_call.set_phone_state(AUDIO_MODE_NORMAL, AID_RADIO);
		if (g_call.set_force_use)
			g_call.set_force_use(FORCE_FOR_COMMUNICATION, FORCE_NONE);
		logf_("call: phone state NORMAL: %d", st);
		g_call.active = 0;
		g_call.force = FORCE_NONE;
	}
	if (g_call.mute_mic)
		g_call.mute_mic(active && mute);
	pthread_mutex_unlock(&g_call_mu);
	return st;
}

/* hmos-audio ending in the middle of a call must not leave One UI in IN_CALL */
static void call_reset(void)
{
	if (g_call.active && g_call.set_phone_state) {
		g_call.set_phone_state(AUDIO_MODE_NORMAL, AID_RADIO);
		if (g_call.set_force_use)
			g_call.set_force_use(FORCE_FOR_COMMUNICATION, FORCE_NONE);
		if (g_call.mute_mic)
			g_call.mute_mic(false);
		g_call.active = 0;
	}
}

static void control_client(int fd)
{
	int32_t rep[4] = { 0, 0, 0, 0 };
	if (full_io(fd, rep, sizeof(rep), 0))
		return;
	for (;;) {
		uint32_t h[2];
		if (full_io(fd, h, sizeof(h), 1))
			break;
		if (h[0] == 5 && h[1] == 16) { /* VOICE {active, pin, volume bits, mute} */
			uint32_t v[4];
			if (full_io(fd, v, sizeof(v), 1))
				break;
			float vol;
			memcpy(&vol, &v[2], sizeof(vol));
			int32_t st = call_set(v[0] != 0, v[1], vol, v[3] != 0);
			if (full_io(fd, &st, sizeof(st), 0))
				break;
		} else {
			break;
		}
	}
}

static void *client(void *arg)
{
	int fd = (int)(intptr_t)arg;
	uint32_t req[7];
	int32_t rep[4] = { -EINVAL, 0, 0, 0 };
	AAudioStreamBuilder *b = NULL;
	AAudioStream *s = NULL;
	HidlCap hcap = { 0 };
	int use_hidl = 0;
	char *buf = NULL;

	if (full_io(fd, req, sizeof(req), 1) || req[0] != MAGIC)
		goto out;
	if (req[1] == 2) {
		control_client(fd);
		goto out;
	}
	int input = req[1] == 1;
	if (input) {
		if (hidl_cap_open(&hcap, req[2], req[3], req[4], req[5]) != 0) {
			logf_("input stream %u Hz %u ch: HIDL open failed", req[2], req[3]);
			rep[0] = -EIO;
			goto reply;
		}
		use_hidl = 1;
		rep[0] = 0;
		rep[1] = (int32_t)hcap.rate;
		rep[2] = (int32_t)hcap.channels;
		rep[3] = (int32_t)hcap.buffer_frames;
		logf_("input stream (HIDL7): %d Hz, %d ch, buffer %d frames", rep[1], rep[2], rep[3]);
		goto reply;
	}
	if (AAudio_createStreamBuilder(&b) != AAUDIO_OK)
		goto reply;
	AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
	AAudioStreamBuilder_setSampleRate(b, (int32_t)req[2]);
	AAudioStreamBuilder_setChannelCount(b, (int32_t)req[3]);
	AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
	AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
	/* small periods: a low-latency stream (system sounds, UI clicks); the rest goes to deep buffer */
	AAudioStreamBuilder_setPerformanceMode(b, req[4] && req[4] * 1000 / (req[2] ? req[2] : 48000) < 10
						     ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY
						     : AAUDIO_PERFORMANCE_MODE_NONE);
	if (req[4] && req[5])
		AAudioStreamBuilder_setBufferCapacityInFrames(b, (int32_t)(req[4] * req[5]));
	AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
	aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
	if (r != AAUDIO_OK) {
		logf_("output stream %u Hz %u ch: open failed: %s", req[2], req[3],
		      AAudio_convertResultToText(r));
		rep[0] = -EIO;
		goto reply;
	}
	r = AAudioStream_requestStart(s);
	if (r != AAUDIO_OK) {
		logf_("start failed: %s", AAudio_convertResultToText(r));
		rep[0] = -EIO;
		goto reply;
	}
	rep[0] = 0;
	rep[1] = AAudioStream_getSampleRate(s);
	rep[2] = AAudioStream_getChannelCount(s);
	rep[3] = AAudioStream_getBufferCapacityInFrames(s);
	/* AAudio starts with a buffer of a couple of bursts; the guest's writes cross a socket and two schedulers,
	 * so use the whole capacity as headroom (the guest's own latency accounting reads rep[3]) */
	int32_t bsz = AAudioStream_setBufferSizeInFrames(s, rep[3]);
	/* the client thread feeds the stream: keep it ahead of One UI's ordinary work */
	setpriority(PRIO_PROCESS, (id_t)gettid(), -16);
	logf_("output stream: %d Hz, %d ch, buffer %d/%d frames (burst %d), %s", rep[1], rep[2], bsz, rep[3],
	      AAudioStream_getFramesPerBurst(s),
	      AAudioStream_getPerformanceMode(s) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "low latency" : "normal");
reply:
	if (full_io(fd, rep, sizeof(rep), 0) || rep[0])
		goto out;
	buf = malloc(MAX_CHUNK);
	if (!buf)
		goto out;
	size_t frame = (size_t)rep[2] * 2;
	for (;;) {
		uint32_t h[2];
		if (full_io(fd, h, sizeof(h), 1))
			break;
		if (h[0] == 1 && !use_hidl) { /* DATA: play */
			if (h[1] > MAX_CHUNK || full_io(fd, buf, h[1], 1))
				break;
			int32_t frames = (int32_t)(h[1] / frame), done = 0;
			while (done < frames) {
				aaudio_result_t w = AAudioStream_write(s, buf + done * frame, frames - done, 2000000000LL);
				if (w < 0) {
					logf_("write: %s", AAudio_convertResultToText(w));
					/* a disconnected stream (route change): drop the frames, keep the guest going */
					break;
				}
				done += w;
			}
		} else if (h[0] == 2 && use_hidl) { /* READ: record via HIDL@7.0 */
			int32_t frames = (int32_t)h[1];
			if ((size_t)frames * frame > MAX_CHUNK)
				frames = (int32_t)(MAX_CHUNK / frame);
			int32_t rd = hidl_cap_read(&hcap, (uint8_t *)buf, frames);
			uint32_t o[2] = { 1, rd > 0 ? (uint32_t)(rd * frame) : 0 };
			if (full_io(fd, o, sizeof(o), 0) || (o[1] && full_io(fd, buf, o[1], 0)))
				break;
		} else if (h[0] == 3) { /* TIME */
			struct { uint64_t frames; int64_t ns; } t;
			if (use_hidl) {
				t.frames = hcap.frames_read;
				t.ns = now_ns();
			} else {
				int64_t pos = 0, ns = 0;
				if (AAudioStream_getTimestamp(s, CLOCK_MONOTONIC, &pos, &ns) != AAUDIO_OK) {
					pos = AAudioStream_getFramesRead(s);
					ns = now_ns();
				}
				t.frames = pos > 0 ? (uint64_t)pos : 0;
				t.ns = ns;
			}
			if (full_io(fd, &t, sizeof(t), 0))
				break;
		} else {
			break;
		}
	}
out:
	free(buf);
	if (use_hidl)
		hidl_cap_close(&hcap);
	if (s) {
		AAudioStream_requestStop(s);
		AAudioStream_close(s);
	}
	if (b)
		AAudioStreamBuilder_delete(b);
	close(fd);
	return NULL;
}

/*
 * One UI's volume for the media stream. HarmonyOS applies its own volume to the PCM it sends, so One UI's
 * index for AUDIO_STREAM_MUSIC must be at its maximum: it is whatever the user left in One UI (often 0 on
 * the speaker, and then nothing is heard). One UI's AudioService is stopped in a session, so the index is
 * set here through libaudioclient's AudioSystem (audioserver lets uid 0 change settings: PermissionCache
 * allows root). The old indexes go back on SIGTERM; One UI's AudioService also re-applies its saved
 * volumes when the framework starts again.
 */
typedef int (*set_index_fn)(int stream, int index, uint32_t device);
typedef int (*set_index_muted_fn)(int stream, int index, bool muted, uint32_t device);
typedef int (*get_index_fn)(int stream, int *index, uint32_t device);
static set_index_fn set_old;
static set_index_muted_fn set_muted;
static const uint32_t vol_devices[] = {
	0x1, 0x2, 0x4, 0x8, 0x80, 0x100, 0x200, 0x4000, 0x4000000, 0x8000000, 0x20000000, 0x20000002,
};
#define NVOL (sizeof(vol_devices) / sizeof(vol_devices[0]))
static int vol_saved[NVOL];
#define STREAM_MUSIC 3

static int set_index(int stream, int index, uint32_t device)
{
	if (set_muted)
		return set_muted(stream, index, false, device);
	return set_old ? set_old(stream, index, device) : -1;
}

/* AudioSystem lives in libaudioclient up to Android 14; One UI 7 (Android 15) has it in libaudiobase, and
 * setStreamVolumeIndex takes a "muted" flag there */
static void volume_max(void)
{
	static const char *const libs[] = { "libaudiobase.so", "libaudioclient.so" };
	get_index_fn get_index = NULL;
	for (size_t l = 0; l < 2 && !get_index; l++) {
		void *h = dlopen(libs[l], RTLD_NOW);
		if (!h)
			continue;
		set_muted = (set_index_muted_fn)dlsym(
			h, "_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_tib15audio_devices_t");
		set_old = (set_index_fn)dlsym(
			h, "_ZN7android11AudioSystem20setStreamVolumeIndexE19audio_stream_type_ti15audio_devices_t");
		get_index = (get_index_fn)dlsym(
			h, "_ZN7android11AudioSystem20getStreamVolumeIndexE19audio_stream_type_tPi15audio_devices_t");
		if (!get_index || (!set_muted && !set_old)) {
			get_index = NULL;
			set_muted = NULL;
			set_old = NULL;
		}
	}
	if (!get_index) {
		logf_("volume: AudioSystem::set/getStreamVolumeIndex not found");
		return;
	}
	static const int tries[] = { 150, 100, 30, 25, 20, 15 };
	char done[256] = "";
	for (size_t i = 0; i < NVOL; i++) {
		vol_saved[i] = -1;
		int cur = -1;
		if (get_index(STREAM_MUSIC, &cur, vol_devices[i]) || cur < 0)
			continue;
		for (size_t t = 0; t < sizeof(tries) / sizeof(tries[0]); t++)
			if (set_index(STREAM_MUSIC, tries[t], vol_devices[i]) == 0) {
				vol_saved[i] = cur;
				size_t n = strlen(done);
				snprintf(done + n, sizeof(done) - n, " 0x%x:%d->%d", vol_devices[i], cur, tries[t]);
				break;
			}
	}
	logf_("volume: One UI's media index set to its maximum (device:old->new)%s", done[0] ? done : " none");
}

static void volume_restore(void)
{
	if (!set_muted && !set_old)
		return;
	for (size_t i = 0; i < NVOL; i++)
		if (vol_saved[i] >= 0)
			set_index(STREAM_MUSIC, vol_saved[i], vol_devices[i]);
	logf_("volume: One UI's media indexes restored");
}

static void *sig_thread(void *arg)
{
	sigset_t *set = arg;
	int sig = 0;
	sigwait(set, &sig);
	call_reset();
	volume_restore();
	_exit(0);
	return NULL;
}

int main(int argc, char **argv)
{
	const char *path = NULL;
	for (int i = 1; i + 1 < argc; i++)
		if (!strcmp(argv[i], "--socket"))
			path = argv[++i];
	if (!path) {
		fprintf(stderr, "usage: hmos-audio --socket PATH\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	static sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	sigaddset(&sigs, SIGHUP);
	pthread_sigmask(SIG_BLOCK, &sigs, NULL); /* every thread inherits it: only sig_thread takes them */
	pthread_t st;
	pthread_create(&st, NULL, sig_thread, &sigs);
	volume_max();
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	unlink(path);
	int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 8)) {
		logf_("%s: %s", path, strerror(errno));
		return 1;
	}
	chmod(path, 0666);
	logf_("listening on %s", path);
	for (;;) {
		int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		pthread_t t;
		pthread_attr_t at;
		pthread_attr_init(&at);
		pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
		if (pthread_create(&t, &at, client, (void *)(intptr_t)c))
			close(c);
		pthread_attr_destroy(&at);
	}
	return 0;
}

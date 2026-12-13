/*
 * Fingerprint bridge daemon running on One UI's side (prebuilt/runtime/bin/hmos-fp).
 * Connects to Android's android.hardware.biometrics.fingerprint.IFingerprint/default
 * AIDL vendor service via libbinder_ndk.so and serves HarmonyOS' fingerprint_auth_host
 * over /dev/hmos/fp.sock.
 */

#define _GNU_SOURCE
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../fp/fp_bridge.h"

#define FP_SERVICE_NAME     "android.hardware.biometrics.fingerprint.IFingerprint/default"
#define FP_CB_DESC          "android.hardware.biometrics.fingerprint.ISessionCallback"
#define HMOS_FLAG_CLEAR_BUF 0x10000000u

/* IFingerprint tx */
enum {
	TX_FP_GET_SENSOR_PROPS = FIRST_CALL_TRANSACTION + 0, /* 1 */
	TX_FP_CREATE_SESSION   = FIRST_CALL_TRANSACTION + 1, /* 2 */
};

/* ISession tx */
enum {
	TX_SESS_GEN_CHALLENGE   = FIRST_CALL_TRANSACTION + 0,  /* 1 */
	TX_SESS_REVOKE_CHALL    = FIRST_CALL_TRANSACTION + 1,  /* 2 */
	TX_SESS_ENROLL          = FIRST_CALL_TRANSACTION + 2,  /* 3 */
	TX_SESS_AUTHENTICATE    = FIRST_CALL_TRANSACTION + 3,  /* 4 */
	TX_SESS_ENUMERATE       = FIRST_CALL_TRANSACTION + 5,  /* 6 */
	TX_SESS_REMOVE          = FIRST_CALL_TRANSACTION + 6,  /* 7 */
	TX_SESS_CLOSE           = FIRST_CALL_TRANSACTION + 10, /* 11 */
	TX_SESS_PTR_DOWN        = FIRST_CALL_TRANSACTION + 11, /* 12 */
	TX_SESS_PTR_UP          = FIRST_CALL_TRANSACTION + 12, /* 13 */
	TX_SESS_UI_READY        = FIRST_CALL_TRANSACTION + 13, /* 14 */
};

/* ISessionCallback tx */
enum {
	TX_CB_CHALLENGE_GEN     = FIRST_CALL_TRANSACTION + 0,  /* 1 */
	TX_CB_CHALLENGE_REV     = FIRST_CALL_TRANSACTION + 1,  /* 2 */
	TX_CB_ACQUIRED          = FIRST_CALL_TRANSACTION + 2,  /* 3 */
	TX_CB_ERROR             = FIRST_CALL_TRANSACTION + 3,  /* 4 */
	TX_CB_ENROLL_PROGRESS   = FIRST_CALL_TRANSACTION + 4,  /* 5 */
	TX_CB_AUTH_OK           = FIRST_CALL_TRANSACTION + 5,  /* 6 */
	TX_CB_AUTH_FAIL         = FIRST_CALL_TRANSACTION + 6,  /* 7 */
	TX_CB_LOCKOUT_TIMED     = FIRST_CALL_TRANSACTION + 7,  /* 8 */
	TX_CB_LOCKOUT_PERM      = FIRST_CALL_TRANSACTION + 8,  /* 9 */
	TX_CB_LOCKOUT_CLEARED   = FIRST_CALL_TRANSACTION + 9,  /* 10 */
	TX_CB_INTERACTION       = FIRST_CALL_TRANSACTION + 10, /* 11 */
	TX_CB_ENUMERATED        = FIRST_CALL_TRANSACTION + 11, /* 12 */
	TX_CB_REMOVED           = FIRST_CALL_TRANSACTION + 12, /* 13 */
	TX_CB_AUTH_ID_GOT       = FIRST_CALL_TRANSACTION + 13, /* 14 */
	TX_CB_AUTH_ID_INV       = FIRST_CALL_TRANSACTION + 14, /* 15 */
	TX_CB_SESSION_CLOSED    = FIRST_CALL_TRANSACTION + 15, /* 16 */
};

static AIBinder *(*pAServiceManager_waitForService)(const char *);
static void (*pABinderProcess_setThreadPoolMaxThreadCount)(uint32_t);
static void (*pABinderProcess_startThreadPool)(void);
static void (*pAIBinder_markVintfStability)(AIBinder *);

static int g_kmsg_fd = -1;
static pthread_mutex_t g_wr_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cfd = -1;

static pthread_mutex_t g_hal_mu = PTHREAD_MUTEX_INITIALIZER;
static AIBinder *g_fp = NULL;
static AIBinder *g_session = NULL;
static AIBinder *g_cb = NULL;
static AIBinder *g_cancel = NULL;
static AIBinder_Class *g_cb_class = NULL;
static AIBinder_DeathRecipient *g_death = NULL;
static struct hmos_fp_sensor_info g_sensor = {
	.sensorId = 0,
	.sensorType = 3,
	.maxEnrollments = 4,
	.centerX = 500,
	.centerY = 815,
	.radius = 90,
};
static bool g_sensor_loaded = false;

static pthread_mutex_t g_chall_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_chall_cv = PTHREAD_COND_INITIALIZER;
static bool g_has_chall = false;
static int64_t g_chall = 0;

static void logf_(const char *fmt, ...)
{
	char msg[512], line[576];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (g_kmsg_fd < 0)
		g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (g_kmsg_fd >= 0) {
		int n = snprintf(line, sizeof(line), "hmos-fp: %s\n", msg);
		if (n > 0)
			(void)write(g_kmsg_fd, line, (size_t)n);
	}
	fprintf(stderr, "hmos-fp: %s\n", msg);
}

static int read_exact(int fd, void *buf, size_t n)
{
	uint8_t *p = (uint8_t *)buf;
	while (n) {
		ssize_t r = read(fd, p, n);
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return -1;
		}
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

static int write_exact(int fd, const void *buf, size_t n)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (n) {
		ssize_t w = write(fd, p, n);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return -1;
		}
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static void send_packet(uint32_t type, uint32_t seq, int32_t status,
			int32_t p1, int32_t p2, int64_t arg,
			const void *data, uint32_t len)
{
	struct hmos_fp_hdr h = {
		.magic = HMOS_FP_MAGIC,
		.type = type,
		.seq = seq,
		.status = status,
		.param1 = p1,
		.param2 = p2,
		.arg = arg,
		.len = len,
	};
	pthread_mutex_lock(&g_wr_mu);
	if (g_cfd >= 0) {
		if (write_exact(g_cfd, &h, sizeof(h)) != 0 ||
		    (len > 0 && write_exact(g_cfd, data, len) != 0)) {
			logf_("socket write failed: %s", strerror(errno));
		}
	}
	pthread_mutex_unlock(&g_wr_mu);
}

struct i32_ctx {
	int32_t *buf;
	int32_t len;
};

static bool i32_alloc(void *arrayData, int32_t length, int32_t **outBuffer)
{
	struct i32_ctx *ctx = (struct i32_ctx *)arrayData;
	if (length <= 0) {
		ctx->len = 0;
		*outBuffer = NULL;
		return length < 0 ? true : true;
	}
	if (length > 128)
		length = 128;
	ctx->buf = calloc((size_t)length, sizeof(int32_t));
	if (!ctx->buf)
		return false;
	ctx->len = length;
	*outBuffer = ctx->buf;
	return true;
}

/* ---- ISessionCallback implementation */

static void *cb_on_create(void *args) { return args; }
static void cb_on_destroy(void *userData) { (void)userData; }

static binder_status_t write_ok_status(AParcel *out)
{
	AStatus *ok = AStatus_newOk();
	binder_status_t st = AParcel_writeStatusHeader(out, ok);
	AStatus_delete(ok);
	return st;
}

static binder_status_t cb_on_transact(AIBinder *binder, transaction_code_t code,
				      const AParcel *in, AParcel *out)
{
	(void)binder;
	switch (code) {
	case TX_CB_CHALLENGE_GEN: {
		int64_t ch = 0;
		if (AParcel_readInt64(in, &ch) != STATUS_OK)
			return STATUS_BAD_VALUE;
		pthread_mutex_lock(&g_chall_mu);
		g_chall = ch;
		g_has_chall = true;
		pthread_cond_broadcast(&g_chall_cv);
		pthread_mutex_unlock(&g_chall_mu);
		send_packet(FP_MSG_CHALLENGE, 0, 0, 0, 0, ch, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_CHALLENGE_REV: {
		int64_t ch = 0;
		(void)AParcel_readInt64(in, &ch);
		return write_ok_status(out);
	}
	case TX_CB_ACQUIRED: {
		int8_t info = 0;
		int32_t vendor = 0;
		if (AParcel_readByte(in, &info) != STATUS_OK ||
		    AParcel_readInt32(in, &vendor) != STATUS_OK)
			return STATUS_BAD_VALUE;
		logf_("cb onAcquired info=%d vendor=%d", info, vendor);
		send_packet(FP_MSG_ACQUIRED, 0, 0, info, vendor, 0, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_ERROR: {
		int8_t err = 0;
		int32_t vendor = 0;
		if (AParcel_readByte(in, &err) != STATUS_OK ||
		    AParcel_readInt32(in, &vendor) != STATUS_OK)
			return STATUS_BAD_VALUE;
		logf_("cb onError err=%d vendor=%d", err, vendor);
		send_packet(FP_MSG_ERROR, 0, 0, err, vendor, 0, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_ENROLL_PROGRESS: {
		int32_t id = 0, rem = 0;
		if (AParcel_readInt32(in, &id) != STATUS_OK ||
		    AParcel_readInt32(in, &rem) != STATUS_OK)
			return STATUS_BAD_VALUE;
		logf_("cb onEnrollmentProgress id=%d remaining=%d", id, rem);
		send_packet(FP_MSG_ENROLL_PROGRESS, 0, 0, id, rem, 0, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_AUTH_OK: {
		int32_t id = 0;
		if (AParcel_readInt32(in, &id) != STATUS_OK)
			return STATUS_BAD_VALUE;
		logf_("cb onAuthenticationSucceeded id=%d", id);
		send_packet(FP_MSG_AUTH_OK, 0, 0, id, 0, 0, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_AUTH_FAIL:
		logf_("cb onAuthenticationFailed");
		send_packet(FP_MSG_AUTH_FAIL, 0, 0, 0, 0, 0, NULL, 0);
		return write_ok_status(out);
	case TX_CB_LOCKOUT_TIMED: {
		int64_t ms = 0;
		(void)AParcel_readInt64(in, &ms);
		send_packet(FP_MSG_LOCKOUT, 0, 0, 0, 0, ms, NULL, 0);
		return write_ok_status(out);
	}
	case TX_CB_LOCKOUT_PERM:
		send_packet(FP_MSG_LOCKOUT, 0, 0, 0, 0, -1, NULL, 0);
		return write_ok_status(out);
	case TX_CB_LOCKOUT_CLEARED:
		send_packet(FP_MSG_LOCKOUT_CLEARED, 0, 0, 0, 0, 0, NULL, 0);
		return write_ok_status(out);
	case TX_CB_INTERACTION:
		return write_ok_status(out);
	case TX_CB_ENUMERATED: {
		struct i32_ctx ctx = { .buf = NULL, .len = 0 };
		(void)AParcel_readInt32Array(in, &ctx, i32_alloc);
		logf_("cb onEnrollmentsEnumerated count=%d", ctx.len);
		send_packet(FP_MSG_ENUMERATED, 0, 0, ctx.len, 0, 0,
			    ctx.buf, (uint32_t)(ctx.len * (int32_t)sizeof(int32_t)));
		free(ctx.buf);
		return write_ok_status(out);
	}
	case TX_CB_REMOVED: {
		struct i32_ctx ctx = { .buf = NULL, .len = 0 };
		(void)AParcel_readInt32Array(in, &ctx, i32_alloc);
		logf_("cb onEnrollmentsRemoved count=%d", ctx.len);
		send_packet(FP_MSG_REMOVED, 0, 0, ctx.len, 0, 0,
			    ctx.buf, (uint32_t)(ctx.len * (int32_t)sizeof(int32_t)));
		free(ctx.buf);
		return write_ok_status(out);
	}
	case TX_CB_AUTH_ID_GOT:
	case TX_CB_AUTH_ID_INV: {
		int64_t id = 0;
		(void)AParcel_readInt64(in, &id);
		return write_ok_status(out);
	}
	case TX_CB_SESSION_CLOSED:
		logf_("cb onSessionClosed");
		return write_ok_status(out);
	default:
		return STATUS_UNKNOWN_TRANSACTION;
	}
}

static void on_fp_died(void *cookie)
{
	(void)cookie;
	pthread_mutex_lock(&g_hal_mu);
	logf_("IFingerprint binder died");
	if (g_cancel) { AIBinder_decStrong(g_cancel); g_cancel = NULL; }
	if (g_session) { AIBinder_decStrong(g_session); g_session = NULL; }
	if (g_fp) { AIBinder_decStrong(g_fp); g_fp = NULL; }
	g_sensor_loaded = false;
	pthread_mutex_unlock(&g_hal_mu);
}

static void parse_sensor_props(AIBinder *fp)
{
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(fp, &in) != STATUS_OK)
		return;
	if (AIBinder_transact(fp, TX_FP_GET_SENSOR_PROPS, &in, &out, HMOS_FLAG_CLEAR_BUF) != STATUS_OK || !out) {
		if (out)
			AParcel_delete(out);
		return;
	}
	AStatus *ast = NULL;
	if (AParcel_readStatusHeader(out, &ast) != STATUS_OK || !ast || !AStatus_isOk(ast)) {
		if (ast) AStatus_delete(ast);
		AParcel_delete(out);
		return;
	}
	AStatus_delete(ast);

	int32_t count = 0;
	if (AParcel_readInt32(out, &count) == STATUS_OK && count > 0) {
		int32_t present = 0;
		if (AParcel_readInt32(out, &present) == STATUS_OK && present != 0) {
			int32_t sp_start = AParcel_getDataPosition(out), sp_sz = 0;
			if (AParcel_readInt32(out, &sp_sz) == STATUS_OK && sp_sz >= 4) {
				int32_t cp_pres = 0;
				if (AParcel_readInt32(out, &cp_pres) == STATUS_OK && cp_pres != 0) {
					int32_t cp_start = AParcel_getDataPosition(out), cp_sz = 0;
					int32_t sid = 0, max_e = 4;
					int8_t strength = 0;
					if (AParcel_readInt32(out, &cp_sz) == STATUS_OK && cp_sz >= 4) {
						(void)AParcel_readInt32(out, &sid);
						(void)AParcel_readByte(out, &strength);
						(void)AParcel_readInt32(out, &max_e);
						g_sensor.sensorId = sid;
						if (max_e > 0)
							g_sensor.maxEnrollments = max_e;
						AParcel_setDataPosition(out, cp_start + cp_sz);
					}
				}
				int8_t stype = 3;
				if (AParcel_getDataPosition(out) - sp_start < sp_sz &&
				    AParcel_readByte(out, &stype) == STATUS_OK) {
					g_sensor.sensorType = stype;
				}
				AParcel_setDataPosition(out, sp_start + sp_sz);
				g_sensor_loaded = true;
			}
		}
	}
	AParcel_delete(out);
	logf_("sensorProps: sensorId=%d sensorType=%d maxEnroll=%d",
	      g_sensor.sensorId, g_sensor.sensorType, g_sensor.maxEnrollments);
}

static AIBinder *get_session(void)
{
	pthread_mutex_lock(&g_hal_mu);
	if (!g_fp) {
		AIBinder *b = pAServiceManager_waitForService(FP_SERVICE_NAME);
		if (b) {
			if (!g_death)
				g_death = AIBinder_DeathRecipient_new(on_fp_died);
			if (g_death)
				AIBinder_linkToDeath(b, g_death, NULL);
			g_fp = b;
			logf_("connected to %s", FP_SERVICE_NAME);
		}
	}
	if (g_fp && !g_sensor_loaded)
		parse_sensor_props(g_fp);

	if (g_fp && !g_session) {
		if (!g_cb) {
			g_cb = AIBinder_new(g_cb_class, NULL);
			if (g_cb && pAIBinder_markVintfStability)
				pAIBinder_markVintfStability(g_cb);
		}
		AParcel *in = NULL, *out = NULL;
		if (g_cb && AIBinder_prepareTransaction(g_fp, &in) == STATUS_OK) {
			AParcel_writeInt32(in, g_sensor.sensorId);
			AParcel_writeInt32(in, 0); /* userId = 0 */
			AParcel_writeStrongBinder(in, g_cb);
			if (AIBinder_transact(g_fp, TX_FP_CREATE_SESSION, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
				AStatus *ast = NULL;
				if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
					if (AStatus_isOk(ast)) {
						AIBinder *sb = NULL;
						if (AParcel_readStrongBinder(out, &sb) == STATUS_OK && sb) {
							g_session = sb;
							logf_("createSession(sensorId=%d, user=0) OK", g_sensor.sensorId);
						}
					} else {
						logf_("createSession status error ex=%d msg=%s",
						      AStatus_getExceptionCode(ast),
						      AStatus_getMessage(ast) ? AStatus_getMessage(ast) : "");
					}
					AStatus_delete(ast);
				}
			}
			if (out)
				AParcel_delete(out);
		}
	}
	AIBinder *ret = g_session;
	if (ret)
		AIBinder_incStrong(ret);
	pthread_mutex_unlock(&g_hal_mu);
	return ret;
}

static void set_cancel_binder(AIBinder *cb)
{
	pthread_mutex_lock(&g_hal_mu);
	if (g_cancel)
		AIBinder_decStrong(g_cancel);
	g_cancel = cb; /* takes caller's strong ref */
	pthread_mutex_unlock(&g_hal_mu);
}

static int simple_session_tx(transaction_code_t code)
{
	AIBinder *s = get_session();
	if (!s)
		return -1;
	AParcel *in = NULL, *out = NULL;
	int rc = -1;
	if (AIBinder_prepareTransaction(s, &in) == STATUS_OK) {
		if (AIBinder_transact(s, code, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
			AStatus *ast = NULL;
			if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
				rc = AStatus_isOk(ast) ? 0 : -1;
				AStatus_delete(ast);
			}
		}
	}
	if (out) AParcel_delete(out);
	AIBinder_decStrong(s);
	return rc;
}

static void write_hat(AParcel *in, int64_t challenge)
{
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	int64_t ms = (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
	uint8_t zero_mac[32] = {0};

	AParcel_writeInt32(in, 1); /* non-null HardwareAuthToken */
	int32_t hat_start = AParcel_getDataPosition(in);
	AParcel_writeInt32(in, 0); /* size placeholder */
	AParcel_writeInt64(in, challenge);
	AParcel_writeInt64(in, 0); /* userId */
	AParcel_writeInt64(in, 0); /* authenticatorId */
	AParcel_writeInt32(in, 1); /* HardwareAuthenticatorType::PASSWORD */

	AParcel_writeInt32(in, 1); /* non-null Timestamp */
	int32_t ts_start = AParcel_getDataPosition(in);
	AParcel_writeInt32(in, 0);
	AParcel_writeInt64(in, ms);
	int32_t ts_end = AParcel_getDataPosition(in);
	AParcel_setDataPosition(in, ts_start);
	AParcel_writeInt32(in, ts_end - ts_start);
	AParcel_setDataPosition(in, ts_end);

	AParcel_writeByteArray(in, (const int8_t *)zero_mac, sizeof(zero_mac));
	int32_t hat_end = AParcel_getDataPosition(in);
	AParcel_setDataPosition(in, hat_start);
	AParcel_writeInt32(in, hat_end - hat_start);
	AParcel_setDataPosition(in, hat_end);
}

static int handle_enroll(void)
{
	pthread_mutex_lock(&g_chall_mu);
	g_has_chall = false;
	pthread_mutex_unlock(&g_chall_mu);

	if (simple_session_tx(TX_SESS_GEN_CHALLENGE) != 0)
		return -1;

	struct timespec dl;
	clock_gettime(CLOCK_REALTIME, &dl);
	dl.tv_sec += 3;
	pthread_mutex_lock(&g_chall_mu);
	while (!g_has_chall) {
		if (pthread_cond_timedwait(&g_chall_cv, &g_chall_mu, &dl) == ETIMEDOUT)
			break;
	}
	int64_t ch = g_has_chall ? g_chall : 0;
	pthread_mutex_unlock(&g_chall_mu);

	AIBinder *s = get_session();
	if (!s)
		return -1;
	AParcel *in = NULL, *out = NULL;
	int rc = -1;
	if (AIBinder_prepareTransaction(s, &in) == STATUS_OK) {
		write_hat(in, ch);
		if (AIBinder_transact(s, TX_SESS_ENROLL, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
			AStatus *ast = NULL;
			if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
				if (AStatus_isOk(ast)) {
					AIBinder *cb = NULL;
					if (AParcel_readStrongBinder(out, &cb) == STATUS_OK && cb)
						set_cancel_binder(cb);
					rc = 0;
				} else {
					logf_("enroll() rejected: ex=%d msg=%s",
					      AStatus_getExceptionCode(ast),
					      AStatus_getMessage(ast) ? AStatus_getMessage(ast) : "");
				}
				AStatus_delete(ast);
			}
		}
	}
	if (out) AParcel_delete(out);
	AIBinder_decStrong(s);
	return rc;
}

static int handle_auth(int64_t op_id)
{
	AIBinder *s = get_session();
	if (!s)
		return -1;
	AParcel *in = NULL, *out = NULL;
	int rc = -1;
	if (AIBinder_prepareTransaction(s, &in) == STATUS_OK) {
		AParcel_writeInt64(in, op_id);
		if (AIBinder_transact(s, TX_SESS_AUTHENTICATE, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
			AStatus *ast = NULL;
			if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
				if (AStatus_isOk(ast)) {
					AIBinder *cb = NULL;
					if (AParcel_readStrongBinder(out, &cb) == STATUS_OK && cb)
						set_cancel_binder(cb);
					rc = 0;
				}
				AStatus_delete(ast);
			}
		}
	}
	if (out) AParcel_delete(out);
	AIBinder_decStrong(s);
	return rc;
}

static int handle_cancel(void)
{
	pthread_mutex_lock(&g_hal_mu);
	AIBinder *cb = g_cancel;
	g_cancel = NULL;
	pthread_mutex_unlock(&g_hal_mu);
	if (!cb)
		return 0;
	AParcel *in = NULL, *out = NULL;
	if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK)
		(void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION, &in, &out, FLAG_ONEWAY);
	if (out) AParcel_delete(out);
	AIBinder_decStrong(cb);
	return 0;
}

static int handle_remove(const int32_t *ids, uint32_t count)
{
	AIBinder *s = get_session();
	if (!s)
		return -1;
	AParcel *in = NULL, *out = NULL;
	int rc = -1;
	if (AIBinder_prepareTransaction(s, &in) == STATUS_OK) {
		AParcel_writeInt32Array(in, ids, (int32_t)count);
		if (AIBinder_transact(s, TX_SESS_REMOVE, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
			AStatus *ast = NULL;
			if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
				rc = AStatus_isOk(ast) ? 0 : -1;
				AStatus_delete(ast);
			}
		}
	}
	if (out) AParcel_delete(out);
	AIBinder_decStrong(s);
	return rc;
}

static int handle_pointer(int down, int32_t x, int32_t y)
{
	AIBinder *s = get_session();
	if (!s)
		return -1;
	AParcel *in = NULL, *out = NULL;
	int rc = -1;
	if (AIBinder_prepareTransaction(s, &in) == STATUS_OK) {
		if (down) {
			AParcel_writeInt32(in, 0);
			AParcel_writeInt32(in, x);
			AParcel_writeInt32(in, y);
			AParcel_writeFloat(in, 8.0f);
			AParcel_writeFloat(in, 8.0f);
		} else {
			AParcel_writeInt32(in, 0);
		}
		if (AIBinder_transact(s, down ? TX_SESS_PTR_DOWN : TX_SESS_PTR_UP,
				      &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
			AStatus *ast = NULL;
			if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
				rc = AStatus_isOk(ast) ? 0 : -1;
				AStatus_delete(ast);
			}
		}
	}
	if (out) AParcel_delete(out);
	AIBinder_decStrong(s);
	return rc;
}

static void serve_client(int cfd)
{
	uint8_t *payload = NULL;
	uint32_t cap = 0;

	pthread_mutex_lock(&g_wr_mu);
	g_cfd = cfd;
	pthread_mutex_unlock(&g_wr_mu);

	for (;;) {
		struct hmos_fp_hdr h;
		if (read_exact(cfd, &h, sizeof(h)) != 0)
			break;
		if (h.magic != HMOS_FP_MAGIC || h.len > (64 * 1024))
			break;
		if (h.len > cap) {
			uint8_t *np = realloc(payload, h.len);
			if (!np)
				break;
			payload = np;
			cap = h.len;
		}
		if (h.len > 0 && read_exact(cfd, payload, h.len) != 0)
			break;

		int32_t st = 0;
		switch (h.type) {
		case FP_CMD_PING: {
			AIBinder *s = get_session();
			st = s ? 0 : -1;
			if (s) AIBinder_decStrong(s);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0,
				    &g_sensor, st == 0 ? (uint32_t)sizeof(g_sensor) : 0);
			break;
		}
		case FP_CMD_ENROLL:
			st = handle_enroll();
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_AUTH:
			st = handle_auth(h.arg);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_CANCEL:
			st = handle_cancel();
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_ENUMERATE:
			st = simple_session_tx(TX_SESS_ENUMERATE);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_REMOVE:
			st = handle_remove((const int32_t *)payload, h.len / (uint32_t)sizeof(int32_t));
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_UI_READY:
			st = simple_session_tx(TX_SESS_UI_READY);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_PTR_DOWN:
			st = handle_pointer(1, h.param1, h.param2);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		case FP_CMD_PTR_UP:
			st = handle_pointer(0, 0, 0);
			send_packet(FP_MSG_REPLY, h.seq, st, 0, 0, 0, NULL, 0);
			break;
		default:
			send_packet(FP_MSG_REPLY, h.seq, -1, 0, 0, 0, NULL, 0);
			break;
		}
	}

	pthread_mutex_lock(&g_wr_mu);
	if (g_cfd == cfd)
		g_cfd = -1;
	pthread_mutex_unlock(&g_wr_mu);

	(void)handle_cancel();
	free(payload);
	close(cfd);
}

int main(int argc, char **argv)
{
	const char *sock_path = HMOS_FP_SOCK_PATH;
	for (int i = 1; i + 1 < argc; i++) {
		if (!strcmp(argv[i], "--socket"))
			sock_path = argv[++i];
	}

	signal(SIGPIPE, SIG_IGN);

	void *lb = dlopen("libbinder_ndk.so", RTLD_NOW | RTLD_GLOBAL);
	if (!lb) {
		logf_("dlopen libbinder_ndk.so: %s", dlerror());
		return 1;
	}
	pAServiceManager_waitForService = dlsym(lb, "AServiceManager_waitForService");
	pABinderProcess_setThreadPoolMaxThreadCount = dlsym(lb, "ABinderProcess_setThreadPoolMaxThreadCount");
	pABinderProcess_startThreadPool = dlsym(lb, "ABinderProcess_startThreadPool");
	pAIBinder_markVintfStability = dlsym(lb, "AIBinder_markVintfStability");
	if (!pAServiceManager_waitForService || !pABinderProcess_startThreadPool) {
		logf_("missing binder_ndk symbols");
		return 1;
	}
	if (pABinderProcess_setThreadPoolMaxThreadCount)
		pABinderProcess_setThreadPoolMaxThreadCount(2);
	pABinderProcess_startThreadPool();

	g_cb_class = AIBinder_Class_define(FP_CB_DESC, cb_on_create, cb_on_destroy, cb_on_transact);
	if (!g_cb_class) {
		logf_("AIBinder_Class_define failed");
		return 1;
	}

	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", sock_path);
	unlink(sock_path);
	int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 4)) {
		logf_("%s: %s", sock_path, strerror(errno));
		return 1;
	}
	chmod(sock_path, 0666);
	logf_("listening on %s", sock_path);

	for (;;) {
		int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		logf_("guest client connected");
		serve_client(c);
		logf_("guest client disconnected");
	}
	return 0;
}

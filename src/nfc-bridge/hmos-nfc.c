/*
 * NFC bridge daemon running on One UI's side (prebuilt/runtime/bin/hmos-nfc).
 * Connects to Android's android.hardware.nfc.INfc/default AIDL vendor service
 * via libbinder_ndk.so and serves HarmonyOS' nfc_host over /dev/hmos/nfc.sock.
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
#include <unistd.h>

#include "../nfc/nfc_bridge.h"

#define NFC_SERVICE_NAME    "android.hardware.nfc.INfc/default"
#define NFC_IFACE_DESC      "android.hardware.nfc.INfc"
#define NFC_CB_DESC         "android.hardware.nfc.INfcClientCallback"
#define HMOS_FLAG_CLEAR_BUF 0x10000000u

/* INfc AIDL transaction codes */
enum {
	TX_NFC_OPEN          = FIRST_CALL_TRANSACTION + 0, /* 1 */
	TX_NFC_CLOSE         = FIRST_CALL_TRANSACTION + 1, /* 2 */
	TX_NFC_CORE_INIT     = FIRST_CALL_TRANSACTION + 2, /* 3 */
	TX_NFC_FACTORY_RESET = FIRST_CALL_TRANSACTION + 3, /* 4 */
	TX_NFC_GET_CONFIG    = FIRST_CALL_TRANSACTION + 4, /* 5 */
	TX_NFC_POWER_CYCLE   = FIRST_CALL_TRANSACTION + 5, /* 6 */
	TX_NFC_PRE_DISCOVER  = FIRST_CALL_TRANSACTION + 6, /* 7 */
	TX_NFC_WRITE         = FIRST_CALL_TRANSACTION + 7, /* 8 */
};

/* INfcClientCallback AIDL transaction codes */
enum {
	TX_CB_SEND_DATA  = FIRST_CALL_TRANSACTION + 0, /* 1 */
	TX_CB_SEND_EVENT = FIRST_CALL_TRANSACTION + 1, /* 2 */
};

static AIBinder *(*pAServiceManager_waitForService)(const char *);
static void (*pABinderProcess_setThreadPoolMaxThreadCount)(uint32_t);
static void (*pABinderProcess_startThreadPool)(void);
static void (*pAIBinder_markVintfStability)(AIBinder *);

static int g_kmsg_fd = -1;
static pthread_mutex_t g_wr_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_cfd = -1;

static pthread_mutex_t g_hal_mu = PTHREAD_MUTEX_INITIALIZER;
static AIBinder *g_nfc = NULL;
static AIBinder *g_cb = NULL;
static AIBinder_DeathRecipient *g_death = NULL;
static AIBinder_Class *g_cb_class = NULL;
static bool g_nfc_open = false;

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
		int n = snprintf(line, sizeof(line), "hmos-nfc: %s\n", msg);
		if (n > 0)
			(void)write(g_kmsg_fd, line, (size_t)n);
	}
	fprintf(stderr, "hmos-nfc: %s\n", msg);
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

static void send_packet(uint32_t type, uint32_t seq, int32_t status, const void *data, uint32_t len)
{
	struct hmos_nfc_hdr h = {
		.magic = HMOS_NFC_MAGIC,
		.type = type,
		.seq = seq,
		.status = status,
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

struct byte_buf_ctx {
	uint8_t *buf;
	int32_t len;
	int32_t cap;
};

static bool byte_vec_alloc(void *arrayData, int32_t length, int8_t **outBuffer)
{
	struct byte_buf_ctx *ctx = (struct byte_buf_ctx *)arrayData;
	if (length < 0) {
		ctx->len = 0;
		*outBuffer = NULL;
		return true;
	}
	if (length > ctx->cap) {
		uint8_t *nb = realloc(ctx->buf, (size_t)length);
		if (!nb)
			return false;
		ctx->buf = nb;
		ctx->cap = length;
	}
	ctx->len = length;
	*outBuffer = (int8_t *)ctx->buf;
	return true;
}

/* ---- INfcClientCallback implementation */

static void *cb_on_create(void *args)
{
	return args;
}

static void cb_on_destroy(void *userData)
{
	(void)userData;
}

static binder_status_t cb_on_transact(AIBinder *binder, transaction_code_t code,
				      const AParcel *in, AParcel *out)
{
	(void)binder;
	if (code == TX_CB_SEND_DATA) {
		struct byte_buf_ctx ctx = { .buf = NULL, .len = 0, .cap = 0 };
		binder_status_t st = AParcel_readByteArray(in, &ctx, byte_vec_alloc);
		if (st != STATUS_OK) {
			free(ctx.buf);
			return st;
		}
		if (ctx.len > 0)
			send_packet(NFC_MSG_DATA, 0, 0, ctx.buf, (uint32_t)ctx.len);
		free(ctx.buf);
		AStatus *ok = AStatus_newOk();
		st = AParcel_writeStatusHeader(out, ok);
		AStatus_delete(ok);
		return st;
	}
	if (code == TX_CB_SEND_EVENT) {
		int32_t event = 0, status = 0;
		binder_status_t st = AParcel_readInt32(in, &event);
		if (st == STATUS_OK)
			st = AParcel_readInt32(in, &status);
		if (st != STATUS_OK)
			return st;
		logf_("cb event=%d status=%d", event, status);
		send_packet(NFC_MSG_EVENT, (uint32_t)event, status, NULL, 0);
		AStatus *ok = AStatus_newOk();
		st = AParcel_writeStatusHeader(out, ok);
		AStatus_delete(ok);
		return st;
	}
	return STATUS_UNKNOWN_TRANSACTION;
}

/* ---- Binder HAL helpers */

static void on_nfc_died(void *cookie)
{
	(void)cookie;
	pthread_mutex_lock(&g_hal_mu);
	logf_("INfc binder died");
	if (g_nfc) {
		AIBinder_decStrong(g_nfc);
		g_nfc = NULL;
	}
	g_nfc_open = false;
	pthread_mutex_unlock(&g_hal_mu);
	/* Notify guest controller with ERROR (6) + ERR_TRANSPORT (2) if connected */
	send_packet(NFC_MSG_EVENT, 6, 2, NULL, 0);
}

static AIBinder *get_nfc_binder(void)
{
	pthread_mutex_lock(&g_hal_mu);
	if (!g_nfc) {
		AIBinder *b = pAServiceManager_waitForService(NFC_SERVICE_NAME);
		if (b) {
			if (!g_death)
				g_death = AIBinder_DeathRecipient_new(on_nfc_died);
			if (g_death)
				AIBinder_linkToDeath(b, g_death, NULL);
			g_nfc = b;
			logf_("connected to %s", NFC_SERVICE_NAME);
		} else {
			logf_("waitForService(%s) returned NULL", NFC_SERVICE_NAME);
		}
	}
	AIBinder *ret = g_nfc;
	if (ret)
		AIBinder_incStrong(ret);
	pthread_mutex_unlock(&g_hal_mu);
	return ret;
}

static int32_t status_to_nfc_status(const AStatus *ast)
{
	if (AStatus_isOk(ast))
		return 0; /* OK */
	int32_t ex = AStatus_getExceptionCode(ast);
	if (ex == EX_SERVICE_SPECIFIC) {
		int32_t code = AStatus_getServiceSpecificError(ast);
		return code > 0 ? code : 1;
	}
	logf_("AIDL error: ex=%d err=%d msg=%s", ex, AStatus_getStatus(ast),
	      AStatus_getMessage(ast) ? AStatus_getMessage(ast) : "");
	return 1; /* FAILED */
}

static int32_t nfc_transact_simple(AIBinder *nfc, transaction_code_t code,
				   int has_i32_arg, int32_t i32_arg,
				   AParcel **out_keep)
{
	AParcel *in = NULL, *out = NULL;
	binder_status_t bst = AIBinder_prepareTransaction(nfc, &in);
	if (bst != STATUS_OK)
		return 1;
	if (has_i32_arg) {
		bst = AParcel_writeInt32(in, i32_arg);
		if (bst != STATUS_OK) {
			AParcel_delete(in);
			return 1;
		}
	}
	bst = AIBinder_transact(nfc, code, &in, &out, HMOS_FLAG_CLEAR_BUF);
	if (bst != STATUS_OK || !out) {
		if (out)
			AParcel_delete(out);
		return 1;
	}
	AStatus *ast = NULL;
	bst = AParcel_readStatusHeader(out, &ast);
	if (bst != STATUS_OK || !ast) {
		if (ast)
			AStatus_delete(ast);
		AParcel_delete(out);
		return 1;
	}
	int32_t nfc_st = status_to_nfc_status(ast);
	AStatus_delete(ast);
	if (nfc_st == 0 && out_keep) {
		*out_keep = out;
	} else {
		AParcel_delete(out);
	}
	return nfc_st;
}

static int32_t handle_open(void)
{
	AIBinder *nfc = get_nfc_binder();
	if (!nfc)
		return 1;

	pthread_mutex_lock(&g_hal_mu);
	if (!g_cb) {
		g_cb = AIBinder_new(g_cb_class, NULL);
		if (g_cb && pAIBinder_markVintfStability)
			pAIBinder_markVintfStability(g_cb);
	}
	AIBinder *cb = g_cb;
	if (cb)
		AIBinder_incStrong(cb);
	pthread_mutex_unlock(&g_hal_mu);

	if (!cb) {
		AIBinder_decStrong(nfc);
		return 1;
	}

	AParcel *in = NULL, *out = NULL;
	binder_status_t bst = AIBinder_prepareTransaction(nfc, &in);
	int32_t nfc_st = 1;
	if (bst == STATUS_OK) {
		bst = AParcel_writeStrongBinder(in, cb);
		if (bst == STATUS_OK) {
			bst = AIBinder_transact(nfc, TX_NFC_OPEN, &in, &out, HMOS_FLAG_CLEAR_BUF);
			if (bst == STATUS_OK && out) {
				AStatus *ast = NULL;
				if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
					nfc_st = status_to_nfc_status(ast);
					AStatus_delete(ast);
				}
			}
		} else {
			AParcel_delete(in);
		}
	}
	if (out)
		AParcel_delete(out);
	AIBinder_decStrong(cb);
	AIBinder_decStrong(nfc);
	if (nfc_st == 0)
		g_nfc_open = true;
	logf_("open() -> status=%d", nfc_st);
	return nfc_st;
}

static int32_t handle_close(int32_t close_type)
{
	AIBinder *nfc = get_nfc_binder();
	if (!nfc)
		return 1;
	int32_t nfc_st = nfc_transact_simple(nfc, TX_NFC_CLOSE, 1, close_type, NULL);
	AIBinder_decStrong(nfc);
	g_nfc_open = false;
	logf_("close(%d) -> status=%d", close_type, nfc_st);
	return nfc_st;
}

static int32_t handle_write(const uint8_t *data, uint32_t len)
{
	AIBinder *nfc = get_nfc_binder();
	if (!nfc)
		return 1;
	AParcel *in = NULL, *out = NULL;
	int32_t nfc_st = 1;
	if (AIBinder_prepareTransaction(nfc, &in) == STATUS_OK) {
		if (AParcel_writeByteArray(in, (const int8_t *)data, (int32_t)len) == STATUS_OK) {
			if (AIBinder_transact(nfc, TX_NFC_WRITE, &in, &out, HMOS_FLAG_CLEAR_BUF) == STATUS_OK && out) {
				AStatus *ast = NULL;
				if (AParcel_readStatusHeader(out, &ast) == STATUS_OK && ast) {
					nfc_st = status_to_nfc_status(ast);
					if (nfc_st == 0) {
						int32_t written = 0;
						if (AParcel_readInt32(out, &written) != STATUS_OK || written < 0)
							nfc_st = 1;
					}
					AStatus_delete(ast);
				}
			}
		} else {
			AParcel_delete(in);
		}
	}
	if (out)
		AParcel_delete(out);
	AIBinder_decStrong(nfc);
	return nfc_st;
}

static int parse_protocol_cfg(const AParcel *p, uint8_t out_cfg[9])
{
	int32_t start = AParcel_getDataPosition(p);
	int32_t sz = 0;
	if (AParcel_readInt32(p, &sz) != STATUS_OK || sz < 4)
		return -1;
	for (int i = 0; i < 9; i++) {
		if (AParcel_getDataPosition(p) - start >= sz)
			break;
		int8_t b = 0;
		if (AParcel_readByte(p, &b) != STATUS_OK)
			return -1;
		out_cfg[i] = (uint8_t)b;
	}
	AParcel_setDataPosition(p, start + sz);
	return 0;
}

static int read_small_bytes(const AParcel *p, uint8_t dst[HMOS_NFC_MAX_LIST], uint8_t *out_len)
{
	struct byte_buf_ctx ctx = { .buf = NULL, .len = 0, .cap = 0 };
	if (AParcel_readByteArray(p, &ctx, byte_vec_alloc) != STATUS_OK) {
		free(ctx.buf);
		return -1;
	}
	int32_t n = ctx.len;
	if (n > HMOS_NFC_MAX_LIST)
		n = HMOS_NFC_MAX_LIST;
	if (n > 0 && ctx.buf)
		memcpy(dst, ctx.buf, (size_t)n);
	*out_len = (uint8_t)n;
	free(ctx.buf);
	return 0;
}

static int32_t handle_get_config(struct hmos_nfc_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	AIBinder *nfc = get_nfc_binder();
	if (!nfc)
		return 1;
	AParcel *out = NULL;
	int32_t nfc_st = nfc_transact_simple(nfc, TX_NFC_GET_CONFIG, 0, 0, &out);
	AIBinder_decStrong(nfc);
	if (nfc_st != 0 || !out)
		return 1;

	int32_t present = 0;
	if (AParcel_readInt32(out, &present) != STATUS_OK || present == 0) {
		AParcel_delete(out);
		return 1;
	}

	int32_t start = AParcel_getDataPosition(out);
	int32_t sz = 0;
	if (AParcel_readInt32(out, &sz) != STATUS_OK || sz < 4) {
		AParcel_delete(out);
		return 1;
	}

	bool bval = false;
	int8_t bytev = 0;
	int32_t has_prop = 0, max_apdu = 0;

	if (AParcel_getDataPosition(out) - start < sz && AParcel_readBool(out, &bval) == STATUS_OK)
		cfg->pollBailOutMode = bval ? 1 : 0;
	if (AParcel_getDataPosition(out) - start < sz && AParcel_readByte(out, &bytev) == STATUS_OK)
		cfg->checkAlgorithm = (uint8_t)bytev;
	if (AParcel_getDataPosition(out) - start < sz && AParcel_readInt32(out, &has_prop) == STATUS_OK && has_prop != 0) {
		if (parse_protocol_cfg(out, cfg->vendorCfg) == 0)
			cfg->vendorCfgSize = 9;
	}
	uint8_t *bytes[7] = {
		&cfg->defaultOffHostRoute,
		&cfg->defaultOffHostRouteFelica,
		&cfg->defaultSysCodeRoute,
		&cfg->defaultSysCodePwrState,
		&cfg->defaultUnconfiguredRoute,
		&cfg->esePipeId,
		&cfg->simPipeId,
	};
	for (int i = 0; i < 7; i++) {
		if (AParcel_getDataPosition(out) - start < sz && AParcel_readByte(out, &bytev) == STATUS_OK)
			*bytes[i] = (uint8_t)bytev;
	}
	if (AParcel_getDataPosition(out) - start < sz && AParcel_readInt32(out, &max_apdu) == STATUS_OK)
		cfg->isoDepExtApduLength = (uint32_t)max_apdu;
	if (AParcel_getDataPosition(out) - start < sz)
		read_small_bytes(out, cfg->hostWhitelist, &cfg->hostWhitelistLen);
	if (AParcel_getDataPosition(out) - start < sz)
		read_small_bytes(out, cfg->offHostRouteUicc, &cfg->offHostRouteUiccLen);
	if (AParcel_getDataPosition(out) - start < sz)
		read_small_bytes(out, cfg->offHostRouteEse, &cfg->offHostRouteEseLen);
	if (AParcel_getDataPosition(out) - start < sz && AParcel_readByte(out, &bytev) == STATUS_OK)
		cfg->defaultIsoDepRoute = (uint8_t)bytev;

	AParcel_setDataPosition(out, start + sz);
	AParcel_delete(out);
	logf_("getConfig: apdu=%u algo=%u bail=%u isoRoute=%u uicc=%u ese=%u",
	      cfg->isoDepExtApduLength, cfg->checkAlgorithm, cfg->pollBailOutMode,
	      cfg->defaultIsoDepRoute, cfg->offHostRouteUiccLen, cfg->offHostRouteEseLen);
	return 0;
}

static void serve_client(int cfd)
{
	uint8_t *payload = NULL;
	uint32_t cap = 0;

	pthread_mutex_lock(&g_wr_mu);
	g_cfd = cfd;
	pthread_mutex_unlock(&g_wr_mu);

	for (;;) {
		struct hmos_nfc_hdr h;
		if (read_exact(cfd, &h, sizeof(h)) != 0)
			break;
		if (h.magic != HMOS_NFC_MAGIC || h.len > (256 * 1024))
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
		case NFC_CMD_OPEN:
			st = handle_open();
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		case NFC_CMD_CORE_INIT: {
			AIBinder *nfc = get_nfc_binder();
			st = nfc ? nfc_transact_simple(nfc, TX_NFC_CORE_INIT, 0, 0, NULL) : 1;
			if (nfc)
				AIBinder_decStrong(nfc);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		}
		case NFC_CMD_PREDISC: {
			AIBinder *nfc = get_nfc_binder();
			st = nfc ? nfc_transact_simple(nfc, TX_NFC_PRE_DISCOVER, 0, 0, NULL) : 1;
			if (nfc)
				AIBinder_decStrong(nfc);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		}
		case NFC_CMD_WRITE:
			st = handle_write(payload, h.len);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		case NFC_CMD_CONTROL_GRANTED:
			send_packet(NFC_MSG_REPLY, h.seq, 0, NULL, 0);
			break;
		case NFC_CMD_POWER_CYCLE: {
			AIBinder *nfc = get_nfc_binder();
			st = nfc ? nfc_transact_simple(nfc, TX_NFC_POWER_CYCLE, 0, 0, NULL) : 1;
			if (nfc)
				AIBinder_decStrong(nfc);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		}
		case NFC_CMD_CLOSE:
			st = handle_close(0);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		case NFC_CMD_GET_CONFIG: {
			struct hmos_nfc_config cfg;
			st = handle_get_config(&cfg);
			send_packet(NFC_MSG_REPLY, h.seq, st, &cfg, st == 0 ? (uint32_t)sizeof(cfg) : 0);
			break;
		}
		case NFC_CMD_FACTORY_RESET: {
			AIBinder *nfc = get_nfc_binder();
			st = nfc ? nfc_transact_simple(nfc, TX_NFC_FACTORY_RESET, 0, 0, NULL) : 1;
			if (nfc)
				AIBinder_decStrong(nfc);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		}
		case NFC_CMD_SHUTDOWN:
			st = handle_close(1);
			send_packet(NFC_MSG_REPLY, h.seq, st, NULL, 0);
			break;
		default:
			send_packet(NFC_MSG_REPLY, h.seq, 1, NULL, 0);
			break;
		}
	}

	pthread_mutex_lock(&g_wr_mu);
	if (g_cfd == cfd)
		g_cfd = -1;
	pthread_mutex_unlock(&g_wr_mu);

	if (g_nfc_open)
		handle_close(0);
	free(payload);
	close(cfd);
}

int main(int argc, char **argv)
{
	const char *sock_path = HMOS_NFC_SOCK_PATH;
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

	g_cb_class = AIBinder_Class_define(NFC_CB_DESC, cb_on_create, cb_on_destroy, cb_on_transact);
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

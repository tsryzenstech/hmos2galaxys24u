/*
 * Reimplemented libhmos_fusion_manager_napi.z.so for Anbridge (One UI VirtualDisplay backend).
 *
 * Replaces HarmonyOS 7's container fusion NAPI module (module "hmos_fusion_manager_napi")
 * with a pure C11 NAPI bridge talking to the One UI VirtualDisplay agent over
 * "@anbridge.ctl" (via hmos-anbridge-relay) or "/dev/hmos/anbridge_ctl.sock".
 *
 * Wire framing to anbridge_ctl: 4-byte big-endian length + UTF-8 command / response.
 *
 * One UI's framework and the agent are not running while HarmonyOS boots: the first
 * call that needs them (startContainer, or any app query/launch that finds the agent
 * down) asks hmos-host over "@anbridge.up" (relayed to /dev/hmos/anbridge_up.sock) to
 * run anbridge_up.sh, which takes ~30-90 s on a cold One UI framework.
 *
 * Build: patches/61-android-window/build.sh (DevEco SDK sysroot; NEEDED libace_napi.z.so,
 * libhilog_ndk.z.so, libc.so like the stock module).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <hilog/log.h>
#include <napi/native_api.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define CTL_ABS_NAME    "anbridge.ctl"
#define CTL_UNIX_PATH   "/dev/hmos/anbridge_ctl.sock"
#define UP_ABS_NAME     "anbridge.up"
#define UP_TIMEOUT_S    180   /* hmos-host gives anbridge_up.sh up to 180 s */
#define RPC_TIMEOUT_S   5     /* PING / ICON */
#define RPC_SLOW_S      30    /* APPS (PackageManager walk) / LAUNCH (vdisplay + am start) */

#define LOG_TAG_ANB     "anbridge-napi"
#define LOG_DOMAIN_ANB  0xF0AB   /* LOG_APP domains must be 0x0-0xFFFF, else hilog drops the line */
#define ALOGI(...) OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN_ANB, LOG_TAG_ANB, __VA_ARGS__)
#define ALOGE(...) OH_LOG_Print(LOG_APP, LOG_ERROR, LOG_DOMAIN_ANB, LOG_TAG_ANB, __VA_ARGS__)
#define ALOGW(...) OH_LOG_Print(LOG_APP, LOG_WARN, LOG_DOMAIN_ANB, LOG_TAG_ANB, __VA_ARGS__)
#define MARKET_SRC      "com.zhuoyi.appstore.lite"
#define HOST_BUNDLE     "com.hmos.anbridge.host"
#define HOST_ABILITY    "WindowHostAbility"
#define HOST_MODULE     "entry"
#define DEF_W           1080
#define DEF_H           2340
#define DEF_DPI         420
#define CACHE_MAX       512

struct app_entry {
    char *bundle;
    char *label;
    char *install_src;
};

struct cache_slot {
    char *bundle;
    char *label;
    char *icon_uri; /* "data:image/png;base64,..." or "" */
    int   has_icon;
};

static pthread_mutex_t g_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static struct cache_slot g_cache[CACHE_MAX];
static int g_cache_n = 0;

/* ----------------------------- Base64 helper ----------------------------- */

static char *encode_png_data_uri(const uint8_t *src, size_t len) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char pfx[] = "data:image/png;base64,";
    if (!src || len == 0) return strdup("");

    size_t pfx_len = sizeof(pfx) - 1;
    size_t b64_len = ((len + 2) / 3) * 4;
    char *out = (char *)malloc(pfx_len + b64_len + 1);
    if (!out) return strdup("");

    memcpy(out, pfx, pfx_len);
    char *dst = out + pfx_len;
    size_t i = 0;
    while (i < len) {
        uint32_t a = src[i++];
        uint32_t b = (i < len) ? src[i++] : 0;
        uint32_t c = (i < len) ? src[i++] : 0;
        size_t rem = len - (i - (i <= len ? 0 : 0));
        (void)rem;
        uint32_t triple = (a << 16) | (b << 8) | c;
        *dst++ = tbl[(triple >> 18) & 0x3F];
        *dst++ = tbl[(triple >> 12) & 0x3F];
        *dst++ = tbl[(triple >> 6) & 0x3F];
        *dst++ = tbl[triple & 0x3F];
    }
    size_t mod = len % 3;
    if (mod == 1) { dst[-2] = '='; dst[-1] = '='; }
    else if (mod == 2) { dst[-1] = '='; }
    *dst = '\0';
    return out;
}

/* ----------------------------- Cache helpers ----------------------------- */

static void cache_put_label(const char *pkg, const char *label) {
    if (!pkg || !*pkg) return;
    pthread_mutex_lock(&g_cache_mu);
    for (int i = 0; i < g_cache_n; i++) {
        if (strcmp(g_cache[i].bundle, pkg) == 0) {
            if (label && *label) {
                free(g_cache[i].label);
                g_cache[i].label = strdup(label);
            }
            pthread_mutex_unlock(&g_cache_mu);
            return;
        }
    }
    if (g_cache_n < CACHE_MAX) {
        g_cache[g_cache_n].bundle = strdup(pkg);
        g_cache[g_cache_n].label = strdup((label && *label) ? label : pkg);
        g_cache[g_cache_n].icon_uri = NULL;
        g_cache[g_cache_n].has_icon = 0;
        g_cache_n++;
    }
    pthread_mutex_unlock(&g_cache_mu);
}

static bool cache_get_display(const char *pkg, char **out_label, char **out_icon_uri) {
    bool hit = false;
    *out_label = NULL;
    *out_icon_uri = NULL;
    if (!pkg) return false;
    pthread_mutex_lock(&g_cache_mu);
    for (int i = 0; i < g_cache_n; i++) {
        if (strcmp(g_cache[i].bundle, pkg) == 0) {
            if (g_cache[i].label) *out_label = strdup(g_cache[i].label);
            if (g_cache[i].has_icon && g_cache[i].icon_uri) {
                *out_icon_uri = strdup(g_cache[i].icon_uri);
                hit = true;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_cache_mu);
    return hit;
}

static void cache_put_icon(const char *pkg, const char *label, const char *uri) {
    if (!pkg || !*pkg) return;
    pthread_mutex_lock(&g_cache_mu);
    for (int i = 0; i < g_cache_n; i++) {
        if (strcmp(g_cache[i].bundle, pkg) == 0) {
            if (label && *label) {
                free(g_cache[i].label);
                g_cache[i].label = strdup(label);
            }
            free(g_cache[i].icon_uri);
            g_cache[i].icon_uri = strdup(uri ? uri : "");
            g_cache[i].has_icon = 1;
            pthread_mutex_unlock(&g_cache_mu);
            return;
        }
    }
    if (g_cache_n < CACHE_MAX) {
        g_cache[g_cache_n].bundle = strdup(pkg);
        g_cache[g_cache_n].label = strdup((label && *label) ? label : pkg);
        g_cache[g_cache_n].icon_uri = strdup(uri ? uri : "");
        g_cache[g_cache_n].has_icon = 1;
        g_cache_n++;
    }
    pthread_mutex_unlock(&g_cache_mu);
}

/* ----------------------------- Socket RPC ------------------------------ */

static int read_full(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

/* Connect to an abstract socket ("\0name") of the given type; -1 on failure. */
static int connect_abstract(const char *name, int type, int timeout_s) {
    struct sockaddr_un addr;
    struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (timeout_s > 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    size_t nlen = strlen(name);
    if (nlen + 1 >= sizeof(addr.sun_path)) { close(fd); return -1; }
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    if (connect(fd, (struct sockaddr *)&addr, slen) == 0) return fd;
    close(fd);
    return -1;
}

static int connect_ctl(int timeout_s) {
    /* 1. Prefer the DIRECT pathname socket /dev/hmos/anbridge_ctl.sock. It is a
     * filesystem (not netns) socket, so it works across namespaces and reaches the
     * One UI agent with no middle-man. The relay (step 2) accepts the connection but
     * forwards to this same backend; when the agent is churning the relay path can
     * accept-then-EOF, which the napi can't tell from a real reply and so wrongly
     * falls through to bring-up — driving more churn (root-caused live 2026-12-12).
     * DroiTong and the launcher both have /dev/hmos, so direct works for them. */
    struct sockaddr_un addr;
    struct timeval tv = { .tv_sec = timeout_s, .tv_usec = 0 };
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", CTL_UNIX_PATH);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) return fd;
        close(fd);
    }

    /* 2. Fallback: guest abstract socket relayed by hmos-anbridge-relay (for callers
     * whose sandbox lacks /dev/hmos). */
    return connect_abstract(CTL_ABS_NAME, SOCK_STREAM, timeout_s);
}

static bool ctl_rpc_t(const char *cmd, uint8_t **out_buf, size_t *out_len, int timeout_s) {
    *out_buf = NULL;
    *out_len = 0;
    int fd = connect_ctl(timeout_s);
    if (fd < 0) return false;

    uint32_t clen = (uint32_t)strlen(cmd);
    uint32_t hdr = htonl(clen);
    if (write_full(fd, &hdr, 4) < 0 || write_full(fd, cmd, clen) < 0) {
        close(fd);
        return false;
    }

    uint32_t rhdr = 0;
    if (read_full(fd, &rhdr, 4) < 0) {
        close(fd);
        return false;
    }
    uint32_t rlen = ntohl(rhdr);
    if (rlen > 16u * 1024u * 1024u) {
        close(fd);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)rlen + 1);
    if (!buf) {
        close(fd);
        return false;
    }
    if (rlen > 0 && read_full(fd, buf, rlen) < 0) {
        free(buf);
        close(fd);
        return false;
    }
    buf[rlen] = '\0';
    close(fd);
    *out_buf = buf;
    *out_len = rlen;
    return true;
}

static bool ctl_rpc(const char *cmd, uint8_t **out_buf, size_t *out_len) {
    return ctl_rpc_t(cmd, out_buf, out_len, RPC_TIMEOUT_S);
}

static bool agent_ping(void) {
    uint8_t *resp = NULL;
    size_t rlen = 0;
    bool ok = ctl_rpc("PING", &resp, &rlen) && resp &&
              (strncmp((char *)resp, "OK", 2) == 0 || strncmp((char *)resp, "PONG", 4) == 0);
    free(resp);
    return ok;
}

/* Ask hmos-host (via the relay) to bring One UI's framework + the agent up. Blocks
 * until anbridge_up.sh has finished; true on "OK". */
static bool request_up(void) {
    int fd = connect_abstract(UP_ABS_NAME, SOCK_STREAM, UP_TIMEOUT_S + 10);
    if (fd < 0) {
        ALOGE("bring-up: @%{public}s unreachable (relay or hmos-host without anbridge): %{public}s",
              UP_ABS_NAME, strerror(errno));
        return false;
    }
    char ans[64] = { 0 };
    ssize_t r = -1;
    if (write_full(fd, "UP\n", 3) == 0) r = recv(fd, ans, sizeof(ans) - 1, 0);
    close(fd);
    if (r <= 0) {
        ALOGE("bring-up: no answer from hmos-host");
        return false;
    }
    ans[strcspn(ans, "\n")] = '\0';
    ALOGI("bring-up: hmos-host answered \"%{public}s\"", ans);
    return strncmp(ans, "OK", 2) == 0;
}

/* The agent is up, or brought up now. Serialized: every async job that finds the
 * agent down waits for the one bring-up in flight instead of starting another. */
static pthread_mutex_t g_up_mu = PTHREAD_MUTEX_INITIALIZER;

static bool ensure_agent(void) {
    if (agent_ping()) return true;
    pthread_mutex_lock(&g_up_mu);
    bool ok = agent_ping();
    if (!ok) {
        ALOGI("agent down: requesting One UI framework bring-up");
        if (request_up()) {
            /* the script returns once anbridge_ctl.sock exists; allow the relay a moment */
            for (int i = 0; i < 20 && !(ok = agent_ping()); i++) usleep(250000);
        }
        ALOGI("agent %{public}s after bring-up", ok ? "ready" : "still down");
    }
    pthread_mutex_unlock(&g_up_mu);
    return ok;
}

/* Background bring-up for status polls. DroiTong's StartingWindowPage never calls
 * startContainer: it polls getRunningStatus and expects the container to boot by
 * itself (the stock SA autostarts it), so the first poll that finds the agent down
 * starts the bring-up here without blocking the poll. */
enum { BU_IDLE, BU_RUNNING, BU_FAILED };
static volatile int g_bringup = BU_IDLE;

static void *bringup_thread(void *arg) {
    (void)arg;
    bool ok = ensure_agent();
    __atomic_store_n(&g_bringup, ok ? BU_IDLE : BU_FAILED, __ATOMIC_SEQ_CST);
    return NULL;
}

/* DroiTong's container state (mock/ProgressData): STOPPED 0, STARTING 1, VERIFY_FILE 2,
 * UNZIP 3, RESTORE_FILE 4, START_CONTAINER 5, ZYGOTE 6, SYSTEM_SERVER 7, BOOT_COMPLETE 8,
 * BOOT_COMPLETE_9 9, USER_UNLOCK 10 (ready). */
#define CSTATE_STOPPED      0
#define CSTATE_ZYGOTE       6
#define CSTATE_USER_UNLOCK  10

static int container_state(bool start_if_down) {
    if (agent_ping()) return CSTATE_USER_UNLOCK;
    int st = __atomic_load_n(&g_bringup, __ATOMIC_SEQ_CST);
    if (st == BU_RUNNING) return CSTATE_ZYGOTE;
    if (!start_if_down) return CSTATE_STOPPED;
    if (st == BU_FAILED) {
        /* report the failure once, so DroiTong leaves the progress page; a later
           poll (a new attempt from DroiTong) retries */
        __atomic_store_n(&g_bringup, BU_IDLE, __ATOMIC_SEQ_CST);
        return CSTATE_STOPPED;
    }
    int expect = BU_IDLE;
    if (__atomic_compare_exchange_n(&g_bringup, &expect, BU_RUNNING, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        pthread_t t;
        if (pthread_create(&t, NULL, bringup_thread, NULL) == 0) {
            pthread_detach(t);
            ALOGI("container state polled while down: background bring-up started");
        } else {
            __atomic_store_n(&g_bringup, BU_FAILED, __ATOMIC_SEQ_CST);
            return CSTATE_STOPPED;
        }
    }
    return CSTATE_ZYGOTE;
}

/* RPC that brings the agent up and retries once if it is not reachable. */
static bool ctl_rpc_up(const char *cmd, uint8_t **out_buf, size_t *out_len, int timeout_s) {
    if (ctl_rpc_t(cmd, out_buf, out_len, timeout_s)) return true;
    if (!ensure_agent()) return false;
    return ctl_rpc_t(cmd, out_buf, out_len, timeout_s);
}

/* After LAUNCH the agent creates anbridge_<pkg>.sock and the relay binds
 * "@anbridge.<pkg>" when inotify reports it. Wait for that before handing the Want
 * to DroiTong, so the window host's renderer does not connect too early. The probe
 * connection is closed at once; the producer takes the renderer's connection next. */
static bool wait_app_socket(const char *pkg, int timeout_ms) {
    char name[160];
    snprintf(name, sizeof(name), "anbridge.%s", pkg);
    for (int waited = 0; waited <= timeout_ms; waited += 100) {
        int fd = connect_abstract(name, SOCK_SEQPACKET, 1);
        if (fd >= 0) {
            close(fd);
            return true;
        }
        usleep(100000);
    }
    return false;
}

/* -------------------------- Minimal JSON parser ------------------------ */

static const char *skip_ws(const char *p) {
    while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static void append_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp) {
    if (*len + 5 >= *cap) {
        *cap = (*cap == 0) ? 64 : (*cap * 2);
        *buf = (char *)realloc(*buf, *cap);
    }
    if (cp < 0x80) {
        (*buf)[(*len)++] = (char)cp;
    } else if (cp < 0x800) {
        (*buf)[(*len)++] = (char)(0xC0 | (cp >> 6));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        (*buf)[(*len)++] = (char)(0xE0 | (cp >> 12));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        (*buf)[(*len)++] = (char)(0xF0 | (cp >> 18));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        (*buf)[(*len)++] = (char)(0x80 | (cp & 0x3F));
    }
}

static char *parse_json_str(const char **pp) {
    const char *p = skip_ws(*pp);
    if (*p != '"') return NULL;
    p++;
    char *out = NULL;
    size_t len = 0, cap = 0;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p) break;
            switch (*p) {
                case '"': case '\\': case '/': append_utf8(&out, &len, &cap, (uint8_t)*p); p++; break;
                case 'b': append_utf8(&out, &len, &cap, '\b'); p++; break;
                case 'f': append_utf8(&out, &len, &cap, '\f'); p++; break;
                case 'n': append_utf8(&out, &len, &cap, '\n'); p++; break;
                case 'r': append_utf8(&out, &len, &cap, '\r'); p++; break;
                case 't': append_utf8(&out, &len, &cap, '\t'); p++; break;
                case 'u': {
                    unsigned int cp = 0;
                    if (sscanf(p + 1, "%4x", &cp) == 1) {
                        append_utf8(&out, &len, &cap, cp);
                        p += 5;
                    } else {
                        append_utf8(&out, &len, &cap, 'u');
                        p++;
                    }
                    break;
                }
                default: append_utf8(&out, &len, &cap, (uint8_t)*p); p++; break;
            }
        } else {
            if (len + 2 >= cap) {
                cap = (cap == 0) ? 64 : (cap * 2);
                out = (char *)realloc(out, cap);
            }
            out[len++] = *p++;
        }
    }
    if (!out) out = strdup("");
    else out[len] = '\0';
    if (*p == '"') p++;
    *pp = p;
    return out;
}

static int parse_apps_json(const char *json, struct app_entry **out_arr) {
    *out_arr = NULL;
    if (!json) return 0;
    const char *p = skip_ws(json);
    if (*p != '[') return 0;
    p++;

    int cap = 32, n = 0;
    struct app_entry *arr = (struct app_entry *)calloc((size_t)cap, sizeof(*arr));
    while (*p) {
        p = skip_ws(p);
        if (*p == ']') break;
        if (*p == ',') { p++; continue; }
        if (*p != '{') { p++; continue; }
        p++;

        char *bname = NULL, *aname = NULL, *isrc = NULL;
        while (*p && *p != '}') {
            p = skip_ws(p);
            if (*p == '}') break;
            if (*p == ',') { p++; continue; }
            char *key = parse_json_str(&p);
            if (!key) { p++; continue; }
            p = skip_ws(p);
            if (*p == ':') p++;
            p = skip_ws(p);
            char *val = NULL;
            if (*p == '"') {
                val = parse_json_str(&p);
            } else {
                const char *s = p;
                while (*p && *p != ',' && *p != '}') p++;
                val = strndup(s, (size_t)(p - s));
            }
            if (strcmp(key, "bundleName") == 0) { free(bname); bname = val; }
            else if (strcmp(key, "appName") == 0) { free(aname); aname = val; }
            else if (strcmp(key, "installSource") == 0) { free(isrc); isrc = val; }
            else free(val);
            free(key);
        }
        if (*p == '}') p++;
        if (bname && *bname) {
            if (n == cap) {
                cap *= 2;
                arr = (struct app_entry *)realloc(arr, sizeof(*arr) * (size_t)cap);
            }
            arr[n].bundle = bname;
            arr[n].label = aname ? aname : strdup(bname);
            arr[n].install_src = isrc ? isrc : strdup("");
            cache_put_label(arr[n].bundle, arr[n].label);
            n++;
        } else {
            free(bname); free(aname); free(isrc);
        }
    }
    *out_arr = arr;
    return n;
}

static void free_apps(struct app_entry *arr, int n) {
    if (!arr) return;
    for (int i = 0; i < n; i++) {
        free(arr[i].bundle);
        free(arr[i].label);
        free(arr[i].install_src);
    }
    free(arr);
}

/* ----------------------------- NAPI helpers ---------------------------- */

static void set_str_prop(napi_env env, napi_value obj, const char *k, const char *v) {
    napi_value val;
    napi_create_string_utf8(env, v ? v : "", NAPI_AUTO_LENGTH, &val);
    napi_set_named_property(env, obj, k, val);
}

static void set_i32_prop(napi_env env, napi_value obj, const char *k, int32_t v) {
    napi_value val;
    napi_create_int32(env, v, &val);
    napi_set_named_property(env, obj, k, val);
}

static void set_bool_prop(napi_env env, napi_value obj, const char *k, bool v) {
    napi_value val;
    napi_get_boolean(env, v, &val);
    napi_set_named_property(env, obj, k, val);
}

static char *get_arg_string(napi_env env, napi_value val) {
    napi_valuetype t = napi_undefined;
    napi_typeof(env, val, &t);
    if (t != napi_string) return NULL;
    size_t len = 0;
    napi_get_value_string_utf8(env, val, NULL, 0, &len);
    char *s = (char *)malloc(len + 1);
    if (!s) return NULL;
    napi_get_value_string_utf8(env, val, s, len + 1, &len);
    return s;
}

/* ----------------------- Shared AsyncWork framework -------------------- */

enum job_kind {
    JOB_INT = 0,
    JOB_BOOL,
    JOB_STR,
    JOB_PING_STATUS,
    JOB_ENV_STATE,
    JOB_PRIVACY,
    JOB_APPS,
    JOB_DISPLAY_INFO,
    JOB_ICON_BYTES,
    JOB_LAUNCH_WANT,
    JOB_BUNDLE_EXIST,
    JOB_STR_ARRAY_EMPTY,
    JOB_CONTAINER_OP,
    JOB_NOTIFS,     /* anbridge: mirror hosted app notifications (returns JSON string) */
    JOB_MEDIA,      /* anbridge: now-playing media state (returns JSON string) */
    JOB_MEDIACMD,   /* anbridge: media transport command (returns int 0) */
};

struct async_job {
    napi_async_work work;
    napi_deferred   deferred;
    napi_ref        cb_ref;
    enum job_kind   kind;

    char           *arg_str;
    int32_t         arg_i32;

    int32_t         res_i32;
    bool            res_bool;
    char           *res_str;
    char           *res_str2;
    struct app_entry *apps;
    int             n_apps;
    uint8_t        *bytes;
    size_t          n_bytes;
};

static void free_job(napi_env env, struct async_job *j) {
    if (!j) return;
    if (j->cb_ref) napi_delete_reference(env, j->cb_ref);
    if (j->work) napi_delete_async_work(env, j->work);
    free(j->arg_str);
    free(j->res_str);
    free(j->res_str2);
    free_apps(j->apps, j->n_apps);
    free(j->bytes);
    free(j);
}

static void job_execute(napi_env env, void *data) {
    (void)env;
    struct async_job *j = (struct async_job *)data;
    uint8_t *resp = NULL;
    size_t rlen = 0;

    switch (j->kind) {
        case JOB_PING_STATUS:
            /* getRunningStatus: DroiTong's container state (see container_state). It used
               to return 1 when down, which DroiTong reads as STARTING: its progress page
               sat at "Starting... 60%" forever (seen live 2026-12-09). */
            j->res_i32 = container_state(true);
            ALOGI("getRunningStatus -> %{public}d", j->res_i32);
            break;

        case JOB_ENV_STATE:
            /* 0 = RoidtEnvState.ROIDT_ENV_START, 1 = ROIDT_ENV_END */
            if (ctl_rpc("PING", &resp, &rlen) && resp &&
                (strncmp((char *)resp, "OK", 2) == 0 || strncmp((char *)resp, "PONG", 4) == 0)) {
                j->res_i32 = 0;
            } else {
                j->res_i32 = 1;
            }
            free(resp);
            break;

        case JOB_CONTAINER_OP:
            /* startContainer: bring One UI's framework + the agent up if needed. Still 0 when
               that fails, so DroiTong's flow goes on (its app list is then empty) instead of
               showing its detection error; the reason is in hilog (anbridge-napi). */
            if (!ensure_agent()) ALOGE("startContainer: Android side unavailable");
            j->res_i32 = 0;
            break;

        case JOB_APPS:
            if (ctl_rpc_up("APPS", &resp, &rlen, RPC_SLOW_S) && resp) {
                j->n_apps = parse_apps_json((char *)resp, &j->apps);
                free(resp);
            }
            break;

        case JOB_DISPLAY_INFO: {
            const char *pkg = j->arg_str ? j->arg_str : "";
            char *lbl = NULL, *uri = NULL;
            if (cache_get_display(pkg, &lbl, &uri)) {
                j->res_str = uri;
                j->res_str2 = lbl ? lbl : strdup(pkg);
                break;
            }
            char cmd[320];
            snprintf(cmd, sizeof(cmd), "ICON %s", pkg);
            if (ctl_rpc(cmd, &resp, &rlen) && resp && rlen > 0) {
                j->res_str = encode_png_data_uri(resp, rlen);
            } else {
                j->res_str = strdup("");
            }
            free(resp);
            /* If label not cached yet, fetch APPS once to populate cache */
            if (!lbl) {
                uint8_t *ar = NULL;
                size_t alen = 0;
                if (ctl_rpc_t("APPS", &ar, &alen, RPC_SLOW_S) && ar) {
                    struct app_entry *tmp = NULL;
                    int nt = parse_apps_json((char *)ar, &tmp);
                    free_apps(tmp, nt);
                    free(ar);
                }
                char *dummy = NULL;
                cache_get_display(pkg, &lbl, &dummy);
                free(dummy);
            }
            j->res_str2 = lbl ? lbl : strdup(pkg);
            cache_put_icon(pkg, j->res_str2, j->res_str);
            break;
        }

        case JOB_ICON_BYTES: {
            const char *pkg = j->arg_str ? j->arg_str : "";
            char cmd[320];
            snprintf(cmd, sizeof(cmd), "ICON %s", pkg);
            if (ctl_rpc(cmd, &resp, &rlen) && resp && rlen > 0) {
                j->bytes = resp;
                j->n_bytes = rlen;
            } else {
                free(resp);
            }
            break;
        }

        case JOB_LAUNCH_WANT: {
            const char *pkg = j->arg_str ? j->arg_str : "";
            if (*pkg) {
                char cmd[384];
                snprintf(cmd, sizeof(cmd), "LAUNCH %s %d %d %d", pkg, DEF_W, DEF_H, DEF_DPI);
                if (ctl_rpc_up(cmd, &resp, &rlen, RPC_SLOW_S) && resp && strncmp((char *)resp, "OK", 2) == 0) {
                    bool sock_ok = wait_app_socket(pkg, 5000);
                    ALOGI("launch %{public}s: %{public}s, window socket %{public}s", pkg, (char *)resp,
                          sock_ok ? "ready" : "NOT bound by the relay");
                } else {
                    ALOGE("launch %{public}s failed: %{public}s", pkg, resp ? (char *)resp : "agent unreachable");
                }
                free(resp);
            }
            break;
        }

        case JOB_NOTIFS: {
            const char *pkg = j->arg_str ? j->arg_str : "";
            char cmd[320];
            snprintf(cmd, sizeof(cmd), "NOTIFS %s", pkg);
            if (ctl_rpc(cmd, &resp, &rlen) && resp) {
                j->res_str = strdup((char *)resp);
                free(resp);
            } else {
                j->res_str = strdup("[]");
            }
            break;
        }

        case JOB_MEDIA:
            if (ctl_rpc("MEDIA", &resp, &rlen) && resp) {
                j->res_str = strdup((char *)resp);
                free(resp);
            } else {
                j->res_str = strdup("{}");
            }
            break;

        case JOB_MEDIACMD: {
            const char *c = j->arg_str ? j->arg_str : "";
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "MEDIACMD %s", c);
            if (ctl_rpc(cmd, &resp, &rlen)) {
                free(resp);
            }
            j->res_i32 = 0;
            break;
        }

        default:
            break;
    }
}

static napi_value build_job_result(napi_env env, struct async_job *j) {
    napi_value res;
    napi_get_undefined(env, &res);

    switch (j->kind) {
        case JOB_INT:
        case JOB_PING_STATUS:
        case JOB_ENV_STATE:
        case JOB_CONTAINER_OP:
        case JOB_MEDIACMD:
            napi_create_int32(env, j->res_i32, &res);
            break;

        case JOB_BOOL:
            napi_get_boolean(env, j->res_bool, &res);
            break;

        case JOB_STR:
        case JOB_NOTIFS:
        case JOB_MEDIA:
            napi_create_string_utf8(env, j->res_str ? j->res_str : "", NAPI_AUTO_LENGTH, &res);
            break;

        case JOB_PRIVACY:
            /* getPrivacyStatus(type) resolves to an OBJECT {protocolVersion, operation}.
               DroiTong's ContainerController JSON.stringify()s it; MainController keeps the
               string as currentDHPrivacy, JSON.parse()s it back, and needs operation === 0
               (agreed) and protocolVersion as a STRING: comparePrivacyVersion() splits codes
               into 4-char chunks (unionVersion2Code) and shows the license sheet when its
               default FUSION_DEF_VERSION "140212031102" is greater, chunk by chunk.
               "999999999999" is never lower, so the sheet is skipped: its Accept fetches
               current versions from the China backend (/user/protocol/check), which fails
               here and leaves DroiTong stuck ("setPrivacy error"). Seen live 2026-12-09:
               an object without these fields, and a string (stringify+parse gives the
               string back), both ended in "comparePrivacyVersion failed(... undefined)". */
            napi_create_object(env, &res);
            set_str_prop(env, res, "protocolVersion", "999999999999");
            set_i32_prop(env, res, "operation", 0);
            break;

        case JOB_APPS:
            napi_create_array_with_length(env, (size_t)j->n_apps, &res);
            for (int i = 0; i < j->n_apps; i++) {
                napi_value item;
                napi_create_object(env, &item);
                set_str_prop(env, item, "bundleName", j->apps[i].bundle);
                set_str_prop(env, item, "label", j->apps[i].label);
                set_str_prop(env, item, "appName", j->apps[i].label);
                /* DroiTong filters desktop apps to MARKET_BUNDLENAME; agent already filtered user+PlayStore apps */
                set_str_prop(env, item, "installSource", MARKET_SRC);
                set_str_prop(env, item, "abilityName", "MainActivity");
                set_str_prop(env, item, "versionName", "1.0");
                set_i32_prop(env, item, "versionCode", 1);
                set_i32_prop(env, item, "restoreScene", 0);
                set_bool_prop(env, item, "isAncoInstall", true);
                napi_set_element(env, res, (uint32_t)i, item);
            }
            break;

        case JOB_DISPLAY_INFO:
            napi_create_object(env, &res);
            set_str_prop(env, res, "icon", j->res_str ? j->res_str : "");
            set_str_prop(env, res, "label", j->res_str2 ? j->res_str2 : "");
            break;

        case JOB_ICON_BYTES: {
            void *ab_data = NULL;
            napi_create_arraybuffer(env, j->n_bytes, &ab_data, &res);
            if (ab_data && j->bytes && j->n_bytes > 0) {
                memcpy(ab_data, j->bytes, j->n_bytes);
            }
            break;
        }

        case JOB_LAUNCH_WANT: {
            const char *pkg = j->arg_str ? j->arg_str : "";
            napi_value params, entities;
            napi_create_object(env, &res);
            set_str_prop(env, res, "deviceId", "");
            set_str_prop(env, res, "bundleName", HOST_BUNDLE);
            set_str_prop(env, res, "abilityName", HOST_ABILITY);
            set_str_prop(env, res, "moduleName", HOST_MODULE);
            set_str_prop(env, res, "action", "");
            set_str_prop(env, res, "uri", "");
            set_str_prop(env, res, "type", "");
            set_i32_prop(env, res, "flags", 0);

            napi_create_object(env, &params);
            set_str_prop(env, params, "anbridge.pkg", pkg);
            set_i32_prop(env, params, "anbridge.w", DEF_W);
            set_i32_prop(env, params, "anbridge.h", DEF_H);
            napi_set_named_property(env, res, "parameters", params);

            napi_create_array_with_length(env, 0, &entities);
            napi_set_named_property(env, res, "entities", entities);
            break;
        }

        case JOB_BUNDLE_EXIST: {
            napi_value item;
            napi_create_array_with_length(env, 1, &res);
            napi_create_object(env, &item);
            set_str_prop(env, item, "bundleName", j->arg_str ? j->arg_str : "");
            set_bool_prop(env, item, "isExist", true);
            napi_set_element(env, res, 0, item);
            break;
        }

        case JOB_STR_ARRAY_EMPTY:
            napi_create_array_with_length(env, 0, &res);
            break;
    }
    return res;
}

static void job_complete(napi_env env, napi_status status, void *data) {
    (void)status;
    struct async_job *j = (struct async_job *)data;
    napi_value result = build_job_result(env, j);

    if (j->cb_ref) {
        napi_value cb, undef, argv[2], ret;
        napi_get_reference_value(env, j->cb_ref, &cb);
        napi_get_undefined(env, &undef);
        argv[0] = undef;
        argv[1] = result;
        napi_call_function(env, undef, cb, 2, argv, &ret);
    } else if (j->deferred) {
        napi_resolve_deferred(env, j->deferred, result);
    }
    free_job(env, j);
}

static napi_value launch_async(napi_env env, napi_callback_info info, enum job_kind kind,
                               int32_t def_i32, bool def_bool, const char *def_str) {
    size_t argc = 6;
    napi_value argv[6];
    void *fname = NULL;
    napi_get_cb_info(env, info, &argc, argv, NULL, &fname);

    struct async_job *j = (struct async_job *)calloc(1, sizeof(*j));
    if (!j) {
        napi_value u;
        napi_get_undefined(env, &u);
        return u;
    }
    j->kind = kind;
    j->res_i32 = def_i32;
    j->res_bool = def_bool;
    if (def_str) j->res_str = strdup(def_str);

    /* Extract optional first string/int32 argument & optional trailing callback */
    if (argc > 0) {
        napi_valuetype t0 = napi_undefined;
        napi_typeof(env, argv[0], &t0);
        if (t0 == napi_string) {
            j->arg_str = get_arg_string(env, argv[0]);
        } else if (t0 == napi_number) {
            napi_get_value_int32(env, argv[0], &j->arg_i32);
        }
        /* Check if 2nd arg is string (e.g. getDownloadingAppIcon(bundle, dir) or getBundleResourceInfo) */
        if (!j->arg_str && argc > 1) {
            j->arg_str = get_arg_string(env, argv[1]);
        }

        napi_valuetype tlast = napi_undefined;
        napi_typeof(env, argv[argc - 1], &tlast);
        if (tlast == napi_function) {
            napi_create_reference(env, argv[argc - 1], 1, &j->cb_ref);
        }
    }

    ALOGW("call %{public}s(%{public}s)%{public}s", fname ? (const char *)fname : "?",
          j->arg_str ? j->arg_str : "", j->cb_ref ? " cb" : "");

    napi_value promise = NULL;
    if (!j->cb_ref) {
        napi_create_promise(env, &j->deferred, &promise);
    } else {
        napi_get_undefined(env, &promise);
    }

    napi_value rname;
    napi_create_string_utf8(env, "hmos_fusion_job", NAPI_AUTO_LENGTH, &rname);
    napi_create_async_work(env, NULL, rname, job_execute, job_complete, j, &j->work);
    napi_queue_async_work(env, j->work);
    return promise;
}

/* ------------------------- NAPI Exported Functions --------------------- */

static napi_value fn_startContainer(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_CONTAINER_OP, 0, false, NULL); }
static napi_value fn_stopContainer(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_INT, 0, false, NULL); }
static napi_value fn_getRunningStatus(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_PING_STATUS, 0, false, NULL); }
static napi_value fn_getEnvState(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_ENV_STATE, 0, false, NULL); }
static napi_value fn_queryDesktopApps(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_APPS, 0, false, NULL); }
static napi_value fn_getAppDisplayInfos(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_DISPLAY_INFO, 0, false, NULL); }
static napi_value fn_getDownloadingAppIcon(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_ICON_BYTES, 0, false, NULL); }
static napi_value fn_getLauncherAbility(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_LAUNCH_WANT, 0, false, NULL); }
static napi_value fn_getPrivacyStatus(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_PRIVACY, 0, false, NULL); }
static napi_value fn_isBundleExist(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_BUNDLE_EXIST, 0, false, NULL); }

/* anbridge capability bridges (consumed by the AnbridgeHost HAP) */
static napi_value fn_getNotifications(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_NOTIFS, 0, false, NULL); }
static napi_value fn_getMediaState(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_MEDIA, 0, false, NULL); }
static napi_value fn_sendMediaCommand(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_MEDIACMD, 0, false, NULL); }

static napi_value fn_ret0_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_INT, 0, false, NULL); }
static napi_value fn_retTrue_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_BOOL, 0, true, NULL); }
static napi_value fn_retFalse_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_BOOL, 0, false, NULL); }
static napi_value fn_retEmptyStr_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_STR, 0, false, ""); }
static napi_value fn_retVer_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_STR, 0, false, "7.0.0.100"); }
static napi_value fn_retEmptyArr_async(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_STR_ARRAY_EMPTY, 0, false, NULL); }

static napi_value fn_getAutoStart(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_INT, 2 /* AUTO_START_ON */, false, NULL); }
static napi_value fn_getRecoveryOp(napi_env e, napi_callback_info i) { return launch_async(e, i, JOB_INT, 0 /* OPERATION_GO */, false, NULL); }

static napi_value fn_getParamValue(napi_env env, napi_callback_info info) {
    size_t argc = 3;
    napi_value argv[3];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    const char *defv = "";
    char *k = (argc > 0) ? get_arg_string(env, argv[0]) : NULL;
    if (k) {
        if (strcmp(k, "persist.hmos_fusion_mgr.ctl.support_hmos") == 0) defv = "true";
        else if (strcmp(k, "hmos_fusion_mgr.ctl.fsm_state") == 0) defv = "0";
        else if (strcmp(k, "persist.hmos_fusion_mgr.image_damaged") == 0) defv = "false";
        else if (strcmp(k, "persist.hmos_fusion_mgr.ctl.privacyprotocol.status") == 0) defv = "1";
        else if (strcmp(k, "hmos_fusion_mgr.ctl.support_privacy_mode") == 0) defv = "true";
        free(k);
    }
    return launch_async(env, info, JOB_STR, 0, false, defv);
}

static napi_value fn_prepareEnv(napi_env env, napi_callback_info info) {
    size_t argc = 4;
    napi_value argv[4];
    napi_get_cb_info(env, info, &argc, argv, NULL, NULL);
    ALOGW("call prepareEnv() sync");
    if (argc >= 2) {
        napi_valuetype t1 = napi_undefined;
        napi_typeof(env, argv[1], &t1);
        if (t1 == napi_object) {
            bool has = false;
            if (napi_has_named_property(env, argv[1], "notifyFusionEnvStateChange", &has) == napi_ok && has) {
                napi_value fn, st, ret;
                napi_get_named_property(env, argv[1], "notifyFusionEnvStateChange", &fn);
                napi_create_int32(env, 0 /* ROIDT_ENV_START */, &st);
                napi_call_function(env, argv[1], fn, 1, &st, &ret);
            }
        }
    }
    napi_value out;
    napi_create_int32(env, 0, &out);
    return out;
}

static napi_value fn_syncOk(napi_env env, napi_callback_info info) {
    void *fname = NULL;
    size_t argc = 0;
    napi_get_cb_info(env, info, &argc, NULL, NULL, &fname);
    ALOGW("call %{public}s() sync", fname ? (const char *)fname : "?");
    napi_value out;
    napi_create_int32(env, 0, &out);
    return out;
}

/* ----------------------------- Module Init ----------------------------- */

static void define_enum(napi_env env, napi_value exports, const char *name,
                        const char *const *keys, const int32_t *vals, size_t count) {
    napi_value obj;
    napi_create_object(env, &obj);
    for (size_t i = 0; i < count; i++) {
        set_i32_prop(env, obj, keys[i], vals[i]);
    }
    napi_set_named_property(env, exports, name, obj);
}

#define DECLARE_NAPI_FUNCTION(name, func) \
    { (name), NULL, (func), NULL, NULL, NULL, napi_default, (void *)(name) } /* data = JS name, for the call log */

static napi_value Init(napi_env env, napi_value exports) {
    static const napi_property_descriptor desc[] = {
        DECLARE_NAPI_FUNCTION("startContainer", fn_startContainer),
        DECLARE_NAPI_FUNCTION("stopContainer", fn_stopContainer),
        DECLARE_NAPI_FUNCTION("autoStart", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("registerStateCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("unregisterStateCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("registerCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("unregisterCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("registerEnvStateChangeCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("unregisterEnvStateChangeCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("getImageVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("UpdateFull", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("UpdateDiff", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("UpdateVersion", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("GetRunningStatus", fn_getRunningStatus),
        DECLARE_NAPI_FUNCTION("updateFull", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("updateDiff", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("updateVersion", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getRunningStatus", fn_getRunningStatus),
        DECLARE_NAPI_FUNCTION("rebootDevice", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("factoryReset", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("setAutoStart", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getAutoStart", fn_getAutoStart),
        DECLARE_NAPI_FUNCTION("getImage", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getRecoveryOperation", fn_getRecoveryOp),
        DECLARE_NAPI_FUNCTION("getSerialNumber", fn_retEmptyStr_async),
        DECLARE_NAPI_FUNCTION("getSerialNumberAsync", fn_retEmptyStr_async),
        DECLARE_NAPI_FUNCTION("setPrivacyStatus", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getPrivacyStatus", fn_getPrivacyStatus),
        DECLARE_NAPI_FUNCTION("getLastValidPrivacyStatus", fn_getPrivacyStatus),
        DECLARE_NAPI_FUNCTION("setPrivacyStatusV2", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getPrivacyStatusV2", fn_getPrivacyStatus),
        DECLARE_NAPI_FUNCTION("transferApk", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("transferApkV2", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("transferShaderBin", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("uninstallShaderBin", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("silentInstallApk", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("unInstallAllApp", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getAllApplicationInfo", fn_queryDesktopApps),
        DECLARE_NAPI_FUNCTION("getResourceInfo", fn_getAppDisplayInfos),
        DECLARE_NAPI_FUNCTION("exportFilesToOh", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("importFilesToRgm", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("checkDuplicated", fn_retFalse_async),
        DECLARE_NAPI_FUNCTION("checkVersionMatched", fn_retTrue_async),
        DECLARE_NAPI_FUNCTION("setSyncSwitch", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getSyncSwitch", fn_retTrue_async),
        DECLARE_NAPI_FUNCTION("checkImageExist", fn_retTrue_async),
        DECLARE_NAPI_FUNCTION("getSdkVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("getParamValue", fn_getParamValue),
        DECLARE_NAPI_FUNCTION("prepareEnv", fn_prepareEnv),
        DECLARE_NAPI_FUNCTION("prepareEnvAsync", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getEnvState", fn_getEnvState),
        DECLARE_NAPI_FUNCTION("clearEnv", fn_syncOk),
        DECLARE_NAPI_FUNCTION("installApps", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("autoInstallApps", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getLauncherAbility", fn_getLauncherAbility),
        DECLARE_NAPI_FUNCTION("getSeekImageVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("getAllRestoreStatus", fn_retEmptyArr_async),
        DECLARE_NAPI_FUNCTION("registerRestoreCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("unregisterRestoreCallback", fn_syncOk),
        DECLARE_NAPI_FUNCTION("getImageHash", fn_retEmptyStr_async),
        DECLARE_NAPI_FUNCTION("getSeekImageInfo", fn_retEmptyStr_async),
        DECLARE_NAPI_FUNCTION("queryDesktopApps", fn_queryDesktopApps),
        DECLARE_NAPI_FUNCTION("getAllPreinstalledBundleInfo", fn_retEmptyArr_async),
        DECLARE_NAPI_FUNCTION("getBundleResourceInfo", fn_getAppDisplayInfos),
        DECLARE_NAPI_FUNCTION("getAppDisplayInfos", fn_getAppDisplayInfos),
        DECLARE_NAPI_FUNCTION("clearApps", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("UninstallContainerEnv", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getConfig", fn_retEmptyStr_async),
        DECLARE_NAPI_FUNCTION("getAncoStorageInfo", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("checkAncoEnv", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getHapStorageSize", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getInnerApkVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("roidtKeepAlive", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("checkAppUpdate", fn_retFalse_async),
        DECLARE_NAPI_FUNCTION("getRestoreStatus", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("backupImage", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getOsCompatibleVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("getImageCompatibleVersion", fn_retVer_async),
        DECLARE_NAPI_FUNCTION("unInstallAllAppExt", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("createMediaDir", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("mountByPath", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("getLaAbility", fn_retFalse_async),
        DECLARE_NAPI_FUNCTION("setParamValue", fn_ret0_async),
        DECLARE_NAPI_FUNCTION("isBundleExist", fn_isBundleExist),
        DECLARE_NAPI_FUNCTION("getAllApplicationInfoExt", fn_queryDesktopApps),
        DECLARE_NAPI_FUNCTION("queryDesktopAppsExt", fn_queryDesktopApps),
        DECLARE_NAPI_FUNCTION("getAllApplicationInfoNoPause", fn_queryDesktopApps),
        DECLARE_NAPI_FUNCTION("getDownloadingAppIcon", fn_getDownloadingAppIcon),
        DECLARE_NAPI_FUNCTION("controlDownloadStatus", fn_ret0_async),
        /* anbridge capability bridges */
        DECLARE_NAPI_FUNCTION("getNotifications", fn_getNotifications),
        DECLARE_NAPI_FUNCTION("getMediaState", fn_getMediaState),
        DECLARE_NAPI_FUNCTION("sendMediaCommand", fn_sendMediaCommand),
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);

    static const char *os_k[] = { "HMOS_ENV", "LINUX_ENV", "OSTYPE_COUNT" };
    static const int32_t os_v[] = { 0, 1, 2 };
    define_enum(env, exports, "OsType", os_k, os_v, 3);

    static const char *src_k[] = { "TYPE_DROI", "TYPE_ABOARD", "TYPE_COUNT" };
    static const int32_t src_v[] = { 0, 1, 3 };
    define_enum(env, exports, "SourceType", src_k, src_v, 3);

    static const char *as_k[] = { "AUTO_START_ON", "AUTO_START_OFF", "AUTO_START_NONE" };
    static const int32_t as_v[] = { 2, 3, 4 };
    define_enum(env, exports, "AutoStartMode", as_k, as_v, 3);

    static const char *cs_k[] = { "STARTED", "STOPPED", "STATUS_REBOOT_DEVICE", "STATUS_UPDATE_IMAGE", "STATUS_FACTORY_RESET" };
    static const int32_t cs_v[] = { 0, 1, 2, 3, 4 };
    define_enum(env, exports, "ContainerStatus", cs_k, cs_v, 5);

    static const char *ro_k[] = { "OPERATION_GO", "OPERATION_REBOOT_DEVICE", "OPERATION_UPDATE_IMAGE", "OPERATION_FACTORY_RESET" };
    static const int32_t ro_v[] = { 0, 2, 3, 4 };
    define_enum(env, exports, "RecoveryOperation", ro_k, ro_v, 4);

    static const char *sr_k[] = {
        "STOP_REASON_IDLE", "STOP_REASON_MANUAL_CLEAN", "STOP_REASON_HIGH_TMPER_AND_LOAD",
        "STOP_REASON_FREEZE_LOAD_ABNORMAL", "STOP_REASON_LOW_MEM", "STOP_REASON_FREEZE_FAIL",
        "STOP_REASON_BUSINESS_CONFILICT", "STOP_REASON_CLOSE_PRIVACE_AGREEMENT",
        "STOP_REASON_SWITCH_USER", "STOP_REASON_OTHER"
    };
    static const int32_t sr_v[] = { 1, 2, 3, 4, 5, 6, 7, 8, 10, 100 };
    define_enum(env, exports, "StopContainerReason", sr_k, sr_v, 10);

    static const char *re_k[] = { "ROIDT_ENV_START", "ROIDT_ENV_END" };
    static const int32_t re_v[] = { 0, 1 };
    define_enum(env, exports, "RoidtEnvState", re_k, re_v, 2);

    return exports;
}

static napi_module g_module = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = NULL,
    .nm_register_func = Init,
    .nm_modname = "hmos_fusion_manager_napi",
    .nm_priv = NULL,
    .reserved = { 0 },
};

__attribute__((constructor)) void RegisterHmosFusionNapi(void) {
    napi_module_register(&g_module);
}

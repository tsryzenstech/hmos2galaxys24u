/*
 * napi bridge for the Android-window host.
 *
 * Registers the XComponent native callbacks to capture the surface's
 * OHNativeWindow, and exposes start(pkg,w,h) / stop() / postInput(kind,x,y,id)
 * to the ArkTS page. start() points the renderer at the per-package producer
 * socket "anbridge.<pkg>" and, once the surface exists, launches the renderer.
 */
#include <napi/native_api.h>
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <native_window/external_window.h>
#include <string>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <unistd.h>

extern "C" int  anbridge_start(OHNativeWindow *, int, int);
extern "C" void anbridge_stop();
extern "C" void anbridge_set_socket(const char *);
extern "C" void anbridge_post_input(int, int, int, int);
extern "C" void anbridge_resize(int, int);

namespace {
struct State {
    OHNativeWindow *win = nullptr;
    uint64_t w = 0, h = 0;
    bool surfaceReady = false;
    bool startPending = false;
};
State gState;

void TryStart() {
    if (gState.surfaceReady && gState.startPending && gState.win) {
        gState.startPending = false;
        anbridge_start(gState.win, (int)gState.w, (int)gState.h);
    }
}

void OnSurfaceCreated(OH_NativeXComponent *component, void *window) {
    gState.win = reinterpret_cast<OHNativeWindow *>(window);
    uint64_t w = 0, h = 0;
    OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
    gState.w = w; gState.h = h;
    gState.surfaceReady = true;
    TryStart();
}
void OnSurfaceChanged(OH_NativeXComponent *component, void *window) {
    uint64_t w = 0, h = 0;
    OH_NativeXComponent_GetXComponentSize(component, window, &w, &h);
    gState.w = w; gState.h = h;
    anbridge_resize((int)w, (int)h);
}
void OnSurfaceDestroyed(OH_NativeXComponent *, void *) {
    gState.surfaceReady = false;
    anbridge_stop();
}
void DispatchTouchEvent(OH_NativeXComponent *, void *) { /* touches come via ArkTS onTouch */ }

OH_NativeXComponent_Callback gCallback = {
    .OnSurfaceCreated   = OnSurfaceCreated,
    .OnSurfaceChanged   = OnSurfaceChanged,
    .OnSurfaceDestroyed = OnSurfaceDestroyed,
    .DispatchTouchEvent = DispatchTouchEvent,
};

/* ---- ArkTS-callable methods ---- */
napi_value JsStart(napi_env env, napi_callback_info info) {
    size_t argc = 3; napi_value argv[3] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    char pkg[96] = {0}; size_t pl = 0;
    napi_get_value_string_utf8(env, argv[0], pkg, sizeof(pkg), &pl);
    std::string sock = "anbridge";
    if (pl > 0 && std::string(pkg) != "unknown") { sock = std::string("anbridge.") + pkg; }
    anbridge_set_socket(sock.c_str());
    gState.startPending = true;
    TryStart();
    napi_value r; napi_get_boolean(env, true, &r); return r;
}
napi_value JsStop(napi_env env, napi_callback_info) {
    anbridge_stop();
    gState.startPending = false;
    napi_value r; napi_get_undefined(env, &r); return r;
}
napi_value JsPostInput(napi_env env, napi_callback_info info) {
    size_t argc = 4; napi_value argv[4] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    int32_t kind = 0, x = 0, y = 0, id = 0;
    napi_get_value_int32(env, argv[0], &kind);
    napi_get_value_int32(env, argv[1], &x);
    napi_get_value_int32(env, argv[2], &y);
    napi_get_value_int32(env, argv[3], &id);
    anbridge_post_input(kind, x, y, id);
    napi_value r; napi_get_undefined(env, &r); return r;
}

/* ---- control-socket RPC to the One UI agent (@anbridge.ctl), for the
 * capability bridges: notifications / media now-playing / media control.
 * Same 4-byte big-endian length + UTF-8 framing as the fusion napi. ---- */
bool CtlRpc(const std::string &cmd, std::string &out) {
    out.clear();
    int fd = -1;
    struct timeval tv = { 2, 0 };
    // 1) guest abstract socket relayed as "\0anbridge.ctl"
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un a; memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        const char *name = "anbridge.ctl";
        a.sun_path[0] = '\0';
        memcpy(a.sun_path + 1, name, strlen(name));
        socklen_t sl = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
        if (connect(fd, (struct sockaddr *)&a, sl) != 0) { close(fd); fd = -1; }
    }
    // 2) fallback to the shared pathname socket
    if (fd < 0) {
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        struct sockaddr_un a; memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", "/dev/hmos/anbridge_ctl.sock");
        if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { close(fd); return false; }
    }
    uint32_t clen = htonl((uint32_t)cmd.size());
    if (send(fd, &clen, 4, MSG_NOSIGNAL) != 4 ||
        send(fd, cmd.data(), cmd.size(), MSG_NOSIGNAL) != (ssize_t)cmd.size()) { close(fd); return false; }
    uint32_t rhdr = 0;
    if (recv(fd, &rhdr, 4, MSG_WAITALL) != 4) { close(fd); return false; }
    uint32_t rlen = ntohl(rhdr);
    if (rlen > 4u * 1024u * 1024u) { close(fd); return false; }
    out.resize(rlen);
    size_t got = 0;
    while (got < rlen) {
        ssize_t r = recv(fd, &out[got], rlen - got, 0);
        if (r <= 0) { close(fd); return false; }
        got += (size_t)r;
    }
    close(fd);
    return true;
}

std::string JsArgString(napi_env env, napi_value v) {
    char buf[128] = {0}; size_t n = 0;
    napi_get_value_string_utf8(env, v, buf, sizeof(buf), &n);
    return std::string(buf, n);
}

napi_value JsGetNotifications(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string pkg = (argc > 0) ? JsArgString(env, argv[0]) : "";
    std::string resp;
    if (!CtlRpc("NOTIFS " + pkg, resp) || resp.empty()) resp = "[]";
    napi_value r; napi_create_string_utf8(env, resp.c_str(), NAPI_AUTO_LENGTH, &r); return r;
}
napi_value JsGetMediaState(napi_env env, napi_callback_info) {
    std::string resp;
    if (!CtlRpc("MEDIA", resp) || resp.empty()) resp = "{}";
    napi_value r; napi_create_string_utf8(env, resp.c_str(), NAPI_AUTO_LENGTH, &r); return r;
}
napi_value JsSendMediaCommand(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string cmd = (argc > 0) ? JsArgString(env, argv[0]) : "";
    std::string resp;
    CtlRpc("MEDIACMD " + cmd, resp);
    napi_value r; napi_get_undefined(env, &r); return r;
}
// Android app launcher icon as PNG bytes (ICON op), for notification/large icons.
napi_value JsGetIconPng(napi_env env, napi_callback_info info) {
    size_t argc = 1; napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    std::string pkg = (argc > 0) ? JsArgString(env, argv[0]) : "";
    std::string resp;
    CtlRpc("ICON " + pkg, resp);
    napi_value ab; void *data = nullptr;
    napi_create_arraybuffer(env, resp.size(), &data, &ab);
    if (data && !resp.empty()) memcpy(data, resp.data(), resp.size());
    return ab;
}

void RegisterXComponentCallback(napi_env env, napi_value exports) {
    napi_value exportInstance = nullptr;
    if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &exportInstance) != napi_ok) return;
    OH_NativeXComponent *nativeXComponent = nullptr;
    if (napi_unwrap(env, exportInstance, reinterpret_cast<void **>(&nativeXComponent)) != napi_ok) return;
    if (nativeXComponent) OH_NativeXComponent_RegisterCallback(nativeXComponent, &gCallback);
}
} // namespace

EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        { "start",     nullptr, JsStart,     nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stop",      nullptr, JsStop,      nullptr, nullptr, nullptr, napi_default, nullptr },
        { "postInput", nullptr, JsPostInput, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getNotifications", nullptr, JsGetNotifications, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getMediaState",    nullptr, JsGetMediaState,    nullptr, nullptr, nullptr, napi_default, nullptr },
        { "sendMediaCommand", nullptr, JsSendMediaCommand, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getIconPng",       nullptr, JsGetIconPng,       nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    RegisterXComponentCallback(env, exports);
    return exports;
}
EXTERN_C_END

static napi_module anbridgeModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "anbridge",
    .nm_priv = nullptr,
    .reserved = {0},
};

extern "C" __attribute__((constructor)) void RegisterAnbridgeModule(void) {
    napi_module_register(&anbridgeModule);
}

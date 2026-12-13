/*
 * anbridge producer — Android (One UI) side, native half.
 *
 * Manages per-instance UNIX domain sockets (`SOCK_SEQPACKET`, either abstract
 * name "anbridge.<pkg>" when sockName has no leading '/' or filesystem path
 * "/dev/hmos/anbridge_<pkg>.sock" when sockName starts with '/').
 * Receives VirtualDisplay AHardwareBuffers, extracts dma-buf fds via socketpair
 * + AHardwareBuffer_sendHandleToUnixSocket, sends anbridge_frame_hdr + fd via
 * SCM_RIGHTS, and relays incoming anbridge_input_ev events to Java inject().
 */
#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/log.h>
#include <jni.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <atomic>

#include "../protocol/anbridge_proto.h"

#define DRM_FORMAT_ABGR8888   0x34324241u /* 'AB24' = RGBA8888 bytes */
#define DRM_FORMAT_MOD_LINEAR 0ULL
#define LOG(...) do { \
    __android_log_print(ANDROID_LOG_INFO, "anbridge-p", __VA_ARGS__); \
    fprintf(stderr, "anbridge-p: " __VA_ARGS__); fputc('\n', stderr); \
} while (0)

struct ServerCtx {
    int listen_fd = -1;
    std::atomic<int> client_fd{-1};
    std::atomic<bool> run{false};
    pthread_t thread{};
    jobject cb = nullptr;
    jmethodID cb_inject = nullptr;
    char sockname[108] = {0};
    bool is_path = false;
    std::atomic<bool> logged_first{false};
};

static JavaVM *g_vm = nullptr;

jint JNI_OnLoad(JavaVM *vm, void *) {
    g_vm = vm;
    return JNI_VERSION_1_6;
}

static int hb_fds(AHardwareBuffer *hb, int *out, int maxout) {
    int sp[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sp) < 0) return -1;
    if (AHardwareBuffer_sendHandleToUnixSocket(hb, sp[0]) != 0) {
        close(sp[0]); close(sp[1]); return -1;
    }
    char buf[256];
    char cbuf[CMSG_SPACE(sizeof(int) * 8)];
    struct iovec io = { buf, sizeof(buf) };
    struct msghdr mh = {};
    mh.msg_iov = &io; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    int n = 0;
    if (recvmsg(sp[1], &mh, 0) > 0) {
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
                int *p = (int *)CMSG_DATA(c);
                for (int i = 0; i < k && n < maxout; ++i) out[n++] = p[i];
            }
        }
    }
    close(sp[0]); close(sp[1]);
    return n;
}

static void *accept_loop(void *arg) {
    ServerCtx *ctx = reinterpret_cast<ServerCtx *>(arg);
    JNIEnv *env = nullptr;
    if (g_vm) g_vm->AttachCurrentThread(&env, nullptr);

    while (ctx->run.load()) {
        int c = accept(ctx->listen_fd, nullptr, nullptr);
        if (c < 0) break;
        int prev = ctx->client_fd.exchange(c);
        if (prev >= 0) { shutdown(prev, SHUT_RDWR); close(prev); }
        LOG("renderer connected on %s", ctx->sockname);

        for (;;) {
            anbridge_msg m;
            ssize_t r = recv(c, &m, sizeof(m), 0);
            if (r <= 0) break;
            if ((size_t)r < sizeof(anbridge_msg) || m.magic != ANBRIDGE_MAGIC) continue;
            if (m.type == ANBRIDGE_INPUT && env && ctx->cb && ctx->cb_inject) {
                const anbridge_input_ev &e = m.u.input;
                env->CallVoidMethod(ctx->cb, ctx->cb_inject, (jint)e.kind, (jint)e.x,
                                    (jint)e.y, (jint)e.pointer_id, (jint)e.key_code,
                                    (jint)e.value);
            }
        }
        int cur = ctx->client_fd.exchange(-1);
        if (cur >= 0) close(cur);
        LOG("renderer disconnected from %s", ctx->sockname);
    }

    if (g_vm && env) g_vm->DetachCurrentThread();
    return nullptr;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_anbridge_producer_Native_start(JNIEnv *env, jclass, jstring jSockName, jobject cb) {
    if (!g_vm) env->GetJavaVM(&g_vm);
    const char *sname = env->GetStringUTFChars(jSockName, nullptr);
    if (!sname || !*sname) {
        if (sname) env->ReleaseStringUTFChars(jSockName, sname);
        return 0;
    }

    auto *ctx = new ServerCtx();
    snprintf(ctx->sockname, sizeof(ctx->sockname), "%s", sname);
    ctx->is_path = (sname[0] == '/');
    env->ReleaseStringUTFChars(jSockName, sname);

    if (cb) {
        ctx->cb = env->NewGlobalRef(cb);
        jclass k = env->GetObjectClass(cb);
        ctx->cb_inject = env->GetMethodID(k, "inject", "(IIIIII)V");
        env->DeleteLocalRef(k);
    }

    ctx->listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (ctx->listen_fd < 0) {
        LOG("socket failed: %d", errno);
        if (ctx->cb) env->DeleteGlobalRef(ctx->cb);
        delete ctx;
        return 0;
    }

    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    socklen_t slen = 0;
    size_t nl = strlen(ctx->sockname);
    if (ctx->is_path) {
        unlink(ctx->sockname);
        if (nl >= sizeof(sa.sun_path)) nl = sizeof(sa.sun_path) - 1;
        memcpy(sa.sun_path, ctx->sockname, nl + 1);
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + nl + 1);
    } else {
        if (nl >= sizeof(sa.sun_path) - 1) nl = sizeof(sa.sun_path) - 2;
        sa.sun_path[0] = '\0';
        memcpy(sa.sun_path + 1, ctx->sockname, nl);
        slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nl);
    }

    if (bind(ctx->listen_fd, (struct sockaddr *)&sa, slen) < 0) {
        LOG("bind(%s) failed: %s", ctx->sockname, strerror(errno));
        close(ctx->listen_fd);
        if (ctx->cb) env->DeleteGlobalRef(ctx->cb);
        delete ctx;
        return 0;
    }
    if (ctx->is_path) chmod(ctx->sockname, 0666);

    listen(ctx->listen_fd, 4);
    ctx->run = true;
    pthread_create(&ctx->thread, nullptr, accept_loop, ctx);
    LOG("listening on %s%s", ctx->is_path ? "" : "@", ctx->sockname);
    return (jlong)(intptr_t)ctx;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_anbridge_producer_Native_sendFrame(JNIEnv *env, jclass, jlong handle,
                                             jobject hwbuffer, jlong bufferId, jlong presentNs) {
    auto *ctx = reinterpret_cast<ServerCtx *>((intptr_t)handle);
    if (!ctx) return -1;
    int cfd = ctx->client_fd.load();
    if (cfd < 0) return -1;

    AHardwareBuffer *hb = AHardwareBuffer_fromHardwareBuffer(env, hwbuffer);
    if (!hb) return -2;
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(hb, &d);

    if (!ctx->logged_first.exchange(true)) {
        LOG("first HB (%s): %ux%u fmt=%u layers=%u stride=%u usage=0x%llx",
            ctx->sockname, d.width, d.height, d.format, d.layers, d.stride,
            (unsigned long long)d.usage);
    }

    int fds[ANBRIDGE_MAX_PLANES];
    int nfds = hb_fds(hb, fds, ANBRIDGE_MAX_PLANES);
    if (nfds <= 0) return -3;

    anbridge_msg m = {};
    m.magic = ANBRIDGE_MAGIC;
    m.version = ANBRIDGE_VERSION;
    m.type = ANBRIDGE_FRAME;
    anbridge_frame_hdr &h = m.u.frame;
    h.width = d.width;
    h.height = d.height;
    h.fourcc = DRM_FORMAT_ABGR8888;
    h.modifier = DRM_FORMAT_MOD_LINEAR;
    h.nplanes = 1;
    h.nfds = 1;
    h.buffer_id = (uint64_t)bufferId;
    h.present_ns = (uint64_t)presentNs;
    h.planes[0].fd_index = 0;
    h.planes[0].offset = 0;
    h.planes[0].stride = d.stride * 4;

    char cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec io = { &m, sizeof(m) };
    struct msghdr mh = {};
    mh.msg_iov = &io; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fds[0], sizeof(int));

    ssize_t r = sendmsg(cfd, &mh, MSG_NOSIGNAL);
    for (int i = 0; i < nfds; ++i) close(fds[i]);
    return r > 0 ? 0 : -4;
}

extern "C" JNIEXPORT void JNICALL
Java_com_anbridge_producer_Native_stop(JNIEnv *env, jclass, jlong handle) {
    auto *ctx = reinterpret_cast<ServerCtx *>((intptr_t)handle);
    if (!ctx) return;
    ctx->run = false;
    int cfd = ctx->client_fd.exchange(-1);
    if (cfd >= 0) { shutdown(cfd, SHUT_RDWR); close(cfd); }
    if (ctx->listen_fd >= 0) {
        shutdown(ctx->listen_fd, SHUT_RDWR);
        close(ctx->listen_fd);
        ctx->listen_fd = -1;
    }
    if (ctx->is_path) unlink(ctx->sockname);
    pthread_join(ctx->thread, nullptr);
    if (ctx->cb && env) env->DeleteGlobalRef(ctx->cb);
    delete ctx;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_anbridge_producer_Native_bindUnixPath(JNIEnv *env, jclass, jstring jPath) {
    const char *p = env->GetStringUTFChars(jPath, nullptr);
    if (!p || !*p) {
        if (p) env->ReleaseStringUTFChars(jPath, p);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        env->ReleaseStringUTFChars(jPath, p);
        return -1;
    }
    struct sockaddr_un sa = {};
    sa.sun_family = AF_UNIX;
    size_t len = strlen(p);
    if (len >= sizeof(sa.sun_path)) len = sizeof(sa.sun_path) - 1;
    memcpy(sa.sun_path, p, len + 1);
    unlink(p);
    socklen_t slen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + len + 1);
    if (bind(fd, (struct sockaddr *)&sa, slen) < 0 || listen(fd, 8) < 0) {
        LOG("bindUnixPath(%s) failed: %s", p, strerror(errno));
        close(fd);
        env->ReleaseStringUTFChars(jPath, p);
        return -1;
    }
    chmod(p, 0666);
    env->ReleaseStringUTFChars(jPath, p);
    return fd;
}

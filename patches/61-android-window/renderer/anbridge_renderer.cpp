/*
 * anbridge renderer — HarmonyOS side.
 *
 * Receives Android gralloc buffers (dma-buf fds + anbridge_frame_hdr) over the
 * abstract Unix socket "\0anbridge", imports each as an EGLImage via
 * EGL_EXT_image_dma_buf_import(_modifiers) on Mesa freedreno, and draws it to an
 * OHNativeWindow (the launcher HAP's XComponent surface). Sends input events
 * (from the HAP) back to the producer.
 *
 * Build (shared .so for the HAP):
 *   SYSROOT=<ohos-sysroot> build/ohos-clang++ -O2 -std=c++17 -fPIC -shared \
 *     -o libanbridge_renderer.z.so renderer/anbridge_renderer.cpp \
 *     -lEGL -lGLESv3 -lnative_window
 * Standalone import tester (no HAP; renders to a pbuffer, reads back a texel):
 *   ... -DANBRIDGE_TEST -o anbridge_test ... && ./anbridge_test
 *
 * The renderer is driven by the HAP: anbridge_start(win) spawns the recv/draw
 * thread; anbridge_post_input() queues an event for the producer; anbridge_stop().
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <atomic>

#include "../protocol/anbridge_proto.h"

#ifndef ANBRIDGE_TEST
#include <native_window/external_window.h>   /* OHNativeWindow */
#endif

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID 0x00ffffffffffffffULL
#endif

#define LOGE(...) do { fprintf(stderr, "anbridge-r: " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ---- EGL extension entry points (resolved at runtime) ---- */
static PFNEGLCREATEIMAGEKHRPROC    pEglCreateImageKHR;
static PFNEGLDESTROYIMAGEKHRPROC   pEglDestroyImageKHR;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pGlEGLImageTargetTexture2DOES;

struct Renderer {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    GLuint prog = 0, vbo = 0, tex = 0;
    int sock = -1;                 /* connected to the producer */
    int win_w = 0, win_h = 0;
    std::atomic<bool> running{false};
    pthread_t thread{};
#ifndef ANBRIDGE_TEST
    OHNativeWindow *win = nullptr;
#endif
};
static Renderer g;

/* ---- GLES: a textured full-screen quad ---- */
static const char *kVS =
    "#version 300 es\n"
    "layout(location=0) in vec2 p;\n"
    "out vec2 uv;\n"
    "void main(){ uv=vec2((p.x+1.0)*0.5,(1.0-p.y)*0.5); gl_Position=vec4(p,0.0,1.0);} \n";
static const char *kFS =
    "#version 300 es\n"
    "#extension GL_OES_EGL_image_external_essl3 : require\n"
    "precision mediump float;\n"
    "uniform samplerExternalOES tex;\n"
    "in vec2 uv; out vec4 c;\n"
    "void main(){ c = texture(tex, uv);} \n";

static GLuint compile(GLenum t, const char *src) {
    GLuint s = glCreateShader(t);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512]; glGetShaderInfoLog(s, 512, nullptr, log); LOGE("shader: %s", log); }
    return s;
}

static bool gl_setup() {
    pEglCreateImageKHR  = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    pEglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    pGlEGLImageTargetTexture2DOES =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!pEglCreateImageKHR || !pGlEGLImageTargetTexture2DOES) { LOGE("missing EGL dma_buf import"); return false; }

    GLuint vs = compile(GL_VERTEX_SHADER, kVS), fs = compile(GL_FRAGMENT_SHADER, kFS);
    g.prog = glCreateProgram();
    glAttachShader(g.prog, vs); glAttachShader(g.prog, fs); glLinkProgram(g.prog);
    GLint ok = 0; glGetProgramiv(g.prog, GL_LINK_STATUS, &ok);
    if (!ok) { char log[512]; glGetProgramInfoLog(g.prog, 512, nullptr, log); LOGE("link: %s", log); return false; }

    static const float quad[] = { -1,-1,  1,-1, -1,1,  1,1 };
    glGenBuffers(1, &g.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glGenTextures(1, &g.tex);
    return true;
}

/* Import one received buffer as an EGLImage and bind it to g.tex (external). */
static EGLImageKHR import_frame(const anbridge_frame_hdr &h, const int *fds) {
    EGLint a[64]; int n = 0;
    a[n++] = EGL_WIDTH;  a[n++] = (EGLint)h.width;
    a[n++] = EGL_HEIGHT; a[n++] = (EGLint)h.height;
    a[n++] = EGL_LINUX_DRM_FOURCC_EXT; a[n++] = (EGLint)h.fourcc;
    const EGLint fdAttr[3]   = { EGL_DMA_BUF_PLANE0_FD_EXT,     EGL_DMA_BUF_PLANE1_FD_EXT,     EGL_DMA_BUF_PLANE2_FD_EXT };
    const EGLint offAttr[3]  = { EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT };
    const EGLint pitAttr[3]  = { EGL_DMA_BUF_PLANE0_PITCH_EXT,  EGL_DMA_BUF_PLANE1_PITCH_EXT,  EGL_DMA_BUF_PLANE2_PITCH_EXT };
    const EGLint modLo[3]    = { EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT };
    const EGLint modHi[3]    = { EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT };
    bool haveMod = (h.modifier != DRM_FORMAT_MOD_INVALID);
    for (uint32_t p = 0; p < h.nplanes && p < 3; ++p) {
        int fd = fds[h.planes[p].fd_index];
        a[n++] = fdAttr[p];  a[n++] = fd;
        a[n++] = offAttr[p]; a[n++] = (EGLint)h.planes[p].offset;
        a[n++] = pitAttr[p]; a[n++] = (EGLint)h.planes[p].stride;
        if (haveMod) {
            a[n++] = modLo[p]; a[n++] = (EGLint)(h.modifier & 0xffffffffu);
            a[n++] = modHi[p]; a[n++] = (EGLint)(h.modifier >> 32);
        }
    }
    a[n++] = EGL_NONE;
    EGLImageKHR img = pEglCreateImageKHR(g.dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                         (EGLClientBuffer)nullptr, a);
    if (img == EGL_NO_IMAGE_KHR) { LOGE("eglCreateImageKHR failed 0x%x (fourcc=%08x mod=%llx)",
                                        eglGetError(), h.fourcc, (unsigned long long)h.modifier); return img; }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g.tex);
    pGlEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, img);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    return img;
}

static void draw() {
    glViewport(0, 0, g.win_w, g.win_h);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(g.prog);
    glBindBuffer(GL_ARRAY_BUFFER, g.vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g.tex);
    glUniform1i(glGetUniformLocation(g.prog, "tex"), 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

/* ---- socket: recv one msg + its SCM_RIGHTS fds ---- */
static int recv_msg(int s, anbridge_msg *m, int *fds, int maxfds, int *nfds) {
    char cbuf[CMSG_SPACE(sizeof(int) * ANBRIDGE_MAX_PLANES)];
    struct iovec io = { m, sizeof(*m) };
    struct msghdr mh = {};
    mh.msg_iov = &io; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t r = recvmsg(s, &mh, 0);
    if (r <= 0) return -1;
    *nfds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            int *p = (int *)CMSG_DATA(c);
            for (int i = 0; i < k && *nfds < maxfds; ++i) fds[(*nfds)++] = p[i];
        }
    }
    if (m->magic != ANBRIDGE_MAGIC) { LOGE("bad magic"); return -1; }
    return 0;
}

static int connect_producer() {
    int s = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (s < 0) return -1;
    struct sockaddr_un sa = {}; sa.sun_family = AF_UNIX;
    sa.sun_path[0] = '\0';
    memcpy(sa.sun_path + 1, ANBRIDGE_SOCK_NAME, strlen(ANBRIDGE_SOCK_NAME));
    socklen_t len = offsetof(struct sockaddr_un, sun_path) + 1 + strlen(ANBRIDGE_SOCK_NAME);
    if (connect(s, (struct sockaddr *)&sa, len) < 0) { close(s); return -1; }
    return s;
}

/* Public: queue an input event for the producer (called by the HAP on touch). */
extern "C" void anbridge_post_input(const anbridge_input_ev *ev) {
    if (g.sock < 0) return;
    anbridge_msg m = {}; m.magic = ANBRIDGE_MAGIC; m.version = ANBRIDGE_VERSION;
    m.type = ANBRIDGE_INPUT; m.u.input = *ev;
    (void)send(g.sock, &m, sizeof(m), MSG_NOSIGNAL);
}

static void *loop(void *) {
    g.sock = connect_producer();
    if (g.sock < 0) { LOGE("cannot connect producer socket"); return nullptr; }
    anbridge_msg hello = {}; hello.magic = ANBRIDGE_MAGIC; hello.version = ANBRIDGE_VERSION;
    hello.type = ANBRIDGE_HELLO;
    hello.u.hello = { (uint32_t)g.win_w, (uint32_t)g.win_h, 420, 60000 };
    send(g.sock, &hello, sizeof(hello), MSG_NOSIGNAL);

    EGLImageKHR cur = EGL_NO_IMAGE_KHR;
    uint64_t curid = 0;
    while (g.running.load()) {
        anbridge_msg m; int fds[ANBRIDGE_MAX_PLANES]; int nfds = 0;
        if (recv_msg(g.sock, &m, fds, ANBRIDGE_MAX_PLANES, &nfds) < 0) break;
        if (m.type != ANBRIDGE_FRAME) continue;
        EGLImageKHR img = import_frame(m.u.frame, fds);
        for (int i = 0; i < nfds; ++i) close(fds[i]);   /* EGL dup'd them */
        if (img == EGL_NO_IMAGE_KHR) continue;
        draw();
        eglSwapBuffers(g.dpy, g.surf);
        /* release the previous buffer back to the producer */
        if (cur != EGL_NO_IMAGE_KHR) {
            pEglDestroyImageKHR(g.dpy, cur);
            anbridge_msg r = {}; r.magic = ANBRIDGE_MAGIC; r.version = ANBRIDGE_VERSION;
            r.type = ANBRIDGE_RELEASE; r.u.buffer_id = curid;
            send(g.sock, &r, sizeof(r), MSG_NOSIGNAL);
        }
        cur = img; curid = m.u.frame.buffer_id;
    }
    if (cur != EGL_NO_IMAGE_KHR) pEglDestroyImageKHR(g.dpy, cur);
    close(g.sock); g.sock = -1;
    return nullptr;
}

static bool egl_init_window(int w, int h) {
    g.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(g.dpy, nullptr, nullptr);
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfgAttr[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE,8, EGL_GREEN_SIZE,8, EGL_BLUE_SIZE,8, EGL_ALPHA_SIZE,8, EGL_NONE };
    EGLConfig cfg; EGLint ncfg = 0;
    eglChooseConfig(g.dpy, cfgAttr, &cfg, 1, &ncfg);
    const EGLint ctxAttr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    g.ctx = eglCreateContext(g.dpy, cfg, EGL_NO_CONTEXT, ctxAttr);
#ifndef ANBRIDGE_TEST
    g.surf = eglCreateWindowSurface(g.dpy, cfg, (EGLNativeWindowType)g.win, nullptr);
#else
    const EGLint pb[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    g.surf = eglCreatePbufferSurface(g.dpy, cfg, pb);
#endif
    if (g.surf == EGL_NO_SURFACE) { LOGE("no EGL surface 0x%x", eglGetError()); return false; }
    eglMakeCurrent(g.dpy, g.surf, g.surf, g.ctx);
    g.win_w = w; g.win_h = h;
    return gl_setup();
}

#ifndef ANBRIDGE_TEST
/* Called by the HAP's XComponent OnSurfaceCreated with the native window + size. */
extern "C" int anbridge_start(OHNativeWindow *win, int w, int h) {
    g.win = win;
    if (!egl_init_window(w, h)) return -1;
    g.running = true;
    return pthread_create(&g.thread, nullptr, loop, nullptr);
}
extern "C" void anbridge_stop() {
    g.running = false;
    if (g.sock >= 0) shutdown(g.sock, SHUT_RDWR);
    pthread_join(g.thread, nullptr);
    eglMakeCurrent(g.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}
#else
/* Standalone test: connect, import+draw one frame, read back centre texel. */
int main() {
    if (!egl_init_window(1080, 2340)) return 1;
    g.sock = connect_producer();
    if (g.sock < 0) { LOGE("no producer; run anbridge_producer first"); return 2; }
    anbridge_msg m; int fds[ANBRIDGE_MAX_PLANES]; int nfds = 0;
    /* skip to first FRAME */
    for (;;) { if (recv_msg(g.sock, &m, fds, ANBRIDGE_MAX_PLANES, &nfds) < 0) return 3;
               if (m.type == ANBRIDGE_FRAME) break; }
    EGLImageKHR img = import_frame(m.u.frame, fds);
    for (int i = 0; i < nfds; ++i) close(fds[i]);
    if (img == EGL_NO_IMAGE_KHR) { LOGE("IMPORT FAILED"); return 4; }
    draw(); glFinish();
    unsigned char px[4] = {0};
    glReadPixels(g.win_w/2, g.win_h/2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    LOGE("IMPORT OK, centre texel = %u %u %u %u", px[0], px[1], px[2], px[3]);
    return 0;
}
#endif

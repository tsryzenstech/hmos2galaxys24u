/*
 * anbridge wire protocol — shared by the Android producer and the HarmonyOS
 * renderer. One kernel, no PID namespace: dma-buf fds pass over a Unix socket
 * via SCM_RIGHTS and are valid on both sides.
 *
 * Framing on the stream socket (abstract name "\0anbridge", SOCK_SEQPACKET):
 *   producer -> renderer:  [anbridge_msg] then, for FRAME, N fds as SCM_RIGHTS.
 *   renderer -> producer:  [anbridge_msg] INPUT events (no fds).
 * All integers little-endian (same arch, aarch64, both ends).
 */
#ifndef ANBRIDGE_PROTO_H
#define ANBRIDGE_PROTO_H
#include <stdint.h>

#define ANBRIDGE_SOCK_NAME   "anbridge"      /* abstract: '\0' + this */
#define ANBRIDGE_MAGIC       0x414E4252u      /* "ANBR" */
#define ANBRIDGE_VERSION     1u
#define ANBRIDGE_MAX_PLANES  4

enum anbridge_type {
    ANBRIDGE_HELLO   = 1,   /* renderer<->producer handshake (geometry) */
    ANBRIDGE_FRAME   = 2,   /* producer->renderer: one buffer, fds attached */
    ANBRIDGE_RELEASE = 3,   /* renderer->producer: buffer id is free again  */
    ANBRIDGE_INPUT   = 4,   /* renderer->producer: a pointer/key event      */
    ANBRIDGE_BYE     = 5,
};

/* One gralloc buffer described for EGL_LINUX_DMA_BUF_EXT import. `fourcc` is a
 * DRM_FORMAT_* code; `modifier` is the DRM format modifier (Qualcomm UBWC etc.).
 * `nfds` dma-buf fds follow the message as SCM_RIGHTS, in plane order; a plane's
 * `fd_index` selects which. */
struct anbridge_frame_hdr {
    uint32_t width;
    uint32_t height;
    uint32_t fourcc;        /* DRM_FORMAT_ABGR8888, etc. */
    uint64_t modifier;      /* DRM_FORMAT_MOD_* (UBWC = QCOM_COMPRESSED) */
    uint32_t nplanes;
    uint32_t nfds;
    uint64_t buffer_id;     /* opaque; echoed back in RELEASE */
    uint64_t present_ns;    /* producer timestamp */
    struct {
        uint32_t fd_index;
        uint32_t offset;
        uint32_t stride;
    } planes[ANBRIDGE_MAX_PLANES];
};

/* Pointer/key event, coordinates already mapped to the virtual-display pixel
 * space by the renderer (0..width-1, 0..height-1). */
enum anbridge_input_kind {
    ANBRIDGE_IN_DOWN = 1, ANBRIDGE_IN_MOVE = 2, ANBRIDGE_IN_UP = 3,
    ANBRIDGE_IN_KEY  = 4, ANBRIDGE_IN_SCROLL = 5,
};
struct anbridge_input_ev {
    uint32_t kind;          /* anbridge_input_kind */
    int32_t  x, y;          /* virtual-display pixels (pointer events) */
    int32_t  pointer_id;    /* multi-touch slot */
    int32_t  key_code;      /* Android keycode (ANBRIDGE_IN_KEY) */
    int32_t  value;         /* key down=1/up=0; scroll delta */
    uint64_t event_ns;
};

struct anbridge_hello {
    uint32_t width, height; /* desired virtual-display size + density */
    uint32_t density_dpi;
    uint32_t refresh_mhz;
};

struct anbridge_msg {
    uint32_t magic;         /* ANBRIDGE_MAGIC */
    uint32_t version;       /* ANBRIDGE_VERSION */
    uint32_t type;          /* anbridge_type */
    uint32_t pad;
    union {
        struct anbridge_frame_hdr frame;
        struct anbridge_input_ev  input;
        struct anbridge_hello     hello;
        uint64_t                  buffer_id;   /* RELEASE */
    } u;
};

#endif /* ANBRIDGE_PROTO_H */

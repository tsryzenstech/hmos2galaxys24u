/*
 * cam_proto.h: the camera bridge's protocol, between the HarmonyOS camera VDI (src/camera, in camera_host)
 * and hmos-camera on One UI's side. Shared by both; plain C structs, little endian, one ABI (aarch64).
 *
 * A unix SOCK_SEQPACKET socket, /dev/hmos/camera.sock in the guest; one client at a time. Every message is a
 * camp_hdr plus 'len' bytes. Requests (guest -> host) are answered by one CAMP_REPLY with the same seq; frames
 * and errors come unasked (seq 0).
 *
 * Pictures travel through shared memory: CAMP_CONFIG's reply carries one memfd per stream (SCM_RIGHTS, in
 * stream order) with 'slots' places of 'slotSize' bytes. The host writes a picture into a free place and sends
 * CAMP_FRAME; the place is the guest's until it sends CAMP_RELEASE. A YUV picture is NV12, tightly packed
 * (Y plane width x height, then CbCr interleaved, width bytes a row); a still is the JPEG file.
 *
 * License: Apache-2.0
 */
#pragma once
#include <stdint.h>

#define HMOS_CAMERA_SOCKET "/dev/hmos/camera.sock"
#define CAMP_MAGIC 0x4d414348u /* "HCAM" */
#define CAMP_VERSION 1

enum camp_type {
    CAMP_HELLO = 1,     /* -> u32 version; reply: u32 count + count x camp_cam */
    CAMP_OPEN = 2,      /* i32 camera index; reply status (-2 in use, -1 other) */
    CAMP_CLOSE = 3,     /* - */
    CAMP_CONFIG = 4,    /* u32 n + n x camp_stream; reply: n x camp_stream_buf + n memfds */
    CAMP_START = 5,     /* camp_start: the repeating request */
    CAMP_STOP = 6,      /* - */
    CAMP_STILL = 7,     /* camp_start (record ignored): one still on the streams in mask */
    CAMP_SETTINGS = 8,  /* camp_settings: the repeating request from now on */
    CAMP_RELEASE = 9,   /* camp_release: a place is free again (no reply) */
    CAMP_REPLY = 0x100,
    CAMP_FRAME = 0x101, /* camp_frame */
    CAMP_ERROR = 0x102, /* i32 code: the camera failed (device error) or was lost */
};

struct camp_hdr {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t seq;
    uint32_t len;
    int32_t status; /* replies */
};

struct camp_size {
    int32_t w, h;
    int64_t minFrameNs; /* 0: unknown */
};

#define CAMP_MAX_SIZES 48
struct camp_cam {
    char name[48];        /* the provider's name, e.g. device@1.1/internal/0 */
    int32_t facing;       /* 0 front, 1 back, 2 external */
    int32_t orientation;  /* degrees the picture must turn clockwise to stand upright */
    float focal;          /* mm */
    float minFocus;       /* diopters, 0 = fixed focus */
    float physW, physH;   /* sensor, mm */
    float aperture;
    int32_t activeW, activeH;
    int32_t flash;
    float zoomMin, zoomMax;
    int32_t aeCompMin, aeCompMax, aeCompStepNum, aeCompStepDen;
    int32_t hwLevel;
    int32_t jpegMax;
    int32_t nAf;
    uint8_t af[8];        /* Android AF modes */
    int32_t nAe;
    uint8_t ae[8];
    int32_t nStab;
    uint8_t stab[4];
    int32_t nFps;
    int32_t fps[16][2];
    int32_t nYuv;
    struct camp_size yuv[CAMP_MAX_SIZES];
    int32_t nJpeg;
    struct camp_size jpeg[CAMP_MAX_SIZES];
    int32_t physicalOf;   /* -1, or the index of the logical camera this one sits behind */
    int32_t reserved[7];
};

enum camp_kind { CAMP_YUV = 0, CAMP_JPEG = 1 };

struct camp_stream {
    int32_t id;
    int32_t width, height;
    int32_t kind;
};

struct camp_stream_buf {
    int32_t id;
    int32_t slots;
    uint32_t slotSize;
    int32_t reserved;
};

/* Android control values (the guest maps HarmonyOS' modes to them); -1 = the template's own */
struct camp_settings {
    int32_t fpsMin, fpsMax;   /* 0 = template */
    int32_t afMode;
    int32_t afTrigger;        /* one shot: 1 start, 2 cancel */
    int32_t aeMode;
    int32_t aeLock;
    int32_t aeComp;           /* steps; INT32_MIN = template */
    int32_t awbMode;
    int32_t awbLock;
    int32_t flashMode;
    int32_t videoStab;
    int32_t faceDetect;
    float zoom;               /* 0 = template */
    int32_t jpegOrientation;  /* -1 */
    int32_t jpegQuality;      /* -1 */
    int32_t afRegion[5];      /* x0 y0 x1 y1 weight in active array pixels; weight 0 = none */
    int32_t aeRegion[5];
    int32_t reserved[6];
};

struct camp_start {
    uint32_t streamMask;      /* bit = stream id */
    int32_t record;           /* the video template */
    struct camp_settings s;
};

struct camp_frame {
    int32_t streamId;
    int32_t slot;
    uint32_t size;
    int32_t width, height;
    int32_t still;
    int64_t timestampNs;
    uint32_t frameNumber;
    int32_t afState;          /* Android AF/AE state of the frame's result, -1 unknown */
    int32_t aeState;
    int32_t reserved[3];
};

struct camp_release {
    int32_t streamId;
    int32_t slot;
};

static inline void camp_settings_default(struct camp_settings *s)
{
    struct camp_settings z = {
        0, 0, -1, 0, -1, -1, (int32_t)0x80000000, -1, -1, -1, -1, -1, 0.0f, -1, -1,
        { 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0 },
    };
    *s = z;
}

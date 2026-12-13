/*
 * hmos_camera_vdi.cpp: HarmonyOS' camera VDI (camera_host, OpenHarmony camera VDI v1_0) for the Galaxy S24 Ultra.
 *
 * The cameras are One UI's: hmos-camera (src/camera-bridge) drives Samsung's camera provider HAL on the host
 * side and hands pictures over through /dev/hmos/camera.sock (cam_proto.h). This VDI is the other end:
 *   - the back and the front camera, with abilities made from the HAL's characteristics;
 *   - each HarmonyOS stream (preview, video, photo, analyze) is one HAL stream of the same size: YUV ones come
 *     as NV12 and are written into the stream's surface buffers as the consumer asked (NV12, NV21 or RGBA),
 *     photos come as the HAL's JPEG;
 *   - capture settings (zoom, focus, exposure, flash, frame rate, JPEG rotation and quality) are mapped to the
 *     HAL's controls.
 * Installed in place of the USB camera VDI (libcamera_external_usb_camera.so, the one camera_host_config.hcb
 * lists); patches/47-camera.
 *
 * License: Apache-2.0
 */
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <mutex>
#include <poll.h>
#include <set>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <time.h>
#include <unistd.h>

#include "v1_0/icamera_device_vdi.h"
#include "v1_0/icamera_host_vdi.h"
#include "v1_0/ioffline_stream_operator_vdi.h"
#include "v1_0/istream_operator_vdi.h"
#include "buffer_extra_data.h"
#include "surface.h"
#include "surface_buffer.h"

#include "cam_proto.h"
#include "oh_meta.h"

extern "C" int HiLogPrint(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...);

/* hilog (camera_host's uid may not write /dev/kmsg, so its lines were lost), and kmsg where it can, which
 * hmos-host copies into the session log */
void HmosCamLog(const char *fmt, ...)
{
    static int kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    char b[512];
    int n = snprintf(b, sizeof(b), "hmos-camera: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b + n, sizeof(b) - size_t(n), fmt, ap);
    va_end(ap);
    if (kmsg >= 0)
        (void)write(kmsg, b, strlen(b));
    /* LOG_CORE, ERROR for "E ..." lines else INFO; the camera's domain */
    HiLogPrint(3, b[n] == 'E' ? 6 : 4, 0xD002B00, "hmos-camera", "%{public}s", b + n);
}

namespace hmoscam {

using namespace OHOS;
using namespace OHOS::VDI::Camera::V1_0;
/* also in OHOS (ipc_types.h): the camera's win */
using OHOS::VDI::Camera::V1_0::NO_ERROR;
using OHOS::VDI::Camera::V1_0::UNKNOWN_ERROR;
using OHOS::VDI::Camera::V1_0::INVALID_ARGUMENT;

#define LOGI(...) HmosCamLog("I " __VA_ARGS__)
#define LOGE(...) HmosCamLog("E " __VA_ARGS__)

static int64_t clock_ns(clockid_t c)
{
    struct timespec t;
    clock_gettime(c, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/* ---- the socket to hmos-camera ---- */

class Link {
public:
    static Link &get()
    {
        static Link l;
        return l;
    }

    bool ensure()
    {
        std::lock_guard<std::mutex> g(connMu_);
        if (fd_ >= 0)
            return true;
        struct sockaddr_un a = {};
        a.sun_family = AF_UNIX;
        snprintf(a.sun_path, sizeof(a.sun_path), "%s", HMOS_CAMERA_SOCKET);
        /* The bridge daemon (hmos-camera, started by hmos-host) can come up a moment after camera_host
         * loads this VDI at boot. Retry the connect briefly (up to ~3 s) so camera_service gets the
         * cameras on its first probe, instead of seeing an empty host, failing AddCameraHost and looping
         * ("Failed to get ICameraHost" x70 -> black/crash on the first camera open). Re-create the socket
         * each attempt: a failed connect() can leave a SEQPACKET socket unusable for a retry. */
        int s = -1;
        for (int i = 0; i < 15; i++) {
            s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
            if (s >= 0 && connect(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0)
                break;
            if (s >= 0) {
                close(s);
                s = -1;
            }
            usleep(200 * 1000);
        }
        if (s < 0) {
            LOGE("hmos-camera not reachable at %s: %d", HMOS_CAMERA_SOCKET, errno);
            return false;
        }
        fd_ = s;
        if (rx_.joinable())
            rx_.join();
        rx_ = std::thread([this, s] { rxLoop(s); });
        uint32_t v = CAMP_VERSION;
        std::vector<uint8_t> r;
        connMu_.unlock();
        int st = request(CAMP_HELLO, &v, 4, &r, nullptr, 15000);
        connMu_.lock();
        cams.clear();
        uint32_t n = 0;
        if (st == 0 && r.size() >= 4) {
            memcpy(&n, r.data(), 4);
            for (uint32_t i = 0; i < n && 4 + (i + 1) * sizeof(camp_cam) <= r.size(); i++) {
                camp_cam c;
                memcpy(&c, r.data() + 4 + i * sizeof(camp_cam), sizeof(c));
                cams.push_back(c);
            }
        }
        LOGI("hmos-camera: %zu cameras", cams.size());
        return fd_ >= 0;
    }

    int request(uint16_t type, const void *p, size_t len, std::vector<uint8_t> *reply = nullptr,
                std::vector<int> *fds = nullptr, int timeoutMs = 8000)
    {
        uint32_t seq;
        {
            std::lock_guard<std::mutex> l(mu_);
            seq = seq_++;
            pending_[seq] = Rep();
        }
        if (!send(type, seq, p, len)) {
            std::lock_guard<std::mutex> l(mu_);
            pending_.erase(seq);
            return -100;
        }
        std::unique_lock<std::mutex> l(mu_);
        bool ok = cv_.wait_for(l, std::chrono::milliseconds(timeoutMs), [&] { return pending_[seq].done; });
        Rep r = std::move(pending_[seq]);
        pending_.erase(seq);
        if (!ok) {
            LOGE("request %u timed out", type);
            return -101;
        }
        if (reply)
            *reply = std::move(r.data);
        if (fds)
            *fds = std::move(r.fds);
        else
            for (int f : r.fds)
                close(f);
        return r.status;
    }

    void post(uint16_t type, const void *p, size_t len) { send(type, 0, p, len); }

    void setSinks(std::function<void(const camp_frame &)> f, std::function<void(int)> e)
    {
        std::lock_guard<std::mutex> l(mu_);
        frameSink_ = std::move(f);
        errSink_ = std::move(e);
    }

    std::vector<camp_cam> cams;

private:
    struct Rep {
        bool done = false;
        int32_t status = 0;
        std::vector<uint8_t> data;
        std::vector<int> fds;
    };
    int fd_ = -1;
    std::thread rx_;
    std::mutex connMu_, mu_, sendMu_;
    std::condition_variable cv_;
    uint32_t seq_ = 1;
    std::map<uint32_t, Rep> pending_;
    std::function<void(const camp_frame &)> frameSink_;
    std::function<void(int)> errSink_;

    bool send(uint16_t type, uint32_t seq, const void *p, size_t len)
    {
        std::vector<uint8_t> b(sizeof(camp_hdr) + len);
        camp_hdr h = { CAMP_MAGIC, type, 0, seq, uint32_t(len), 0 };
        memcpy(b.data(), &h, sizeof(h));
        if (len)
            memcpy(b.data() + sizeof(h), p, len);
        std::lock_guard<std::mutex> l(sendMu_);
        return fd_ >= 0 && ::send(fd_, b.data(), b.size(), MSG_NOSIGNAL) == ssize_t(b.size());
    }

    void rxLoop(int s)
    {
        std::vector<uint8_t> buf(512 * 1024);
        char ctl[CMSG_SPACE(sizeof(int) * 16)];
        while (true) {
            struct iovec iov = { buf.data(), buf.size() };
            struct msghdr m = {};
            m.msg_iov = &iov;
            m.msg_iovlen = 1;
            m.msg_control = ctl;
            m.msg_controllen = sizeof(ctl);
            ssize_t n = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
            if (n <= 0)
                break;
            std::vector<int> fds;
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                    size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                    for (size_t i = 0; i < k; i++) {
                        int f;
                        memcpy(&f, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
                        fds.push_back(f);
                    }
                }
            camp_hdr h;
            if (size_t(n) < sizeof(h)) {
                for (int f : fds)
                    close(f);
                continue;
            }
            memcpy(&h, buf.data(), sizeof(h));
            const uint8_t *p = buf.data() + sizeof(h);
            size_t len = std::min(size_t(h.len), size_t(n) - sizeof(h));
            if (h.type == CAMP_REPLY) {
                std::lock_guard<std::mutex> l(mu_);
                auto it = pending_.find(h.seq);
                if (it != pending_.end()) {
                    it->second.done = true;
                    it->second.status = h.status;
                    it->second.data.assign(p, p + len);
                    it->second.fds = fds;
                    fds.clear();
                }
                cv_.notify_all();
            } else if (h.type == CAMP_FRAME && len >= sizeof(camp_frame)) {
                camp_frame f;
                memcpy(&f, p, sizeof(f));
                std::function<void(const camp_frame &)> sink;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    sink = frameSink_;
                }
                if (sink) {
                    sink(f);
                } else {
                    camp_release r = { f.streamId, f.slot }; /* nobody to take it: the place is free again */
                    post(CAMP_RELEASE, &r, sizeof(r));
                }
            } else if (h.type == CAMP_ERROR) {
                int32_t code = -1;
                if (len >= 4)
                    memcpy(&code, p, 4);
                std::function<void(int)> sink;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    sink = errSink_;
                }
                if (sink)
                    sink(code);
            }
            for (int f : fds)
                close(f);
        }
        LOGE("hmos-camera went away");
        {
            std::lock_guard<std::mutex> g(sendMu_);
            close(s);
            fd_ = -1;
        }
        std::function<void(int)> sink;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (auto &p : pending_)
                p.second.done = true, p.second.status = -102;
            cv_.notify_all();
            sink = errSink_;
        }
        if (sink)
            sink(-102);
    }
};

/* ---- HarmonyOS settings -> the HAL's controls ---- */

static void apply_settings(const std::vector<uint8_t> &vec, camp_settings &s, bool recording)
{
    ohmeta::Meta m;
    if (vec.empty() || !m.fromVec(vec))
        return;
    const ohmeta::Item *e;
    if ((e = m.find(ohmeta::CONTROL_ZOOM_RATIO)) && e->count)
        s.zoom = e->f(0);
    if ((e = m.find(ohmeta::CONTROL_FPS_RANGES)) && e->count >= 2) {
        s.fpsMin = e->i32(0);
        s.fpsMax = e->i32(1);
    }
    if ((e = m.find(ohmeta::CONTROL_FOCUS_MODE)) && e->count) {
        switch (e->u8(0)) {
        case ohmeta::FOCUS_MODE_MANUAL: s.afMode = 0; break;                 /* OFF */
        case ohmeta::FOCUS_MODE_CONTINUOUS_AUTO: s.afMode = recording ? 3 : 4; break; /* CONTINUOUS_VIDEO/PICTURE */
        case ohmeta::FOCUS_MODE_AUTO: s.afMode = 1; s.afTrigger = 1; break; /* AUTO + start */
        case ohmeta::FOCUS_MODE_LOCKED: s.afMode = 1; break;
        }
    }
    if ((e = m.find(ohmeta::CONTROL_EXPOSURE_MODE)) && e->count)
        s.aeLock = e->u8(0) == ohmeta::EXPOSURE_MODE_LOCKED ? 1 : 0;
    if ((e = m.find(ohmeta::CONTROL_AE_LOCK)) && e->count)
        s.aeLock = e->u8(0) ? 1 : 0;
    if ((e = m.find(ohmeta::CONTROL_AE_EXPOSURE_COMPENSATION)) && e->count)
        s.aeComp = e->i32(0);
    if ((e = m.find(ohmeta::CONTROL_FLASH_MODE)) && e->count) {
        switch (e->u8(0)) {
        case ohmeta::FLASH_MODE_CLOSE: s.aeMode = 1; s.flashMode = 0; break;
        case ohmeta::FLASH_MODE_OPEN: s.aeMode = 3; s.flashMode = 0; break;       /* ON_ALWAYS_FLASH */
        case ohmeta::FLASH_MODE_AUTO: s.aeMode = 2; s.flashMode = 0; break;       /* ON_AUTO_FLASH */
        case ohmeta::FLASH_MODE_ALWAYS_OPEN: s.aeMode = 1; s.flashMode = 2; break; /* TORCH */
        }
    }
    if ((e = m.find(ohmeta::CONTROL_AWB_MODE)) && e->count)
        s.awbMode = e->u8(0); /* same numbering as Android's */
    if ((e = m.find(ohmeta::CONTROL_AWB_LOCK)) && e->count)
        s.awbLock = e->u8(0) ? 1 : 0;
    if ((e = m.find(ohmeta::CONTROL_VIDEO_STABILIZATION_MODE)) && e->count)
        s.videoStab = e->u8(0) == ohmeta::STAB_OFF ? 0 : 1;
    if ((e = m.find(ohmeta::JPEG_ORIENTATION)) && e->count)
        s.jpegOrientation = ((e->i32(0) % 360) + 360) % 360;
    if ((e = m.find(ohmeta::JPEG_QUALITY)) && e->count) {
        int q = e->u8(0);
        s.jpegQuality = q == ohmeta::JPEG_LEVEL_LOW ? 70 : q == ohmeta::JPEG_LEVEL_MIDDLE ? 85 : q <= 2 ? 95 : q;
    }
}

/* ---- abilities ---- */

static bool usable_yuv(const camp_size &s) { return s.w * s.h <= 1920 * 1440 && s.w >= 320; }
static bool usable_jpeg(const camp_size &s) { return s.w * s.h <= 4080 * 3072 && s.w >= 640; }

/* The Camera app takes its photo size from its own product tables (cmsParamConfig.json: 4:3 4096x3072, 1:1
 * 3072x3072, full 4096x1888, 16:9 4096x2304) as a YUV photo it encodes itself, whatever the abilities list;
 * CanAddOutput refuses a profile not listed and the app restarts its session for ever. These sizes are
 * listed as YUV stills and filled from the largest HAL YUV size of the same shape (crop and scale). */
static const camp_size kAppPhoto[] = { { 4096, 3072, 0 }, { 3072, 3072, 0 }, { 4096, 2304, 0 }, { 4096, 1888, 0 } };

/* HDI operation modes the streams are listed for. The Camera app offers its own mode list whatever the camera
 * reports, and a mode without stream configurations fails CommitConfig ("operationMode:N not found in supported
 * streams"): a black preview that also locks the session for the next mode. Photo-like modes get preview +
 * still, video-like ones also video; slow motion and high frame rate (6, 13) need fps the bridge does not run. */
static const int kModes[] = { 0, 1, 2, 3 /* portrait */, 4 /* night */, 5 /* professional */, 8 /* capture macro */,
                              9 /* video macro */, 11 /* pro photo */, 12 /* pro video */, 14 /* high-res photo */,
                              16 /* quick shot */, 17 /* light painting */, 18 /* panorama */, 19 /* timelapse */,
                              20 /* aperture video */ };
static bool mode_records(int mode)
{
    return mode == 0 || mode == 2 || mode == 9 || mode == 12 || mode == 19 || mode == 20;
}

static bool is_app_photo(int w, int h)
{
    for (auto &a : kAppPhoto)
        if (a.w == w && a.h == h)
            return true;
    return false;
}

/* the HAL YUV size that feeds a w x h picture: the same size if the HAL has it, else the largest of about the
 * same shape, else the largest */
static camp_size host_yuv_for(const camp_cam &c, int w, int h)
{
    camp_size best = { 0, 0, 0 }, any = { 0, 0, 0 };
    for (int i = 0; i < c.nYuv; i++) {
        const camp_size &s = c.yuv[i];
        if (s.w == w && s.h == h)
            return s;
        if (s.w * s.h > 4096 * 3072)
            continue;
        if (int64_t(s.w) * s.h > int64_t(any.w) * any.h)
            any = s;
        double ra = double(s.w) / s.h, rb = double(w) / h;
        if (std::fabs(ra - rb) / rb < 0.02 && int64_t(s.w) * s.h > int64_t(best.w) * best.h)
            best = s;
    }
    return best.w ? best : any;
}

static std::vector<uint8_t> make_ability(const camp_cam &c)
{
    using namespace ohmeta;
    Meta m;
    m.u8(ABILITY_CAMERA_POSITION, { uint8_t(c.facing == 0 ? POSITION_FRONT : c.facing == 1 ? POSITION_BACK : POSITION_OTHER) });
    /* UNSPECIFIED is CameraType.CAMERA_TYPE_DEFAULT for apps: the Camera app opens the DEFAULT camera of a
     * position and finds none while the cameras say WIDE_ANGLE */
    m.u8(ABILITY_CAMERA_TYPE, { uint8_t(TYPE_UNSPECIFIED) });
    m.u8(ABILITY_CAMERA_CONNECTION_TYPE, { uint8_t(CONNECTION_BUILTIN) });
    std::vector<int32_t> fps;
    int fpsMax = 30;
    for (int i = 0; i < c.nFps; i++) {
        fps.push_back(c.fps[i][0]);
        fps.push_back(c.fps[i][1]);
    }
    if (fps.empty())
        fps = { 15, 30, 30, 30 };
    m.i32(ABILITY_FPS_RANGES, fps);
    m.u8(ABILITY_CAMERA_MODES, { 1, 2 }); /* CAPTURE, VIDEO (NORMAL is always there) */
    m.i32(SENSOR_ORIENTATION, { c.orientation });
    m.f32(ABILITY_FOCAL_LENGTH, { c.focal > 0 ? c.focal : 4.0f });
    /* 35 mm equivalent focal length: focal * 43.27 mm (full-frame diagonal) / sensor diagonal */
    int32_t eqFocal = c.facing == 0 ? 26 : 24;
    if (c.focal > 0 && c.physW > 0 && c.physH > 0)
        eqFocal = int32_t(c.focal * 43.27f / std::sqrt(c.physW * c.physW + c.physH * c.physH) + 0.5f);
    m.i32(ABILITY_LENS_EQUIVALENT_FOCUS, { eqFocal });

    std::vector<uint8_t> focus;
    bool afAuto = false, afCont = false;
    for (int i = 0; i < c.nAf; i++) {
        afAuto |= c.af[i] == 1 || c.af[i] == 2;
        afCont |= c.af[i] == 3 || c.af[i] == 4;
    }
    if (c.minFocus > 0)
        focus.push_back(FOCUS_MODE_MANUAL);
    if (afCont)
        focus.push_back(FOCUS_MODE_CONTINUOUS_AUTO);
    if (afAuto) {
        focus.push_back(FOCUS_MODE_AUTO);
        focus.push_back(FOCUS_MODE_LOCKED);
    }
    if (focus.empty())
        focus.push_back(FOCUS_MODE_LOCKED);
    m.u8(ABILITY_FOCUS_MODES, focus);
    m.u8(ABILITY_EXPOSURE_MODES, { EXPOSURE_MODE_CONTINUOUS_AUTO, EXPOSURE_MODE_LOCKED });
    if (c.flash)
        m.u8(ABILITY_FLASH_MODES, { FLASH_MODE_CLOSE, FLASH_MODE_OPEN, FLASH_MODE_AUTO, FLASH_MODE_ALWAYS_OPEN });
    else
        m.u8(ABILITY_FLASH_MODES, { FLASH_MODE_CLOSE });
    m.u8(ABILITY_FLASH_AVAILABLE, { uint8_t(c.flash ? 1 : 0) });
    m.f32(ABILITY_ZOOM_RATIO_RANGE, { c.zoomMin > 0 ? c.zoomMin : 1.0f, c.zoomMax > 1 ? c.zoomMax : 1.0f });
    /* HarmonyOS' CaptureSession::GetZoomRatioRange reads the per-mode cap, not the range above; without it the
     * range is empty and the Camera app's commit throws (TypeError: toString of undefined) */
    {
        int32_t zmin = int32_t((c.zoomMin > 0 ? c.zoomMin : 1.0f) * 100 + 0.5f);
        int32_t zmax = int32_t((c.zoomMax > 1 ? c.zoomMax : 1.0f) * 100 + 0.5f);
        m.i32(ABILITY_ZOOM_CAP, { zmin, zmax });
        std::vector<int32_t> cap;
        for (int mode : kModes)
            cap.insert(cap.end(), { mode, zmin, zmax });
        m.i32(ABILITY_SCENE_ZOOM_CAP, cap);
    }
    std::vector<uint8_t> stab = { STAB_OFF };
    for (int i = 0; i < c.nStab; i++)
        if (c.stab[i] == 1) {
            stab.push_back(STAB_AUTO);
            break;
        }
    m.u8(ABILITY_VIDEO_STABILIZATION_MODES, stab);
    m.u8(ABILITY_MUTE_MODES, { MUTE_MODE_OFF });
    m.u8(CONTROL_CAPTURE_MIRROR_SUPPORTED, { 0 });
    m.u8(ABILITY_DEVICE_AVAILABLE_AWBMODES, { 0, 1, 2, 3, 5, 6 });
    if (c.activeW > 0) {
        m.i32(SENSOR_INFO_ACTIVE_ARRAY_SIZE, { 0, 0, c.activeW, c.activeH });
        m.i32(SENSOR_INFO_PIXEL_ARRAY_SIZE, { c.activeW, c.activeH });
    }
    if (c.physW > 0)
        m.f32(SENSOR_INFO_PHYSICAL_SIZE, { c.physW, c.physH });
    m.i32(CONTROL_AE_COMPENSATION_RANGE, { c.aeCompMin, c.aeCompMax });
    /* the ability tags are what CameraDevice reads (the exposure bias range the app's slider uses) */
    m.i32(ABILITY_AE_COMPENSATION_RANGE, { c.aeCompMin, c.aeCompMax });
    m.rational(ABILITY_AE_COMPENSATION_STEP, c.aeCompStepNum ? c.aeCompStepNum : 1, c.aeCompStepDen ? c.aeCompStepDen : 6);
    m.rational(CONTROL_AE_COMPENSATION_STEP, c.aeCompStepNum ? c.aeCompStepNum : 1,
               c.aeCompStepDen ? c.aeCompStepDen : 6);

    /* basic configurations: format, width, height */
    std::vector<int32_t> basic;
    for (int i = 0; i < c.nYuv; i++)
        if (usable_yuv(c.yuv[i]))
            basic.insert(basic.end(), { FORMAT_YCRCB_420_SP, c.yuv[i].w, c.yuv[i].h });
    for (int i = 0; i < c.nJpeg; i++)
        if (usable_jpeg(c.jpeg[i]))
            basic.insert(basic.end(), { FORMAT_JPEG, c.jpeg[i].w, c.jpeg[i].h });
    m.i32(ABILITY_STREAM_AVAILABLE_BASIC_CONFIGURATIONS, basic);
    /* photo formats per mode (streamAvailableFormats, CameraManager::GetSupportPhotoFormat):
     * {mode, format..., -1} per mode; mode 0 is the fallback for modes not listed */
    /* camera_service (HStreamCapture::GetPhotoAssetInstance) holds a photo's media library asset back until a
     * second step that only the quick thumbnail stream gives, unless the original image is on; a 1.0 camera
     * host has no thumbnail stream, so the Camera app's photos never saved. The app turns the original image
     * on before each shot where this lists the mode. */
    m.u8(ABILITY_GENERATE_ORIGINAL_IMAGE, { 0, 1, 2 });
    m.i32(STREAM_AVAILABLE_FORMATS, { 0, FORMAT_JPEG, FORMAT_YCRCB_420_SP, -1, 1, FORMAT_JPEG, FORMAT_YCRCB_420_SP, -1,
                                      2, FORMAT_JPEG, FORMAT_YCRCB_420_SP, -1 });

    /* extend configurations: per mode, per stream type, details {format, w, h, fixedFps, minFps, maxFps, -1};
     * -1 -1 ends a stream type, -1 -1 -1 a mode (camera_stream_info_parse.h) */
    for (int i = 0; i < c.nFps; i++)
        fpsMax = std::max(fpsMax, std::min(c.fps[i][1], 30));
    auto details = [&](std::vector<int32_t> &v, int fmt, bool jpeg, int fixed, int lo, int hi) {
        int n = jpeg ? c.nJpeg : c.nYuv;
        for (int i = 0; i < n; i++) {
            const camp_size &s = jpeg ? c.jpeg[i] : c.yuv[i];
            if (jpeg ? !usable_jpeg(s) : !usable_yuv(s))
                continue;
            v.insert(v.end(), { fmt, s.w, s.h, fixed, lo, hi, -1 });
        }
    };
    std::vector<int32_t> ext;
    for (int mode : kModes) {
        ext.push_back(mode);
        ext.push_back(0); /* PREVIEW */
        details(ext, FORMAT_YCRCB_420_SP, false, 0, 15, fpsMax);
        details(ext, FORMAT_RGBA_8888, false, 0, 15, fpsMax);
        ext.push_back(-1);
        if (mode_records(mode)) {
            ext.push_back(1); /* VIDEO */
            details(ext, FORMAT_YCRCB_420_SP, false, 30, 30, 30);
            details(ext, FORMAT_YCBCR_420_SP, false, 30, 30, 30);
            ext.push_back(-1);
        }
        ext.push_back(2); /* STILL_CAPTURE */
        details(ext, FORMAT_JPEG, true, 0, 0, 0);
        if (c.nYuv)
            for (auto &a : kAppPhoto)
                ext.insert(ext.end(), { FORMAT_YCRCB_420_SP, a.w, a.h, 0, 0, 0, -1 });
        ext.push_back(-1);
        ext.push_back(-1);
    }
    m.i32(ABILITY_STREAM_AVAILABLE_EXTEND_CONFIGURATIONS, ext);
    return m.toVec();
}

/* ---- SurfaceBuffer as HarmonyOS 7 has it ----
 * Up to GetSize its vtable is OpenHarmony 5's; after it HarmonyOS 7 has two virtuals fewer before GetExtraData
 * and four fewer before Map. Those are called through HarmonyOS 7's slots (libsurface.z.so, _ZTV of
 * SurfaceBufferImpl): GetExtraData +0xe0, Map +0x108, FlushCache +0x118. Surface (ProducerSurface) and
 * BufferExtraData match the headers for everything used here. */
namespace h7 {
template <typename R, typename... A> static R vcall(const void *obj, size_t off, A... a)
{
    void *const *vt = *static_cast<void *const *const *>(obj);
    return reinterpret_cast<R (*)(const void *, A...)>(vt[off / sizeof(void *)])(obj, a...);
}
static sptr<BufferExtraData> extra(const sptr<SurfaceBuffer> &b) { return vcall<sptr<BufferExtraData>>(b.GetRefPtr(), 0xe0); }
static GSError map(const sptr<SurfaceBuffer> &b) { return vcall<GSError>(b.GetRefPtr(), 0x108); }
static GSError flush_cache(const sptr<SurfaceBuffer> &b) { return vcall<GSError>(b.GetRefPtr(), 0x118); }
} // namespace h7

/* ---- picture copies ---- */

static inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

static void nv12_to(const uint8_t *src, int w, int h, uint8_t *dst, int stride, int dstH, int fmt)
{
    const uint8_t *uv = src + size_t(w) * size_t(h);
    h = std::min(h, dstH);
    if (fmt == GRAPHIC_PIXEL_FMT_RGBA_8888 || fmt == GRAPHIC_PIXEL_FMT_RGBX_8888) {
        for (int y = 0; y < h; y++) {
            const uint8_t *yr = src + size_t(y) * w, *cr = uv + size_t(y / 2) * w;
            uint8_t *o = dst + size_t(y) * stride;
            for (int x = 0; x < w; x++) {
                int Y = yr[x], U = cr[x & ~1] - 128, V = cr[(x & ~1) + 1] - 128;
                o[4 * x] = clamp8(Y + ((359 * V) >> 8));
                o[4 * x + 1] = clamp8(Y - ((88 * U + 183 * V) >> 8));
                o[4 * x + 2] = clamp8(Y + ((454 * U) >> 8));
                o[4 * x + 3] = 255;
            }
        }
        return;
    }
    for (int y = 0; y < h; y++)
        memcpy(dst + size_t(y) * stride, src + size_t(y) * w, size_t(w));
    uint8_t *duv = dst + size_t(stride) * size_t(dstH);
    bool swap = fmt == GRAPHIC_PIXEL_FMT_YCRCB_420_SP;
    for (int y = 0; y < h / 2; y++) {
        const uint8_t *s = uv + size_t(y) * w;
        uint8_t *o = duv + size_t(y) * stride;
        if (!swap) {
            memcpy(o, s, size_t(w));
        } else {
            for (int x = 0; x + 1 < w; x += 2) {
                o[x] = s[x + 1];
                o[x + 1] = s[x];
            }
        }
    }
}

/* an NV12 sw x sh picture into a dw x dh YUV 4:2:0 buffer of another size: centre crop to its shape, then
 * nearest-neighbour scale (the app's photo sizes, a few percent off the sensor's) */
static void nv12_fit(const uint8_t *src, int sw, int sh, uint8_t *dst, int stride, int dstH, int dw, int dh, int fmt)
{
    int cw = sw, ch = sh;
    if (int64_t(sw) * dh > int64_t(sh) * dw)
        cw = int(int64_t(sh) * dw / dh) & ~1;
    else
        ch = int(int64_t(sw) * dh / dw) & ~1;
    int x0 = ((sw - cw) / 2) & ~1, y0 = ((sh - ch) / 2) & ~1;
    dh = std::min(dh, dstH) & ~1;
    dw &= ~1;
    std::vector<int> xm(static_cast<size_t>(dw));
    for (int x = 0; x < dw; x++)
        xm[size_t(x)] = x0 + int(int64_t(x) * cw / dw);
    for (int y = 0; y < dh; y++) {
        const uint8_t *r = src + size_t(y0 + int(int64_t(y) * ch / dh)) * sw;
        uint8_t *o = dst + size_t(y) * stride;
        for (int x = 0; x < dw; x++)
            o[x] = r[xm[size_t(x)]];
    }
    const uint8_t *uv = src + size_t(sw) * size_t(sh);
    uint8_t *duv = dst + size_t(stride) * size_t(dstH);
    bool swap = fmt == GRAPHIC_PIXEL_FMT_YCRCB_420_SP;
    for (int y = 0; y < dh / 2; y++) {
        const uint8_t *r = uv + size_t(y0 / 2 + int(int64_t(y) * (ch / 2) / (dh / 2))) * sw;
        uint8_t *o = duv + size_t(y) * stride;
        for (int x = 0; x < dw; x += 2) {
            const uint8_t *p = r + (xm[size_t(x)] & ~1);
            o[x] = swap ? p[1] : p[0];
            o[x + 1] = swap ? p[0] : p[1];
        }
    }
}

class DeviceVdi;

/* ---- stream operator ---- */

class StreamOpVdi : public IStreamOperatorVdi {
public:
    StreamOpVdi(DeviceVdi *dev, const sptr<IStreamOperatorVdiCallback> &cb, const camp_cam &cam)
        : dev_(dev), cb_(cb), cam_(cam)
    {
        worker_ = std::thread([this] { deliverLoop(); });
    }
    ~StreamOpVdi() override { shutdown(); }

    void shutdown()
    {
        {
            std::lock_guard<std::mutex> l(qMu_);
            if (quit_)
                return;
            quit_ = true;
        }
        qCv_.notify_all();
        if (worker_.joinable())
            worker_.join();
        unmapAll();
    }

    int32_t IsStreamsSupported(VdiOperationMode, const std::vector<uint8_t> &, const std::vector<VdiStreamInfo> &infos,
                               VdiStreamSupportType &type) override
    {
        type = DYNAMIC_SUPPORTED;
        for (auto &i : infos)
            if (!sizeKnown(i))
                type = NOT_SUPPORTED;
        return NO_ERROR;
    }

    int32_t CreateStreams(const std::vector<VdiStreamInfo> &infos) override
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto &i : infos) {
            S s;
            s.info = i;
            if (i.bufferQueue_ != nullptr && i.bufferQueue_->producer_ != nullptr)
                s.surface = Surface::CreateSurfaceAsProducer(const_cast<sptr<IBufferProducer> &>(i.bufferQueue_->producer_));
            streams_[i.streamId_] = s;
            LOGI("stream %d: %dx%d format %d intent %d%s", i.streamId_, i.width_, i.height_, i.format_, int(i.intent_),
                 s.surface ? "" : " (no surface yet)");
        }
        return NO_ERROR;
    }

    int32_t ReleaseStreams(const std::vector<int32_t> &ids) override
    {
        bool stop = false;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (int id : ids) {
                streams_.erase(id);
                for (auto &c : streaming_)
                    c.second.erase(id);
            }
            for (auto it = streaming_.begin(); it != streaming_.end();)
                it = it->second.empty() ? streaming_.erase(it) : std::next(it);
            stop = streaming_.empty();
        }
        if (stop)
            Link::get().request(CAMP_STOP, nullptr, 0);
        return NO_ERROR;
    }

    int32_t CommitStreams(VdiOperationMode, const std::vector<uint8_t> &modeSetting) override;

    int32_t GetStreamAttributes(std::vector<VdiStreamAttribute> &attributes) override
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto &s : streams_) {
            VdiStreamAttribute a = {};
            a.streamId_ = s.first;
            a.width_ = s.second.info.width_;
            a.height_ = s.second.info.height_;
            a.overrideFormat_ = s.second.info.format_;
            a.overrideDataspace_ = s.second.info.dataspace_;
            a.producerUsage_ = BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE | BUFFER_USAGE_MEM_DMA;
            a.producerBufferCount_ = 8;
            a.maxBatchCaptureCount_ = 1;
            a.maxCaptureCount_ = 1;
            attributes.push_back(a);
        }
        return NO_ERROR;
    }

    int32_t AttachBufferQueue(int32_t streamId, const sptr<BufferProducerSequenceable> &bq) override
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(streamId);
        if (it == streams_.end() || bq == nullptr || bq->producer_ == nullptr)
            return INVALID_ARGUMENT;
        it->second.surface = Surface::CreateSurfaceAsProducer(const_cast<sptr<IBufferProducer> &>(bq->producer_));
        return NO_ERROR;
    }

    int32_t DetachBufferQueue(int32_t streamId) override
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(streamId);
        if (it != streams_.end())
            it->second.surface = nullptr;
        return NO_ERROR;
    }

    int32_t Capture(int32_t captureId, const VdiCaptureInfo &info, bool isStreaming) override;
    int32_t CancelCapture(int32_t captureId) override;

    int32_t ChangeToOfflineStream(const std::vector<int32_t> &, const sptr<IStreamOperatorVdiCallback> &,
                                  sptr<IOfflineStreamOperatorVdi> &) override
    {
        return METHOD_NOT_SUPPORTED;
    }

    void onFrame(const camp_frame &f)
    {
        {
            std::lock_guard<std::mutex> l(qMu_);
            q_.push_back(f);
        }
        qCv_.notify_one();
    }

    void onSettings(const camp_settings &s) { settings_ = s; }

private:
    struct S {
        VdiStreamInfo info {};
        sptr<Surface> surface;
        int hostId = -1;
        uint8_t *map = nullptr;
        size_t mapLen = 0;
        uint32_t slotSize = 0;
        uint64_t frames = 0, dropped = 0;
    };
    DeviceVdi *dev_;
    sptr<IStreamOperatorVdiCallback> cb_;
    camp_cam cam_;
    std::mutex mu_;
    std::map<int, S> streams_;
    std::map<int, int> byHost_;                      /* host stream id -> HarmonyOS stream id */
    std::map<int, std::set<int>> streaming_;         /* capture id -> streams */
    std::map<int, std::set<int>> stills_;            /* capture id -> streams still to come */
    std::map<int, bool> shutterCb_;
    camp_settings settings_ {};
    bool recording_ = false;

    std::thread worker_;
    std::mutex qMu_;
    std::condition_variable qCv_;
    std::deque<camp_frame> q_;
    bool quit_ = false;

    bool sizeKnown(const VdiStreamInfo &i) const
    {
        bool jpeg = i.format_ == GRAPHIC_PIXEL_FMT_BLOB;
        if (!jpeg && cam_.nYuv && is_app_photo(i.width_, i.height_))
            return true;
        int n = jpeg ? cam_.nJpeg : cam_.nYuv;
        for (int k = 0; k < n; k++) {
            const camp_size &s = jpeg ? cam_.jpeg[k] : cam_.yuv[k];
            if (s.w == i.width_ && s.h == i.height_)
                return true;
        }
        return false;
    }

    void unmapAll()
    {
        std::lock_guard<std::mutex> l(mu_);
        for (auto &s : streams_)
            if (s.second.map) {
                munmap(s.second.map, s.second.mapLen);
                s.second.map = nullptr;
            }
    }

    uint32_t maskOf(const std::set<int> &ids)
    {
        uint32_t m = 0;
        for (int id : ids) {
            auto it = streams_.find(id);
            if (it != streams_.end() && it->second.hostId >= 0)
                m |= 1u << it->second.hostId;
        }
        return m;
    }

    int restartRepeating()
    {
        camp_start st = {};
        std::set<int> all;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (auto &c : streaming_)
                all.insert(c.second.begin(), c.second.end());
            st.streamMask = maskOf(all);
            recording_ = false;
            for (int id : all)
                if (streams_[id].info.intent_ == VIDEO)
                    recording_ = true;
            st.record = recording_;
            st.s = settings_;
        }
        if (!st.streamMask)
            return Link::get().request(CAMP_STOP, nullptr, 0);
        int r = Link::get().request(CAMP_START, &st, sizeof(st));
        settings_.afTrigger = 0;
        return r;
    }

    void deliverLoop();
    void deliver(const camp_frame &f);
};

/* ---- device ---- */

class HostVdi;

class DeviceVdi : public ICameraDeviceVdi {
public:
    DeviceVdi(HostVdi *host, const camp_cam &cam, const sptr<ICameraDeviceVdiCallback> &cb)
        : host_(host), cam_(cam), cb_(cb)
    {
        camp_settings_default(&settings_);
    }
    ~DeviceVdi() override { Close(); }

    int32_t GetStreamOperator(const sptr<IStreamOperatorVdiCallback> &cb, sptr<IStreamOperatorVdi> &op) override
    {
        std::lock_guard<std::mutex> l(mu_);
        if (op_ == nullptr) {
            op_ = new StreamOpVdi(this, cb, cam_);
            op_->onSettings(settings_);
            sptr<StreamOpVdi> keep = op_;
            Link::get().setSinks([keep](const camp_frame &f) { keep->onFrame(f); },
                                 [this](int code) { onHostError(code); });
        }
        op = op_;
        return NO_ERROR;
    }

    int32_t UpdateSettings(const std::vector<uint8_t> &settings) override
    {
        camp_settings s;
        {
            std::lock_guard<std::mutex> l(mu_);
            apply_settings(settings, settings_, false);
            s = settings_;
            settings_.afTrigger = 0;
            if (op_ != nullptr)
                op_->onSettings(settings_);
        }
        Link::get().request(CAMP_SETTINGS, &s, sizeof(s), nullptr, nullptr, 2000);
        return NO_ERROR;
    }

    camp_settings settings()
    {
        std::lock_guard<std::mutex> l(mu_);
        return settings_;
    }
    void mergeCaptureSettings(const std::vector<uint8_t> &v, bool recording, camp_settings &out)
    {
        std::lock_guard<std::mutex> l(mu_);
        out = settings_;
        apply_settings(v, out, recording);
    }

    int32_t SetResultMode(VdiResultCallbackMode mode) override
    {
        resultMode_ = mode;
        return NO_ERROR;
    }
    int32_t GetEnabledResults(std::vector<int32_t> &results) override
    {
        std::lock_guard<std::mutex> l(mu_);
        results.assign(enabled_.begin(), enabled_.end());
        return NO_ERROR;
    }
    int32_t EnableResult(const std::vector<int32_t> &results) override
    {
        std::lock_guard<std::mutex> l(mu_);
        enabled_.insert(results.begin(), results.end());
        return NO_ERROR;
    }
    int32_t DisableResult(const std::vector<int32_t> &results) override
    {
        std::lock_guard<std::mutex> l(mu_);
        for (int r : results)
            enabled_.erase(r);
        return NO_ERROR;
    }

    int32_t Close() override;

    /* the latest AF/AE state, reported as a result when it changes */
    void onStates(int afState, int aeState, int64_t ts)
    {
        int oFocus = -1, oExp = -1;
        if (afState == 1 || afState == 3)
            oFocus = ohmeta::FOCUS_STATE_SCAN;
        else if (afState == 2 || afState == 4)
            oFocus = ohmeta::FOCUS_STATE_FOCUSED;
        else if (afState == 5 || afState == 6)
            oFocus = ohmeta::FOCUS_STATE_UNFOCUSED;
        if (aeState == 1 || aeState == 5)
            oExp = ohmeta::EXPOSURE_STATE_SCAN;
        else if (aeState >= 2)
            oExp = ohmeta::EXPOSURE_STATE_CONVERGED;
        if (oFocus == lastFocus_ && oExp == lastExp_ && resultMode_ == ON_CHANGED)
            return;
        lastFocus_ = oFocus;
        lastExp_ = oExp;
        ohmeta::Meta m;
        if (oFocus >= 0)
            m.u8(ohmeta::CONTROL_FOCUS_STATE, { uint8_t(oFocus) });
        if (oExp >= 0)
            m.u8(ohmeta::CONTROL_EXPOSURE_STATE, { uint8_t(oExp) });
        if (m.items.empty() || cb_ == nullptr)
            return;
        cb_->OnResult(uint64_t(ts), m.toVec());
    }

private:
    HostVdi *host_;
    camp_cam cam_;
    sptr<ICameraDeviceVdiCallback> cb_;
    std::mutex mu_;
    sptr<StreamOpVdi> op_;
    camp_settings settings_ {};
    std::set<int32_t> enabled_;
    VdiResultCallbackMode resultMode_ = ON_CHANGED;
    int lastFocus_ = -2, lastExp_ = -2;
    bool closed_ = false;

    void onHostError(int code)
    {
        LOGE("camera lost (%d)", code);
        if (cb_ != nullptr)
            cb_->OnError(code == -102 ? DEVICE_DISCONNECT : FATAL_ERROR, code);
    }
};

int32_t StreamOpVdi::CommitStreams(VdiOperationMode, const std::vector<uint8_t> &modeSetting)
{
    std::vector<camp_stream> v;
    {
        std::lock_guard<std::mutex> l(mu_);
        byHost_.clear();
        int next = 0;
        for (auto &s : streams_) {
            if (s.second.map) {
                munmap(s.second.map, s.second.mapLen);
                s.second.map = nullptr;
            }
            s.second.hostId = next++;
            byHost_[s.second.hostId] = s.first;
            bool jpeg = s.second.info.format_ == GRAPHIC_PIXEL_FMT_BLOB;
            int w = s.second.info.width_, h = s.second.info.height_;
            if (!jpeg) {
                camp_size hs = host_yuv_for(cam_, w, h);
                if (hs.w && (hs.w != w || hs.h != h)) {
                    LOGI("stream %d: %dx%d from the camera's %dx%d", s.first, w, h, hs.w, hs.h);
                    w = hs.w;
                    h = hs.h;
                }
            }
            v.push_back({ s.second.hostId, w, h, jpeg ? CAMP_JPEG : CAMP_YUV });
        }
    }
    if (!modeSetting.empty())
        dev_->UpdateSettings(modeSetting);
    std::vector<uint8_t> req(4 + v.size() * sizeof(camp_stream)), rep;
    uint32_t n = uint32_t(v.size());
    memcpy(req.data(), &n, 4);
    memcpy(req.data() + 4, v.data(), v.size() * sizeof(camp_stream));
    std::vector<int> fds;
    int st = Link::get().request(CAMP_CONFIG, req.data(), req.size(), &rep, &fds, 10000);
    if (st != 0 || rep.size() < v.size() * sizeof(camp_stream_buf) || fds.size() < v.size()) {
        LOGE("commit: hmos-camera refused the streams (%d)", st);
        for (int f : fds)
            close(f);
        return DEVICE_ERROR;
    }
    std::lock_guard<std::mutex> l(mu_);
    for (size_t i = 0; i < v.size(); i++) {
        camp_stream_buf b;
        memcpy(&b, rep.data() + i * sizeof(b), sizeof(b));
        S &s = streams_[byHost_[b.id]];
        s.slotSize = b.slotSize;
        s.mapLen = size_t(b.slotSize) * size_t(b.slots);
        void *p = mmap(nullptr, s.mapLen, PROT_READ, MAP_SHARED, fds[i], 0);
        close(fds[i]);
        s.map = p == MAP_FAILED ? nullptr : static_cast<uint8_t *>(p);
        if (s.surface != nullptr)
            s.surface->SetQueueSize(8);
    }
    LOGI("commit: %zu streams configured", v.size());
    return NO_ERROR;
}

int32_t StreamOpVdi::Capture(int32_t captureId, const VdiCaptureInfo &info, bool isStreaming)
{
    std::set<int> ids(info.streamIds_.begin(), info.streamIds_.end());
    if (ids.empty())
        return INVALID_ARGUMENT;
    if (isStreaming) {
        {
            std::lock_guard<std::mutex> l(mu_);
            streaming_[captureId] = ids;
            shutterCb_[captureId] = info.enableShutterCallback_;
            bool rec = false;
            for (int id : ids)
                rec |= streams_[id].info.intent_ == VIDEO;
            dev_->mergeCaptureSettings(info.captureSetting_, rec || recording_, settings_);
        }
        if (restartRepeating() != 0)
            return DEVICE_ERROR;
        if (cb_ != nullptr)
            cb_->OnCaptureStarted(captureId, info.streamIds_);
        LOGI("capture %d: streaming %zu streams", captureId, ids.size());
        return NO_ERROR;
    }
    camp_start st = {};
    {
        std::lock_guard<std::mutex> l(mu_);
        stills_[captureId] = ids;
        shutterCb_[captureId] = info.enableShutterCallback_;
        st.streamMask = maskOf(ids);
        dev_->mergeCaptureSettings(info.captureSetting_, recording_, st.s);
    }
    if (cb_ != nullptr)
        cb_->OnCaptureStarted(captureId, info.streamIds_);
    int r = Link::get().request(CAMP_STILL, &st, sizeof(st));
    LOGI("capture %d: still on %zu streams (%d)", captureId, ids.size(), r);
    if (r != 0) {
        std::vector<VdiCaptureErrorInfo> errs;
        for (int id : ids)
            errs.push_back({ id, UNKNOWN_ERROR });
        if (cb_ != nullptr)
            cb_->OnCaptureError(captureId, errs);
        std::lock_guard<std::mutex> l(mu_);
        stills_.erase(captureId);
        return DEVICE_ERROR;
    }
    return NO_ERROR;
}

int32_t StreamOpVdi::CancelCapture(int32_t captureId)
{
    std::vector<VdiCaptureEndedInfo> ended;
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streaming_.find(captureId);
        if (it == streaming_.end())
            return NO_ERROR;
        for (int id : it->second)
            ended.push_back({ id, int32_t(streams_[id].frames) });
        streaming_.erase(it);
    }
    restartRepeating();
    if (cb_ != nullptr)
        cb_->OnCaptureEnded(captureId, ended);
    LOGI("capture %d: cancelled", captureId);
    return NO_ERROR;
}

void StreamOpVdi::deliverLoop()
{
    while (true) {
        camp_frame f;
        {
            std::unique_lock<std::mutex> l(qMu_);
            qCv_.wait(l, [&] { return quit_ || !q_.empty(); });
            if (quit_)
                return;
            f = q_.front();
            q_.pop_front();
        }
        deliver(f);
        camp_release r = { f.streamId, f.slot };
        Link::get().post(CAMP_RELEASE, &r, sizeof(r));
    }
}

void StreamOpVdi::deliver(const camp_frame &f)
{
    sptr<Surface> surface;
    VdiStreamInfo info;
    const uint8_t *src = nullptr;
    int streamId = -1, captureId = -1;
    bool still = false, shutter = false;
    {
        std::lock_guard<std::mutex> l(mu_);
        auto h = byHost_.find(f.streamId);
        if (h == byHost_.end())
            return;
        streamId = h->second;
        S &s = streams_[streamId];
        if (!s.map || f.slot < 0 || size_t(f.slot + 1) * s.slotSize > s.mapLen)
            return;
        src = s.map + size_t(f.slot) * s.slotSize;
        surface = s.surface;
        info = s.info;
        for (auto &c : stills_)
            if (c.second.count(streamId)) {
                captureId = c.first;
                still = true;
                break;
            }
        if (!still)
            for (auto &c : streaming_)
                if (c.second.count(streamId)) {
                    captureId = c.first;
                    break;
                }
        if (captureId < 0)
            return; /* a frame of a capture that ended */
        shutter = shutterCb_[captureId];
    }
    /* sensor time (CLOCK_BOOTTIME on the S24 Ultra's HAL) to CLOCK_MONOTONIC, the clock of audio and the encoders */
    int64_t ts = f.timestampNs - (clock_ns(CLOCK_BOOTTIME) - clock_ns(CLOCK_MONOTONIC));
    if (f.afState >= 0 || f.aeState >= 0)
        dev_->onStates(f.afState, f.aeState, ts);
    bool ok = false;
    if (surface != nullptr) {
        sptr<SurfaceBuffer> sb;
        int32_t fence = -1;
        struct {
            BufferRequestConfig c;
            uint8_t pad[64];
        } rq = {};
        rq.c.width = info.width_;
        rq.c.height = info.height_;
        rq.c.strideAlignment = 8;
        rq.c.format = info.format_;
        rq.c.usage = BUFFER_USAGE_CPU_READ | BUFFER_USAGE_CPU_WRITE | BUFFER_USAGE_MEM_DMA | surface->GetDefaultUsage();
        rq.c.timeout = 0;
        GSError e = surface->RequestBuffer(sb, fence, rq.c);
        if (e == GSERROR_OK && sb != nullptr) {
            if (fence >= 0) {
                struct pollfd p = { fence, POLLIN, 0 };
                poll(&p, 1, 100);
                close(fence);
            }
            if (sb->GetVirAddr() == nullptr)
                h7::map(sb);
            uint8_t *dst = static_cast<uint8_t *>(sb->GetVirAddr());
            if (dst) {
                if (info.format_ == GRAPHIC_PIXEL_FMT_BLOB) {
                    uint32_t n = std::min(f.size, sb->GetSize());
                    memcpy(dst, src, n);
                    if (sptr<BufferExtraData> dx = h7::extra(sb))
                        dx->ExtraSet("dataSize", int32_t(n));
                } else if ((f.width != info.width_ || f.height != info.height_) &&
                           info.format_ != GRAPHIC_PIXEL_FMT_RGBA_8888 && info.format_ != GRAPHIC_PIXEL_FMT_RGBX_8888) {
                    nv12_fit(src, f.width, f.height, dst, sb->GetStride(), sb->GetHeight(), info.width_, info.height_,
                             info.format_);
                } else {
                    nv12_to(src, f.width, f.height, dst, sb->GetStride(), sb->GetHeight(), info.format_);
                }
                h7::flush_cache(sb);
                sptr<BufferExtraData> ex = h7::extra(sb);
                if (ex != nullptr) {
                    ex->ExtraSet("timeStamp", int64_t(ts));
                    ex->ExtraSet("streamId", int32_t(streamId));
                    ex->ExtraSet("captureId", int32_t(captureId));
                    ex->ExtraSet("isKeyFrame", int32_t(0));
                    if (still && info.format_ != GRAPHIC_PIXEL_FMT_BLOB) {
                        /* what camera_service's CameraServerPhotoProxy reads off a photo buffer: without the
                         * size the media library's PixelMap is 0x0 and the photo file stays empty */
                        ex->ExtraSet("dataWidth", int32_t(info.width_));
                        ex->ExtraSet("dataHeight", int32_t(info.height_));
                        ex->ExtraSet("dataStride", int32_t(sb->GetStride()));
                        ex->ExtraSet("dataSize", int32_t(sb->GetSize()));
                        ex->ExtraSet("isDegradedImage", int32_t(0));
                        /* Media::PhotoFormat (CameraServerPhotoProxy::GetFormat maps it 1:1): 3 = YUV; the
                         * default 0 = RGBA reads the NV12 bytes as RGBA and the photo comes out tiled */
                        ex->ExtraSet("deferredImageFormat", int32_t(3));
                        /* the capture's picture count (main + auxiliary: gainmap, depth, exif...): camera_service
                         * holds the main picture until that many arrived, or 1 s (a watchdog) when it is unset */
                        ex->ExtraSet("imageCount", int32_t(1));
                    }
                }
                struct {
                    BufferFlushConfig c;
                    uint8_t pad[64];
                } fl = {};
                fl.c.damage.x = 0;
                fl.c.damage.y = 0;
                fl.c.damage.w = info.width_;
                fl.c.damage.h = info.height_;
                fl.c.timestamp = ts;
                ok = surface->FlushBuffer(sb, -1, fl.c) == GSERROR_OK;
            } else {
                surface->CancelBuffer(sb);
            }
        }
    }
    std::vector<int32_t> one = { streamId };
    {
        std::lock_guard<std::mutex> l(mu_);
        S &s = streams_[streamId];
        if (ok)
            s.frames++;
        else if (s.dropped++ % 100 == 0)
            LOGI("stream %d: no buffer from the consumer, frame dropped (%llu)", streamId,
                 (unsigned long long)s.dropped);
    }
    if (cb_ == nullptr)
        return;
    if (shutter)
        cb_->OnFrameShutter(captureId, one, uint64_t(ts));
    if (still) {
        bool done = false;
        {
            std::lock_guard<std::mutex> l(mu_);
            auto it = stills_.find(captureId);
            if (it != stills_.end()) {
                it->second.erase(streamId);
                done = it->second.empty();
                if (done)
                    stills_.erase(it);
            }
        }
        std::vector<VdiCaptureEndedInfo> ended = { { streamId, 1 } };
        if (!ok) {
            std::vector<VdiCaptureErrorInfo> errs = { { streamId, BUFFER_LOST } };
            cb_->OnCaptureError(captureId, errs);
        }
        if (done)
            cb_->OnCaptureEnded(captureId, ended);
        LOGI("capture %d: still delivered on stream %d, %u bytes%s", captureId, streamId, f.size, ok ? "" : " (lost)");
    }
}

/* ---- host ---- */

class HostVdi : public ICameraHostVdi {
public:
    struct Exposed {
        std::string id;
        int index;
        camp_cam info;
    };

    void Init()
    {
        std::lock_guard<std::mutex> l(mu_);
        if (!cams_.empty() || !Link::get().ensure())
            return;
        auto &all = Link::get().cams;
        int back = -1, front = -1;
        for (size_t i = 0; i < all.size(); i++) {
            if (all[i].physicalOf >= 0)
                continue;
            if (all[i].facing == 1 && back < 0)
                back = int(i);
            if (all[i].facing == 0 && front < 0)
                front = int(i);
        }
        int n = 1;
        for (int i : { back, front })
            if (i >= 0) {
                char id[16];
                snprintf(id, sizeof(id), "lcam%03d", n++);
                cams_.push_back({ id, i, all[size_t(i)] });
                LOGI("%s = %s (%s)", id, all[size_t(i)].name, all[size_t(i)].facing ? "back" : "front");
            }
    }

    int32_t SetCallback(const sptr<ICameraHostVdiCallback> &cb) override
    {
        {
            std::lock_guard<std::mutex> l(mu_);
            cb_ = cb;
            flashReported_ = false; /* a new camera_service: it has no torch state yet */
        }
        reportFlash();
        return NO_ERROR;
    }

    /* camera_service keeps the torch (control centre) unavailable until a camera with a flash reports a
     * state: once there are cameras (the bridge may come up after SetCallback). Not from inside
     * SetCallback/GetCameraIds: camera_host's wrapper fills its id map only after our GetCameraIds returns
     * and refuses ids it does not know yet ("Vendor camera id ... doesn't exist"), so a thread retries
     * every 200 ms (10 s at most) until the wrapper takes the state. */
    void reportFlash()
    {
        Init();
        {
            std::lock_guard<std::mutex> l(mu_);
            if (cb_ == nullptr || cams_.empty() || flashReported_ || flashPending_)
                return;
            flashPending_ = true;
        }
        std::thread([this] {
            bool ok = false;
            for (int i = 0; i < 50 && !ok; i++) {
                usleep(200 * 1000);
                VdiFlashlightStatus st;
                {
                    std::lock_guard<std::mutex> l(mu_);
                    st = open_ != nullptr ? FLASHLIGHT_UNAVAILABLE : (torchOn_ ? FLASHLIGHT_ON : FLASHLIGHT_OFF);
                }
                ok = flashStatus(st);
            }
            std::lock_guard<std::mutex> l(mu_);
            flashPending_ = false;
            flashReported_ = ok;
            LOGI("torch state %s camera_service", ok ? "reported to" : "not taken by");
        }).detach();
    }

    int32_t GetCameraIds(std::vector<std::string> &ids) override
    {
        reportFlash();
        std::lock_guard<std::mutex> l(mu_);
        for (auto &c : cams_)
            ids.push_back(c.id);
        return NO_ERROR;
    }

    int32_t GetCameraAbility(const std::string &id, std::vector<uint8_t> &ability) override
    {
        Init();
        std::lock_guard<std::mutex> l(mu_);
        for (auto &c : cams_)
            if (c.id == id) {
                ability = make_ability(c.info);
                return NO_ERROR;
            }
        return INVALID_ARGUMENT;
    }

    int32_t OpenCamera(const std::string &id, const sptr<ICameraDeviceVdiCallback> &cb,
                       sptr<ICameraDeviceVdi> &device) override
    {
        Init();
        const Exposed *e = nullptr;
        {
            std::lock_guard<std::mutex> l(mu_);
            for (auto &c : cams_)
                if (c.id == id)
                    e = &c;
            if (!e)
                return INVALID_ARGUMENT;
            if (open_ != nullptr) {
                LOGI("open %s: another camera is open, closing it", id.c_str());
                sptr<DeviceVdi> old = open_;
                mu_.unlock();
                old->Close();
                mu_.lock();
            }
        }
        if (!Link::get().ensure())
            return DEVICE_ERROR;
        if (torchOn_)
            torch(false); /* the camera owns the flash LED while it is open */
        flashStatus(FLASHLIGHT_UNAVAILABLE);
        int32_t idx = e->index;
        int st = Link::get().request(CAMP_OPEN, &idx, 4, nullptr, nullptr, 10000);
        if (st != 0) {
            LOGE("open %s: %d", id.c_str(), st);
            return st == -2 ? CAMERA_BUSY : DEVICE_ERROR;
        }
        sptr<DeviceVdi> d = new DeviceVdi(this, e->info, cb);
        {
            std::lock_guard<std::mutex> l(mu_);
            open_ = d;
        }
        device = d;
        LOGI("open %s", id.c_str());
        return NO_ERROR;
    }

    void deviceClosed(DeviceVdi *d)
    {
        {
            std::lock_guard<std::mutex> l(mu_);
            if (open_.GetRefPtr() != d)
                return;
            open_ = nullptr;
        }
        flashStatus(FLASHLIGHT_OFF);
    }

    /* The torch: Samsung's flash LED driver (s2mpb02) takes 1/0 on /sys/class/camera/flash/rear_flash, which
     * hmos-host opens to the guest (sys_rw); no camera HAL call, so it works with every camera closed. */
    int32_t SetFlashlight(const std::string &id, bool on) override
    {
        Init();
        {
            std::lock_guard<std::mutex> l(mu_);
            const Exposed *e = nullptr;
            for (auto &c : cams_)
                if (c.id == id)
                    e = &c;
            /* the torch is the back flash LED whichever id camera_service names (SetTorchLevel, patched in
             * camera_service by patch 47, passes its first camera) */
            if (e == nullptr)
                return INVALID_ARGUMENT;
            if (open_ != nullptr)
                return CAMERA_BUSY;
        }
        if (!torch(on))
            return DEVICE_ERROR;
        flashStatus(on ? FLASHLIGHT_ON : FLASHLIGHT_OFF);
        return NO_ERROR;
    }

    int32_t CloseAllCameras() override
    {
        sptr<DeviceVdi> d;
        {
            std::lock_guard<std::mutex> l(mu_);
            d = open_;
        }
        if (d != nullptr)
            d->Close();
        return NO_ERROR;
    }

private:
    bool torch(bool on)
    {
        int fd = open("/sys/class/camera/flash/rear_flash", O_WRONLY | O_CLOEXEC);
        bool ok = fd >= 0 && write(fd, on ? "1" : "0", 1) == 1;
        if (fd >= 0)
            close(fd);
        if (!ok) {
            LOGE("torch %s: rear_flash: %d", on ? "on" : "off", errno);
            return false;
        }
        torchOn_ = on;
        LOGI("torch %s", on ? "on" : "off");
        return true;
    }

    /* the state of every camera with a flash, to camera_service; true when every report was taken */
    bool flashStatus(VdiFlashlightStatus st)
    {
        sptr<ICameraHostVdiCallback> cb;
        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> l(mu_);
            cb = cb_;
            for (auto &c : cams_)
                if (c.info.flash)
                    ids.push_back(c.id);
            if (ids.empty() && !cams_.empty())
                ids.push_back(cams_.front().id); /* the torch state still has to reach camera_service */
        }
        if (cb == nullptr || ids.empty())
            return false;
        bool ok = true;
        for (auto &id : ids)
            ok = cb->OnFlashlightStatus(id, st) == NO_ERROR && ok;
        return ok;
    }

    std::mutex mu_;
    std::vector<Exposed> cams_;
    sptr<ICameraHostVdiCallback> cb_;
    sptr<DeviceVdi> open_;
    std::atomic<bool> torchOn_ { false };
    bool flashReported_ = false;
    bool flashPending_ = false;
};

int32_t DeviceVdi::Close()
{
    sptr<StreamOpVdi> op;
    {
        std::lock_guard<std::mutex> l(mu_);
        if (closed_)
            return NO_ERROR;
        closed_ = true;
        op = op_;
        op_ = nullptr;
    }
    Link::get().setSinks(nullptr, nullptr);
    if (op != nullptr)
        op->shutdown();
    Link::get().request(CAMP_CLOSE, nullptr, 0, nullptr, nullptr, 5000);
    host_->deviceClosed(this);
    LOGI("closed");
    return NO_ERROR;
}

} // namespace hmoscam

/* ---- the VDI entry (hdf_load_vdi.h) ---- */

static int CreateCameraHostVdiInstance(struct HdfVdiBase *vdiBase)
{
    auto *w = reinterpret_cast<OHOS::VDI::Camera::V1_0::VdiWrapperCameraHost *>(vdiBase);
    auto *host = new hmoscam::HostVdi();
    host->IncStrongRef(nullptr); /* the wrapper's reference */
    w->module = host;
    HmosCamLog("I camera VDI loaded\n");
    return HDF_SUCCESS;
}

static int DestoryCameraHostVdiInstance(struct HdfVdiBase *vdiBase)
{
    auto *w = reinterpret_cast<OHOS::VDI::Camera::V1_0::VdiWrapperCameraHost *>(vdiBase);
    if (w->module != nullptr)
        static_cast<hmoscam::HostVdi *>(w->module)->DecStrongRef(nullptr);
    w->module = nullptr;
    return HDF_SUCCESS;
}

static struct OHOS::VDI::Camera::V1_0::VdiWrapperCameraHost g_vdiCameraHost = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "CameraHostVdiImplement",
        .CreateVdiInstance = CreateCameraHostVdiInstance,
        .DestoryVdiInstance = DestoryCameraHostVdiInstance,
    },
    .module = nullptr,
};

extern "C" __attribute__((visibility("default"))) struct HdfVdiBase *hdfVdiDesc = (struct HdfVdiBase *)&g_vdiCameraHost;

/*
 * bridge.cpp: hmos-camera's socket (cam_proto.h). One client at a time: HarmonyOS' camera_host.
 *
 * License: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>

#include "cam_proto.h"
#include "hal_camera.h"

namespace hmoscam {

extern void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

namespace {

struct Cam {
    std::string name;
    camp_cam info;
};

std::vector<Cam> g_cams;

void fill_info(const std::string &name, const acam::Meta &m, camp_cam &c)
{
    memset(&c, 0, sizeof(c));
    snprintf(c.name, sizeof(c.name), "%s", name.c_str());
    c.physicalOf = -1;
    const acam::Entry *e;
    c.facing = (e = m.find(acam::LENS_FACING)) ? e->u8(0) : 1;
    c.orientation = (e = m.find(acam::SENSOR_ORIENTATION)) ? e->i32(0) : 90;
    c.focal = (e = m.find(acam::LENS_INFO_AVAILABLE_FOCAL_LENGTHS)) ? e->f(0) : 4.0f;
    c.minFocus = (e = m.find(acam::LENS_INFO_MINIMUM_FOCUS_DISTANCE)) ? e->f(0) : 0;
    if ((e = m.find(acam::SENSOR_INFO_PHYSICAL_SIZE))) {
        c.physW = e->f(0);
        c.physH = e->f(1);
    }
    c.aperture = (e = m.find(acam::LENS_INFO_AVAILABLE_APERTURES)) ? e->f(0) : 0;
    if ((e = m.find(acam::SENSOR_INFO_ACTIVE_ARRAY_SIZE))) {
        c.activeW = e->i32(2);
        c.activeH = e->i32(3);
    }
    c.flash = (e = m.find(acam::FLASH_INFO_AVAILABLE)) ? e->u8(0) : 0;
    c.zoomMin = 1.0f;
    c.zoomMax = 1.0f;
    if ((e = m.find(acam::CONTROL_ZOOM_RATIO_RANGE))) {
        c.zoomMin = e->f(0);
        c.zoomMax = e->f(1);
    } else if ((e = m.find(acam::SCALER_AVAILABLE_MAX_DIGITAL_ZOOM))) {
        c.zoomMax = e->f(0);
    }
    if ((e = m.find(acam::CONTROL_AE_COMPENSATION_RANGE))) {
        c.aeCompMin = e->i32(0);
        c.aeCompMax = e->i32(1);
    }
    if ((e = m.find(acam::CONTROL_AE_COMPENSATION_STEP))) {
        c.aeCompStepNum = e->i32(0);
        c.aeCompStepDen = e->i32(1);
    }
    c.hwLevel = (e = m.find(acam::INFO_SUPPORTED_HARDWARE_LEVEL)) ? e->u8(0) : 0;
    c.jpegMax = (e = m.find(acam::JPEG_MAX_SIZE)) ? e->i32(0) : 0;
    if ((e = m.find(acam::CONTROL_AF_AVAILABLE_MODES)))
        for (uint32_t i = 0; i < e->count && c.nAf < 8; i++)
            c.af[c.nAf++] = e->u8(i);
    if ((e = m.find(acam::CONTROL_AE_AVAILABLE_MODES)))
        for (uint32_t i = 0; i < e->count && c.nAe < 8; i++)
            c.ae[c.nAe++] = e->u8(i);
    if ((e = m.find(0x10012 /* CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES */)))
        for (uint32_t i = 0; i < e->count && c.nStab < 4; i++)
            c.stab[c.nStab++] = e->u8(i);
    if ((e = m.find(acam::CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)))
        for (uint32_t i = 0; i + 1 < e->count && c.nFps < 16; i += 2) {
            c.fps[c.nFps][0] = e->i32(i);
            c.fps[c.nFps][1] = e->i32(i + 1);
            c.nFps++;
        }
    const acam::Entry *d = m.find(acam::SCALER_AVAILABLE_MIN_FRAME_DURATIONS);
    auto minDur = [&](int fmt, int w, int h) -> int64_t {
        if (d)
            for (uint32_t i = 0; i + 3 < d->count; i += 4)
                if (d->i64(i) == fmt && d->i64(i + 1) == w && d->i64(i + 2) == h)
                    return d->i64(i + 3);
        return 0;
    };
    if ((e = m.find(acam::SCALER_AVAILABLE_STREAM_CONFIGURATIONS)))
        for (uint32_t k = 0; k + 3 < e->count; k += 4) {
            if (e->i32(k + 3) != 0)
                continue;
            int fmt = e->i32(k), w = e->i32(k + 1), h = e->i32(k + 2);
            if (fmt == FMT_YCBCR_420_888 && c.nYuv < CAMP_MAX_SIZES)
                c.yuv[c.nYuv++] = { w, h, minDur(fmt, w, h) };
            else if (fmt == FMT_BLOB && c.nJpeg < CAMP_MAX_SIZES)
                c.jpeg[c.nJpeg++] = { w, h, minDur(fmt, w, h) };
        }
}

bool load_cameras()
{
    std::vector<std::string> names;
    std::string err;
    if (!provider_list(names, err)) {
        log_line("%s", err.c_str());
        return false;
    }
    g_cams.clear();
    for (auto &n : names) {
        acam::Meta m;
        if (!provider_characteristics(n, m, err)) {
            log_line("%s: %s", n.c_str(), err.c_str());
            continue;
        }
        Cam c;
        c.name = n;
        fill_info(n, m, c.info);
        g_cams.push_back(c);
        log_line("camera %zu: %s, %s, turned %d, %d yuv / %d jpeg sizes, jpeg up to %d bytes", g_cams.size() - 1,
                 n.c_str(), c.info.facing == 0 ? "front" : c.info.facing == 1 ? "back" : "external",
                 c.info.orientation, c.info.nYuv, c.info.nJpeg, c.info.jpegMax);
    }
    return !g_cams.empty();
}

acam::Meta to_meta(const camp_settings &s, bool still)
{
    acam::Meta m;
    if (s.fpsMin > 0 && s.fpsMax > 0)
        m.setI32(acam::CONTROL_AE_TARGET_FPS_RANGE, { s.fpsMin, s.fpsMax });
    if (s.afMode >= 0)
        m.setU8(acam::CONTROL_AF_MODE, uint8_t(s.afMode));
    if (s.aeMode >= 0)
        m.setU8(acam::CONTROL_AE_MODE, uint8_t(s.aeMode));
    if (s.aeLock >= 0)
        m.setU8(acam::CONTROL_AE_LOCK, uint8_t(s.aeLock));
    if (s.aeComp != int32_t(0x80000000))
        m.setI32(acam::CONTROL_AE_EXPOSURE_COMPENSATION, { s.aeComp });
    if (s.awbMode >= 0)
        m.setU8(acam::CONTROL_AWB_MODE, uint8_t(s.awbMode));
    if (s.awbLock >= 0)
        m.setU8(acam::CONTROL_AWB_LOCK, uint8_t(s.awbLock));
    if (s.flashMode >= 0)
        m.setU8(acam::FLASH_MODE, uint8_t(s.flashMode));
    if (s.videoStab >= 0)
        m.setU8(acam::CONTROL_VIDEO_STABILIZATION_MODE, uint8_t(s.videoStab));
    if (s.faceDetect >= 0)
        m.setU8(acam::STATISTICS_FACE_DETECT_MODE, uint8_t(s.faceDetect));
    if (s.zoom > 0)
        m.setF(acam::CONTROL_ZOOM_RATIO, s.zoom);
    if (s.afRegion[4] > 0)
        m.set(acam::CONTROL_AF_REGIONS, acam::INT32, s.afRegion, 5);
    if (s.aeRegion[4] > 0)
        m.set(acam::CONTROL_AE_REGIONS, acam::INT32, s.aeRegion, 5);
    if (still) {
        if (s.jpegOrientation >= 0)
            m.setI32(acam::JPEG_ORIENTATION, { s.jpegOrientation });
        if (s.jpegQuality > 0)
            m.setU8(acam::JPEG_QUALITY, uint8_t(s.jpegQuality));
    }
    return m;
}

struct Stream {
    camp_stream spec {};
    int fd = -1;
    uint8_t *map = nullptr;
    size_t slotSize = 0;
    int slots = 0;
    uint32_t busy = 0; /* bit per slot: the guest has it */
    uint64_t dropped = 0, sent = 0;
};

class Client {
public:
    explicit Client(int fd) : fd_(fd) {}
    ~Client() { reset(); }
    void run();

private:
    int fd_;
    std::mutex sendMu_, mu_;
    std::unique_ptr<HalCamera> cam_;
    std::map<int, Stream> streams_;
    uint32_t stillMask_ = 0;

    bool send(uint16_t type, uint32_t seq, int32_t status, const void *p, size_t len, const int *fds = nullptr,
              int nfds = 0);
    void reset();
    void onFrame(const Frame &f);
    int doConfig(const std::vector<camp_stream> &v, std::vector<camp_stream_buf> &out, std::vector<int> &fds);
};

bool Client::send(uint16_t type, uint32_t seq, int32_t status, const void *p, size_t len, const int *fds, int nfds)
{
    std::vector<uint8_t> b(sizeof(camp_hdr) + len);
    camp_hdr h = { CAMP_MAGIC, type, 0, seq, uint32_t(len), status };
    memcpy(b.data(), &h, sizeof(h));
    if (len)
        memcpy(b.data() + sizeof(h), p, len);
    struct iovec iov = { b.data(), b.size() };
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    std::vector<char> ctl;
    if (nfds) {
        ctl.resize(CMSG_SPACE(sizeof(int) * nfds));
        msg.msg_control = ctl.data();
        msg.msg_controllen = ctl.size();
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    }
    std::lock_guard<std::mutex> l(sendMu_);
    return sendmsg(fd_, &msg, MSG_NOSIGNAL) == ssize_t(b.size());
}

void Client::reset()
{
    if (cam_) {
        cam_->close();
        cam_.reset();
    }
    std::lock_guard<std::mutex> l(mu_);
    for (auto &s : streams_) {
        if (s.second.map)
            munmap(s.second.map, s.second.slotSize * size_t(s.second.slots));
        if (s.second.fd >= 0)
            close(s.second.fd);
    }
    streams_.clear();
}

static void copy_nv12(const Frame &f, uint8_t *dst)
{
    int w = f.width, h = f.height;
    for (int y = 0; y < h; y++)
        memcpy(dst + size_t(y) * w, f.data[0] + size_t(y) * f.rowStride[0], size_t(w));
    uint8_t *uv = dst + size_t(w) * h;
    const uint8_t *cb = f.data[1], *cr = f.data[2];
    bool nv12 = f.pixelStride[1] == 2 && cr == cb + 1;
    for (int y = 0; y < h / 2; y++) {
        uint8_t *o = uv + size_t(y) * w;
        if (nv12) {
            memcpy(o, cb + size_t(y) * f.rowStride[1], size_t(w));
            continue;
        }
        const uint8_t *u = cb + size_t(y) * f.rowStride[1], *v = cr + size_t(y) * f.rowStride[2];
        for (int x = 0; x < w / 2; x++) {
            o[2 * x] = u[x * f.pixelStride[1]];
            o[2 * x + 1] = v[x * f.pixelStride[2]];
        }
    }
}

void Client::onFrame(const Frame &f)
{
    camp_frame fr = {};
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(f.streamId);
        if (it == streams_.end())
            return;
        Stream &s = it->second;
        int slot = -1;
        for (int i = 0; i < s.slots; i++)
            if (!(s.busy & (1u << i))) {
                slot = i;
                break;
            }
        if (slot < 0) {
            if (s.dropped++ % 100 == 0)
                log_line("stream %d: the guest holds every place, frame dropped (%llu so far)", f.streamId,
                         (unsigned long long)s.dropped);
            return;
        }
        s.busy |= 1u << slot;
        uint8_t *dst = s.map + s.slotSize * size_t(slot);
        size_t size;
        if (f.format == FMT_BLOB) {
            size = std::min(f.size, s.slotSize);
            memcpy(dst, f.data[0], size);
        } else {
            size = size_t(f.width) * f.height * 3 / 2;
            if (size > s.slotSize) {
                s.busy &= ~(1u << slot);
                return;
            }
            copy_nv12(f, dst);
        }
        fr.streamId = f.streamId;
        fr.slot = slot;
        fr.size = uint32_t(size);
        fr.width = f.width;
        fr.height = f.height;
        fr.still = f.format == FMT_BLOB || ((stillMask_ >> f.streamId) & 1);
        fr.timestampNs = f.timestampNs;
        fr.frameNumber = f.frameNumber;
        fr.afState = f.afState;
        fr.aeState = f.aeState;
        s.sent++;
    }
    send(CAMP_FRAME, 0, 0, &fr, sizeof(fr));
}

int Client::doConfig(const std::vector<camp_stream> &v, std::vector<camp_stream_buf> &out, std::vector<int> &fds)
{
    if (!cam_)
        return -1;
    std::vector<StreamSpec> specs;
    for (auto &s : v)
        specs.push_back({ s.id, s.width, s.height, s.kind == CAMP_JPEG ? FMT_BLOB : FMT_YCBCR_420_888 });
    bool ok = cam_->configure(specs); /* the old streams are gone either way */
    std::lock_guard<std::mutex> l(mu_);
    for (auto &s : streams_) {
        if (s.second.map)
            munmap(s.second.map, s.second.slotSize * size_t(s.second.slots));
        if (s.second.fd >= 0)
            close(s.second.fd);
    }
    streams_.clear();
    if (!ok) {
        log_line("configure: %s", cam_->lastError().c_str());
        return -1;
    }
    for (auto &sp : v) {
        Stream s;
        s.spec = sp;
        s.slots = sp.kind == CAMP_JPEG ? 2 : 3;
        s.slotSize = sp.kind == CAMP_JPEG ? jpeg_buffer_size(cam_->characteristics(), sp.width, sp.height)
                                          : size_t(sp.width) * sp.height * 3 / 2;
        s.slotSize = (s.slotSize + 4095) & ~size_t(4095);
        s.fd = int(syscall(__NR_memfd_create, "hmos-camera", 1u /* MFD_CLOEXEC */));
        if (s.fd < 0 || ftruncate(s.fd, off_t(s.slotSize * size_t(s.slots))) < 0)
            return -1;
        void *p = mmap(nullptr, s.slotSize * size_t(s.slots), PROT_READ | PROT_WRITE, MAP_SHARED, s.fd, 0);
        if (p == MAP_FAILED)
            return -1;
        s.map = static_cast<uint8_t *>(p);
        out.push_back({ sp.id, s.slots, uint32_t(s.slotSize), 0 });
        fds.push_back(s.fd);
        streams_[sp.id] = s;
    }
    return 0;
}

void Client::run()
{
    std::vector<uint8_t> buf(64 * 1024);
    while (true) {
        ssize_t n = recv(fd_, buf.data(), buf.size(), 0);
        if (n <= 0)
            break;
        if (size_t(n) < sizeof(camp_hdr))
            continue;
        camp_hdr h;
        memcpy(&h, buf.data(), sizeof(h));
        if (h.magic != CAMP_MAGIC || sizeof(h) + h.len > size_t(n))
            continue;
        const uint8_t *p = buf.data() + sizeof(h);
        int32_t st = 0;
        switch (h.type) {
        case CAMP_HELLO: {
            if (g_cams.empty())
                load_cameras();
            std::vector<uint8_t> r(4 + g_cams.size() * sizeof(camp_cam));
            uint32_t c = uint32_t(g_cams.size());
            memcpy(r.data(), &c, 4);
            for (size_t i = 0; i < g_cams.size(); i++)
                memcpy(r.data() + 4 + i * sizeof(camp_cam), &g_cams[i].info, sizeof(camp_cam));
            send(CAMP_REPLY, h.seq, g_cams.empty() ? -1 : 0, r.data(), r.size());
            log_line("hello: %zu cameras", g_cams.size());
            continue;
        }
        case CAMP_OPEN: {
            int32_t idx = -1;
            if (h.len >= 4)
                memcpy(&idx, p, 4);
            reset();
            if (idx < 0 || size_t(idx) >= g_cams.size()) {
                st = -1;
                break;
            }
            cam_.reset(new HalCamera());
            bool ok = cam_->open(
                g_cams[size_t(idx)].name, [this](const Frame &f) { onFrame(f); },
                [this](int code, const std::string &what) {
                    log_line("camera error %d: %s", code, what.c_str());
                    int32_t c = code;
                    send(CAMP_ERROR, 0, 0, &c, 4);
                });
            if (ok) {
                log_line("open %d (%s)", idx, g_cams[size_t(idx)].name.c_str());
            } else {
                log_line("open %s: %s", g_cams[size_t(idx)].name.c_str(), cam_->lastError().c_str());
                st = cam_->lastError().find("in use") != std::string::npos ? -2 : -1;
                cam_.reset();
            }
            break;
        }
        case CAMP_CLOSE:
            reset();
            break;
        case CAMP_CONFIG: {
            uint32_t cnt = 0;
            if (h.len >= 4)
                memcpy(&cnt, p, 4);
            if (cnt > 8 || h.len < 4 + cnt * sizeof(camp_stream)) {
                st = -1;
                break;
            }
            std::vector<camp_stream> v(cnt);
            memcpy(v.data(), p + 4, cnt * sizeof(camp_stream));
            std::vector<camp_stream_buf> out;
            std::vector<int> fds;
            st = doConfig(v, out, fds);
            {
                std::string d;
                for (auto &c : v)
                    d += " " + std::to_string(c.id) + ":" + std::to_string(c.width) + "x" + std::to_string(c.height) +
                         (c.kind == CAMP_JPEG ? "/jpeg" : "/yuv");
                log_line("config%s: %d", d.c_str(), st);
            }
            send(CAMP_REPLY, h.seq, st, out.data(), out.size() * sizeof(camp_stream_buf), fds.data(),
                 st == 0 ? int(fds.size()) : 0);
            continue;
        }
        case CAMP_START:
        case CAMP_STILL: {
            camp_start s;
            if (!cam_ || h.len < sizeof(s)) {
                st = -1;
                break;
            }
            memcpy(&s, p, sizeof(s));
            std::vector<int> ids;
            bool known = true;
            {
                std::lock_guard<std::mutex> l(mu_);
                for (int i = 0; i < 32; i++)
                    if (s.streamMask & (1u << i)) {
                        ids.push_back(i);
                        known &= streams_.count(i) != 0;
                    }
                if (h.type == CAMP_START)
                    stillMask_ = 0;
            }
            if (!known || (ids.empty() && h.type == CAMP_STILL)) {
                st = -1; /* not configured (or CONFIG failed) */
                break;
            }
            st = h.type == CAMP_START ? (cam_->startRepeating(ids, s.record != 0, to_meta(s.s, false)) ? 0 : -1)
                                      : (cam_->captureStill(ids, to_meta(s.s, true)) ? 0 : -1);
            log_line("%s mask 0x%x%s: %d", h.type == CAMP_START ? "start" : "still", s.streamMask,
                     h.type == CAMP_START && s.record ? " (record)" : "", st);
            break;
        }
        case CAMP_STOP:
            if (cam_)
                cam_->stopRepeating();
            log_line("stop");
            break;
        case CAMP_SETTINGS: {
            camp_settings s;
            if (!cam_ || h.len < sizeof(s)) {
                st = -1;
                break;
            }
            memcpy(&s, p, sizeof(s));
            cam_->updateSettings(to_meta(s, false));
            if (s.afTrigger > 0) {
                acam::Meta t;
                t.setU8(acam::CONTROL_AF_TRIGGER, uint8_t(s.afTrigger));
                cam_->triggerOnce(t);
            }
            break;
        }
        case CAMP_RELEASE: {
            camp_release r;
            if (h.len >= sizeof(r)) {
                memcpy(&r, p, sizeof(r));
                std::lock_guard<std::mutex> l(mu_);
                auto it = streams_.find(r.streamId);
                if (it != streams_.end() && r.slot >= 0 && r.slot < 32)
                    it->second.busy &= ~(1u << r.slot);
            }
            continue; /* no reply */
        }
        default:
            st = -1;
        }
        send(CAMP_REPLY, h.seq, st, nullptr, 0);
    }
    log_line("client gone");
}

} // namespace

int bridge_main(const char *path)
{
    signal(SIGPIPE, SIG_IGN);
    binder_threads();
    /* before the first stream configuration: Samsung's HAL waits for this service there */
    sensor_stub_start();
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
    unlink(path);
    if (s < 0 || bind(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) < 0 || listen(s, 2) < 0) {
        log_line("%s: %s", path, strerror(errno));
        return 1;
    }
    chmod(path, 0666);
    if (!load_cameras())
        log_line("no camera from the provider yet; asking again when the guest connects");
    log_line("listening on %s", path);
    while (true) {
        int c = accept4(s, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) {
            if (errno == EINTR)
                continue;
            log_line("accept: %s", strerror(errno));
            return 1;
        }
        log_line("camera_host connected");
        {
            Client cl(c);
            cl.run();
        }
        close(c);
    }
}

} // namespace hmoscam

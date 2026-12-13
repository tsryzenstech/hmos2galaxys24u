/*
 * Display back end for a OneOS takeover session on the Galaxy S24 Ultra (see shm_device.h).
 *
 * License: Apache-2.0
 */
#include "shm_device.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "display_log.h"
#include "../../../host/xhd.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

static const char *SOCKET_PATH = "/dev/hmos/display.sock";

static uint64_t NowNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

/* plain C strings here: the composer must import nothing from libc++ that hmos2sweet's build did not */
static int ReadInt(const char *dir, const char *leaf, int def)
{
    char path[256];
    char buf[32] = {0};
    snprintf(path, sizeof(path), "%s/%s", dir, leaf);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return def;
    }
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    return n > 0 ? atoi(buf) : def;
}

static void WriteStr(const char *path, const char *v)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    (void)write(fd, v, strlen(v));
    close(fd);
}

static void WriteLevel(const char *dir, uint64_t level)
{
    char path[256];
    char v[24];
    snprintf(path, sizeof(path), "%s/brightness", dir);
    snprintf(v, sizeof(v), "%llu", (unsigned long long)level);
    WriteStr(path, v);
}

/* ------------------------------------------------------------ composition */

/*
 * render_service (uni render) draws the whole UI into its display layer. Asked to compose that layer itself
 * ("client"), it drew the layer again into a second buffer, the client target, every frame: a full-screen GPU
 * pass and the work of its hardware thread, only for the composer to copy the result. When the frame is that
 * one full-screen layer (solid colour layers below it cover nothing), the layer stays "device" and is copied
 * as it is; anything else (two buffers, a transform, a layer render_service wants composed) goes the client way.
 */
class ShmPreComposition : public HdiComposition {
public:
    explicit ShmPreComposition(ShmDisplay *d) : mDisplay(d) {}
    int32_t SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer) override
    {
        HdiLayer *direct = mDisplay->PickDirectLayer(layers);
        for (auto *l : layers) {
            l->SetDeviceSelect(direct != nullptr ? COMPOSITION_DEVICE : COMPOSITION_CLIENT);
        }
        return DISPLAY_SUCCESS;
    }

private:
    ShmDisplay *mDisplay;
};

class ShmPostComposition : public HdiComposition {
public:
    explicit ShmPostComposition(ShmDisplay *d) : mDisplay(d) {}
    int32_t SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer) override
    {
        mClient = &clientLayer;
        mDirectId = INVALIDE_LAYER_ID;
        for (auto *l : layers) {
            if (l->GetDeviceSelect() == COMPOSITION_DEVICE && l->GetCurrentBuffer() != nullptr) {
                mDirectId = l->GetId();
            }
        }
        return DISPLAY_SUCCESS;
    }
    int32_t Apply(bool modeSet) override
    {
        /* looked up again: the layer may have been destroyed since the prepare */
        HdiLayer *direct = mDirectId != INVALIDE_LAYER_ID ? mDisplay->GetHdiLayer(mDirectId) : nullptr;
        if (direct != nullptr && direct->GetCurrentBuffer() != nullptr) {
            mDisplay->Present(*direct, true);
        } else if (mClient != nullptr) {
            mDisplay->Present(*mClient, false);
        }
        return DISPLAY_SUCCESS;
    }

private:
    ShmDisplay *mDisplay;
    HdiLayer *mClient = nullptr;
    uint32_t mDirectId = INVALIDE_LAYER_ID;
};

/* ---------------------------------------------------------------- display */

ShmDisplay::ShmDisplay(int sock, uint32_t w, uint32_t h, uint32_t stride, void *frame, size_t size)
    : mSock(sock), mWidth(w), mHeight(h), mStride(stride), mFrame(static_cast<uint8_t *>(frame)), mFrameSize(size)
{
    /* Samsung names its panel's class device "panel", Qualcomm's reference "panel0-backlight". The first one
     * that is writable and reports a range wins; on the S24 Ultra "panel" was seen reporting max_brightness 0,
     * which turned every level into 0 (the slider and auto-brightness did nothing) */
    static const char *cands[] = {"/sys/class/backlight/panel", "/sys/class/backlight/panel0-backlight"};
    const char *zeroMax = nullptr;
    for (auto c : cands) {
        char probe[160];
        snprintf(probe, sizeof(probe), "%s/brightness", c);
        if (access(probe, W_OK) != 0) {
            continue;
        }
        int max = ReadInt(c, "max_brightness", -1);
        DISPLAY_LOGI("backlight %{public}s: max_brightness %{public}d", c, max);
        if (max > 0) {
            snprintf(mBacklightPath, sizeof(mBacklightPath), "%s", c);
            mBacklightMax = static_cast<uint32_t>(max);
            break;
        }
        if (zeroMax == nullptr) {
            zeroMax = c;
        }
    }
    if (mBacklightPath[0] == 0 && zeroMax != nullptr) {
        /* no range reported: Samsung's levels are 0-255 */
        snprintf(mBacklightPath, sizeof(mBacklightPath), "%s", zeroMax);
        mBacklightMax = 255;
    }
    if (mBacklightPath[0] == 0) {
        glob_t g;
        if (glob("/sys/class/backlight/*/brightness", 0, nullptr, &g) == 0 && g.gl_pathc > 0) {
            const char *p = g.gl_pathv[0];
            const char *slash = strrchr(p, '/');
            snprintf(mBacklightPath, sizeof(mBacklightPath), "%.*s", int(slash - p), p);
            int max = ReadInt(mBacklightPath, "max_brightness", 255);
            mBacklightMax = static_cast<uint32_t>(max > 0 ? max : 255);
        }
        globfree(&g);
    }
    mPeakNits = static_cast<uint32_t>(ReadInt("/data", "hmos_backlight_peak_nits", 2600));
    if (mPeakNits < 100) {
        mPeakNits = 2600;
    }
    if (mBacklightPath[0] != 0 && ReadInt(mBacklightPath, "brightness", -1) <= 0) {
        /* a session that ended with the display off left the panel at 0: nothing would light the boot animation,
         * which comes before power manager's first level (stage-v10, 2026-12-05) */
        WriteLevel(mBacklightPath, PanelLevel(mBacklight));
    }
    DISPLAY_LOGI("shm display %{public}ux%{public}u, backlight %{public}s (max %{public}u, %{public}u nits)", w, h,
        mBacklightPath, mBacklightMax, mPeakNits);
}

ShmDisplay::~ShmDisplay()
{
    mRunning = false;
    if (mVsyncThread.joinable()) {
        mVsyncThread.join();
    }
    for (auto &m : mMaps) {
        munmap(m.second.addr, m.second.size);
    }
}

int32_t ShmDisplay::Init()
{
    int32_t ret = HdiDisplay::Init();
    if (ret != DISPLAY_SUCCESS) {
        return ret;
    }
    mComposer = std::make_unique<HdiComposer>(std::make_unique<ShmPreComposition>(this),
        std::make_unique<ShmPostComposition>(this));
    mVsyncThread = std::thread(&ShmDisplay::VsyncLoop, this);
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::GetDisplayCapability(DisplayCapability *info)
{
    info->name = "S24U-panel";
    info->type = DISP_INTF_MIPI;
    info->phyWidth = 71;   /* mm, 6.8" 19.5:9 */
    info->phyHeight = 154;
    info->supportLayers = 1;
    info->virtualDispCount = 0;
    info->supportWriteBack = false;
    info->propertyCount = 0;
    return DISPLAY_SUCCESS;
}

/* the panel's mode (as the display helper reported it to hmos-host) and a virtual 60 Hz one: HarmonyOS'
 * frame-rate manager drops to 60 Hz when idle and stalls if it cannot (same as on sweet) */
int32_t ShmDisplay::GetDisplaySupportedModes(uint32_t *num, DisplayModeInfo *modes)
{
    if (modes != nullptr && *num >= 2) {
        modes[0].width = int32_t(mWidth);
        modes[0].height = int32_t(mHeight);
        modes[0].freshRate = 120;
        modes[0].id = 0;
        modes[1] = modes[0];
        modes[1].freshRate = 60;
        modes[1].id = 1;
    }
    *num = 2;
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::GetDisplayMode(uint32_t *modeId)
{
    *modeId = mMode.load();
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::SetDisplayMode(uint32_t modeId)
{
    if (modeId > 1) {
        return DISPLAY_PARAM_ERR;
    }
    mMode = modeId;
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::GetDisplayPowerStatus(DispPowerStatus *status)
{
    *status = mPower;
    return DISPLAY_SUCCESS;
}

/* Samsung's touch IC sleeps while the panel is blank and One UI's input HAL, which wakes it, is not
 * running in a session (OneOS docs/booter.md 2.8): "1,0"/"1,1" before blanking, "2,0"/"2,1" after */
void ShmDisplay::TouchPower(bool on)
{
    glob_t g;
    if (glob("/sys/class/sec/tsp*/enabled", 0, nullptr, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            WriteStr(g.gl_pathv[i], on ? "2,0" : "1,0");
            WriteStr(g.gl_pathv[i], on ? "2,1" : "1,1");
        }
    }
    globfree(&g);
}

int32_t ShmDisplay::SetDisplayPowerStatus(DispPowerStatus status)
{
    bool on = (status == POWER_STATUS_ON);
    if (mBacklightPath[0] != 0) {
        if (on) {
            mNeedFull = true;
            TouchPower(true);
            WriteLevel(mBacklightPath, PanelLevel(mBacklight));
        } else {
            TouchPower(false);
            WriteLevel(mBacklightPath, 0);
        }
    }
    mPower = status;
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::GetDisplayBacklight(uint32_t *value)
{
    *value = mBacklight;
    return DISPLAY_SUCCESS;
}

/*
 * The level render_service passes is power manager's "device brightness": Huawei's high precision scale, about
 * 217 per step of the 0-255 level (2186 at level 10, 8038 at 37, read on the phone 2026-12-05), not the HDI's
 * 0-255. Clamped to 255 it put the panel at its top (12750, past One UI's manual range: heat). The level goes
 * through power manager's own nit table (hbmNitLevelMapping: 1 -> 2 nits, 17 -> 20, 223 -> 600, the manual top,
 * 255 -> 1600) and the nits onto the panel's node, taken as linear up to the panel's peak (2600 nits on the
 * S24 Ultra; /data/hmos_backlight_peak_nits overrides it). Never 0 with the display on.
 */
uint64_t ShmDisplay::PanelLevel(uint32_t value) const
{
    static const float lv[] = {0.f, 1.f, 17.f, 223.f, 255.f};
    static const float nt[] = {1.f, 2.f, 20.f, 600.f, 1600.f};
    float level = value > 255 ? value / 217.f : float(value);
    if (level > 255.f) {
        level = 255.f;
    }
    float nits = nt[4];
    for (int i = 1; i < 5; i++) {
        if (level <= lv[i]) {
            nits = nt[i - 1] + (level - lv[i - 1]) * (nt[i] - nt[i - 1]) / (lv[i] - lv[i - 1]);
            break;
        }
    }
    uint64_t v = static_cast<uint64_t>(nits * mBacklightMax / mPeakNits + 0.5f);
    return v < 1 ? 1 : (v > mBacklightMax ? mBacklightMax : v);
}

int32_t ShmDisplay::SetDisplayBacklight(uint32_t value)
{
    mBacklight = value;
    uint64_t panel = PanelLevel(value);
    if (mBacklightLogs < 6) {
        mBacklightLogs++;
        DISPLAY_LOGI("backlight: level %{public}u -> %{public}llu of %{public}u", value, (unsigned long long)panel,
            mBacklightMax);
    }
    if (mBacklightPath[0] != 0 && mPower == POWER_STATUS_ON) {
        WriteLevel(mBacklightPath, panel);
    }
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::RegDisplayVBlankCallback(VBlankCallback cb, void *data)
{
    std::lock_guard<std::mutex> l(mVsyncLock);
    mVsyncCb = cb;
    mVsyncData = data;
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::SetDisplayVsyncEnabled(bool enabled)
{
    mVsyncOn = enabled;
    return DISPLAY_SUCCESS;
}

int32_t ShmDisplay::WaitForVBlank(uint64_t *ns)
{
    uint64_t last = mLastVsync.load();
    for (int i = 0; i < 100 && mLastVsync.load() == last; i++) {
        usleep(1000);
    }
    *ns = mLastVsync.load();
    return DISPLAY_SUCCESS;
}

/* a software vsync at the panel's 120 Hz (every other tick in the virtual 60 Hz mode): the helper's buffer
 * queue paces the real presentation */
void ShmDisplay::VsyncLoop()
{
    const uint64_t period = 1000000000ull / 120;
    uint64_t next = NowNs() + period;
    unsigned int seq = 0;
    while (mRunning) {
        struct timespec ts = { time_t(next / 1000000000ull), long(next % 1000000000ull) };
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
        uint64_t now = NowNs();
        while (next <= now) {
            next += period;
        }
        seq++;
        mLastVsync = now;
        if (mMode.load() == 1 && (seq & 1)) {
            continue;
        }
        if (!mVsyncOn) {
            continue;
        }
        VBlankCallback cb;
        void *data;
        {
            std::lock_guard<std::mutex> l(mVsyncLock);
            cb = mVsyncCb;
            data = mVsyncData;
        }
        if (cb != nullptr) {
            cb(seq, now, data);
        }
    }
}

int32_t ShmDisplay::SetDisplayClientDamage(uint32_t num, const IRect *rects)
{
    mClientDamage.clear();
    for (uint32_t i = 0; rects != nullptr && i < num; i++) {
        mClientDamage.push_back(rects[i]);
    }
    return DISPLAY_SUCCESS;
}

HdiLayer *ShmDisplay::PickDirectLayer(std::vector<HdiLayer *> &layers)
{
    /* opt-in (/data/hmos_display_direct): on stage-v10/v11 the frames that went back to the client way after a
     * direct one never got render_service's framebuffer, and the UI froze */
    (void)FullCopyForced();
    if (!mFlagDirect) {
        return nullptr;
    }
    HdiLayer *main = nullptr;
    for (auto *l : layers) {
        if (l->GetRequestedType() == COMPOSITION_CLIENT || l->GetRequestedType() == COMPOSITION_CLIENT_CLEAR) {
            return nullptr; /* render_service wants this one composed by itself */
        }
        if (l->GetCurrentBuffer() == nullptr) {
            continue; /* a solid colour layer, or nothing yet */
        }
        if (main != nullptr) {
            return nullptr; /* two buffers: they would have to be blended */
        }
        main = l;
    }
    if (main == nullptr || main->GetRequestedType() != COMPOSITION_DEVICE) {
        return nullptr;
    }
    const BufferHandle &h = main->GetCurrentBuffer()->mHandle;
    const IRect &r = main->GetLayerDisplayRect();
    const IRect &c = main->GetLayerCrop();
    TransformType t = main->GetTransFormType();
    const LayerAlpha &a = main->GetAlpha();
    if (uint32_t(h.width) != mWidth || uint32_t(h.height) != mHeight || r.x != 0 || r.y != 0 ||
        uint32_t(r.w) != mWidth || uint32_t(r.h) != mHeight ||
        !((c.w == 0 && c.h == 0) || (c.x == 0 && c.y == 0 && c.w == h.width && c.h == h.height)) ||
        (t != ROTATE_NONE && t != ROTATE_BUTT) || (a.enGlobalAlpha && a.gAlpha != 0xff) ||
        !(h.format == PIXEL_FMT_RGBA_8888 || h.format == PIXEL_FMT_RGBX_8888 || h.format == PIXEL_FMT_BGRA_8888 ||
          h.format == PIXEL_FMT_BGRX_8888)) {
        return nullptr;
    }
    for (auto *l : layers) {
        if (l != main && l->GetZorder() > main->GetZorder()) {
            return nullptr; /* a colour layer on top of it (a dimming) would be lost */
        }
    }
    return main;
}

/* /data/hmos_display_full_copy: every frame copied whole (to tell a damage problem from anything else) */
bool ShmDisplay::FullCopyForced()
{
    uint64_t now = NowNs();
    if (now - mFlagChecked > 2000000000ull) {
        mFlagChecked = now;
        mFlagFull = access("/data/hmos_display_full_copy", F_OK) == 0;
        mFlagDirect = access("/data/hmos_display_direct", F_OK) == 0;
    }
    return mFlagFull;
}

/* one row, B,G,R,X out of R,G,B,X (or as it is) */
static void CopyRow(uint32_t *d, const uint32_t *s, uint32_t n, bool swap)
{
    if (!swap) {
        memcpy(d, s, size_t(n) * 4);
        return;
    }
    uint32_t x = 0;
#if defined(__aarch64__)
    for (; x + 16 <= n; x += 16) {
        uint8x16x4_t v = vld4q_u8(reinterpret_cast<const uint8_t *>(s + x));
        uint8x16_t t = v.val[0];
        v.val[0] = v.val[2];
        v.val[2] = t;
        vst4q_u8(reinterpret_cast<uint8_t *>(d + x), v);
    }
#endif
    for (; x < n; x++) {
        uint32_t v = s[x];
        d[x] = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
    }
}

/*
 * Only what changed is copied and flushed: render_service's dirty rectangles for its layer, or the client
 * damage for the client target (both in the buffer's pixels, top left origin, as for a hardware composer's
 * partial update). The memfd keeps the last frame, so the rest of it is already right. The helper merges the
 * flushed rectangles into its own damage. A whole copy still happens for the first frame, after a change of
 * path or size, when no rectangle came, and once a second, so that a wrong rectangle cannot stay on screen.
 */
void ShmDisplay::Present(HdiLayer &layer, bool direct)
{
    HdiLayerBuffer *buf = layer.GetCurrentBuffer();
    if (buf == nullptr || mFrame == nullptr) {
        return;
    }
    uint64_t t0 = NowNs();
    layer.WaitAcquireFence();
    uint64_t t1 = NowNs();
    const BufferHandle &h = buf->mHandle;
    int fd = h.fd;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        return;
    }
    /* render_service's buffers rotate among a few: keep them mapped */
    uint64_t key = uint64_t(st.st_ino);
    auto it = mMaps.find(key);
    if (it == mMaps.end()) {
        size_t size = size_t(h.size);
        void *p = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            DISPLAY_LOGE("mmap of the frame's buffer failed: %{public}d", errno);
            return;
        }
        if (mMaps.size() >= 8) {
            for (auto &m : mMaps) {
                munmap(m.second.addr, m.second.size);
            }
            mMaps.clear();
        }
        it = mMaps.emplace(key, Mapping { p, size }).first;
    }
    uint32_t w = uint32_t(h.width) < mWidth ? uint32_t(h.width) : mWidth;
    uint32_t rows = uint32_t(h.height) < mHeight ? uint32_t(h.height) : mHeight;
    const std::vector<IRect> &damage = direct ? layer.GetDirtyRects() : mClientDamage;

    /* the rectangles to copy, clipped; empty or unusable damage means all of it */
    IRect rects[16];
    uint32_t n = 0;
    bool full = mNeedFull || direct != mLastDirect || FullCopyForced() || ++mSinceFull >= 120 || damage.empty();
    if (!full) {
        for (const IRect &r : damage) {
            int32_t x0 = r.x < 0 ? 0 : r.x, y0 = r.y < 0 ? 0 : r.y;
            int64_t x1 = int64_t(r.x) + r.w, y1 = int64_t(r.y) + r.h;
            if (x1 > int64_t(w)) {
                x1 = w;
            }
            if (y1 > int64_t(rows)) {
                y1 = rows;
            }
            if (r.w <= 0 || r.h <= 0 || x0 >= x1 || y0 >= y1) {
                continue;
            }
            if (x0 == 0 && y0 == 0 && x1 == w && y1 == rows) {
                full = true;
                break;
            }
            if (n == 16) {
                full = true; /* too many pieces: one copy is cheaper than bookkeeping */
                break;
            }
            rects[n++] = IRect { x0, y0, int32_t(x1 - x0), int32_t(y1 - y0) };
        }
    }
    if (!direct) {
        mClientDamage.clear(); /* one frame's: a frame that comes without any is copied whole */
    }
    if (full) {
        rects[0] = IRect { 0, 0, int32_t(w), int32_t(rows) };
        n = 1;
        mSinceFull = 0;
    }
    mNeedFull = false;
    mLastDirect = direct;

    struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    const uint8_t *src = static_cast<const uint8_t *>(it->second.addr);
    size_t srcStride = size_t(h.stride);
    bool swap = (h.format == PIXEL_FMT_RGBA_8888 || h.format == PIXEL_FMT_RGBX_8888);
    uint64_t copied = 0;
    for (uint32_t i = 0; i < n; i++) {
        const IRect &r = rects[i];
        for (int32_t y = r.y; y < r.y + r.h; y++) {
            const uint32_t *s = reinterpret_cast<const uint32_t *>(src + size_t(y) * srcStride) + r.x;
            uint32_t *d = reinterpret_cast<uint32_t *>(mFrame + size_t(y) * mStride) + r.x;
            CopyRow(d, s, uint32_t(r.w), swap);
        }
        copied += uint64_t(r.w) * uint64_t(r.h);
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    uint64_t t2 = NowNs();
    for (uint32_t i = 0; i < n; i++) {
        struct xhd_message m;
        memcpy(m.magic, XHD_MAGIC_FLUSH, 4);
        m.a = uint32_t(rects[i].x);
        m.b = uint32_t(rects[i].y);
        m.c = uint32_t(rects[i].w);
        m.d = uint32_t(rects[i].h);
        if (send(mSock, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT) < 0 && errno != EAGAIN) {
            DISPLAY_LOGE("flush to hmos-host failed: %{public}d", errno);
            break;
        }
    }

    /* every 10 s: how many frames, how many straight from render_service's layer, how much was copied */
    uint64_t now = NowNs();
    uint64_t fenceUs = (t1 - t0) / 1000, copyUs = (t2 - t1) / 1000;
    uint64_t gapUs = mLastPresent != 0 ? (t0 - mLastPresent) / 1000 : 0;
    mLastPresent = t0;
    mStatFrames++;
    mStatDirect += direct ? 1 : 0;
    mStatRows += copied;
    mStatFence += fenceUs;
    mStatCopy += copyUs;
    mStatFenceMax = fenceUs > mStatFenceMax ? fenceUs : mStatFenceMax;
    mStatCopyMax = copyUs > mStatCopyMax ? copyUs : mStatCopyMax;
    /* a gap over 1 s is an idle screen, not a slow frame */
    if (gapUs < 1000000 && gapUs > mStatGapMax) {
        mStatGapMax = gapUs;
    }
    if (gapUs != 0 && gapUs <= 10000) {
        mGap120++;
    } else if (gapUs != 0 && gapUs <= 18000) {
        mGap60++;
    } else if (gapUs != 0 && gapUs <= 200000) {
        mGapLate++;
    }
    if (mStatSince == 0) {
        mStatSince = now;
    } else if (now - mStatSince >= 10000000000ull) {
        uint64_t px = uint64_t(w) * rows;
        uint64_t f = mStatFrames;
        DISPLAY_LOGI("shm: 10 s: %{public}llu frames (%{public}llu from render_service's layer), %{public}llu%% of "
            "the pixels copied; fence %{public}llu/%{public}llu us, copy %{public}llu/%{public}llu us (avg/max), "
            "longest gap %{public}llu us; gaps 120Hz/60Hz/late %{public}llu/%{public}llu/%{public}llu",
            (unsigned long long)f, (unsigned long long)mStatDirect,
            (unsigned long long)(px && f ? mStatRows * 100 / (px * f) : 0), (unsigned long long)(mStatFence / f),
            (unsigned long long)mStatFenceMax, (unsigned long long)(mStatCopy / f),
            (unsigned long long)mStatCopyMax, (unsigned long long)mStatGapMax, (unsigned long long)mGap120,
            (unsigned long long)mGap60, (unsigned long long)mGapLate);
        mStatSince = now;
        mStatFrames = mStatDirect = mStatRows = 0;
        mStatFence = mStatCopy = mStatFenceMax = mStatCopyMax = mStatGapMax = 0;
        mGap120 = mGap60 = mGapLate = 0;
    }
}

/* ----------------------------------------------------------------- device */

std::shared_ptr<HdiDeviceInterface> ShmDevice::Create()
{
    if (access(SOCKET_PATH, F_OK) != 0) {
        return nullptr;
    }
    return std::make_shared<ShmDevice>();
}

int32_t ShmDevice::Init()
{
    mSock = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, SOCKET_PATH, sizeof(a.sun_path) - 1);
    if (mSock < 0 || connect(mSock, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) != 0) {
        DISPLAY_LOGE("connect %{public}s failed: %{public}d", SOCKET_PATH, errno);
        return DISPLAY_FAILURE;
    }
    struct xhd_message hello;
    char ctl[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { &hello, sizeof(hello) };
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctl;
    msg.msg_controllen = sizeof(ctl);
    if (recvmsg(mSock, &msg, MSG_CMSG_CLOEXEC) != ssize_t(sizeof(hello)) || memcmp(hello.magic, XHD_MAGIC_HELLO, 4)) {
        DISPLAY_LOGE("no hello from hmos-host");
        return DISPLAY_FAILURE;
    }
    int memfd = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            memcpy(&memfd, CMSG_DATA(c), sizeof(int));
        }
    }
    mWidth = hello.a;
    mHeight = hello.b;
    mStride = hello.c;
    mFrameSize = size_t(mStride) * mHeight;
    if (memfd < 0 || hello.d != XHD_FORMAT_BGRX || mStride < mWidth * 4) {
        DISPLAY_LOGE("bad hello: %{public}ux%{public}u stride %{public}u format %{public}u", mWidth, mHeight,
            mStride, hello.d);
        return DISPLAY_FAILURE;
    }
    mFrame = mmap(nullptr, mFrameSize, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
    close(memfd);
    if (mFrame == MAP_FAILED) {
        mFrame = nullptr;
        return DISPLAY_FAILURE;
    }
    auto d = std::make_shared<ShmDisplay>(mSock, mWidth, mHeight, mStride, mFrame, mFrameSize);
    if (d->Init() != DISPLAY_SUCCESS) {
        return DISPLAY_FAILURE;
    }
    mDisplays.emplace(d->GetId(), d);
    DISPLAY_LOGI("shm device: %{public}ux%{public}u frame from hmos-host", mWidth, mHeight);
    return DISPLAY_SUCCESS;
}

std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> ShmDevice::DiscoveryDisplay()
{
    return mDisplays;
}

void ShmDevice::DeInit()
{
    mDisplays.clear();
    if (mFrame != nullptr) {
        munmap(mFrame, mFrameSize);
        mFrame = nullptr;
    }
    if (mSock >= 0) {
        close(mSock);
        mSock = -1;
    }
}

ShmDevice::~ShmDevice()
{
    DeInit();
}

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS

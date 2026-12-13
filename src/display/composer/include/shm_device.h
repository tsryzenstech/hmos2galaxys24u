/*
 * Display back end for a OneOS takeover session on the Galaxy S24 Ultra.
 *
 * One UI's surfaceflinger and the Qualcomm composer keep the panel during the session (session ABI 1), so
 * there is no KMS. The composed frame goes to hmos-host instead, through /dev/hmos/display.sock: a memfd of
 * B,G,R,X pixels (the panel's mode, reported by the OneOS fork's display helper) and one flush message per
 * frame; hmos-host passes the flushes on to the helper, which shows the memfd on a surfaceflinger layer.
 *
 * Every layer is composed by the client (render_service, GPU); the composer copies the client target into
 * the memfd. Backlight and panel power go to sysfs (Samsung's panel class device) and to the touch IC,
 * which Samsung keeps off while the panel is blank.
 *
 * License: Apache-2.0
 */
#ifndef SHM_DEVICE_H
#define SHM_DEVICE_H
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "hdi_composer.h"
#include "hdi_device_interface.h"
#include "hdi_display.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {

class ShmDisplay : public HdiDisplay {
public:
    ShmDisplay(int sock, uint32_t w, uint32_t h, uint32_t stride, void *frame, size_t size);
    ~ShmDisplay() override;
    int32_t Init() override;
    int32_t GetDisplayCapability(DisplayCapability *info) override;
    int32_t GetDisplaySupportedModes(uint32_t *num, DisplayModeInfo *modes) override;
    int32_t GetDisplayMode(uint32_t *modeId) override;
    int32_t SetDisplayMode(uint32_t modeId) override;
    int32_t GetDisplayPowerStatus(DispPowerStatus *status) override;
    int32_t SetDisplayPowerStatus(DispPowerStatus status) override;
    int32_t GetDisplayBacklight(uint32_t *value) override;
    int32_t SetDisplayBacklight(uint32_t value) override;
    bool IsConnected() override
    {
        return true;
    }
    int32_t RegDisplayVBlankCallback(VBlankCallback cb, void *data) override;
    int32_t SetDisplayVsyncEnabled(bool enabled) override;
    int32_t WaitForVBlank(uint64_t *ns) override;

    int32_t SetDisplayClientDamage(uint32_t num, const IRect *rects) override;

    /* the pre composition: render_service's own full-screen layer, when it can be copied as it is */
    HdiLayer *PickDirectLayer(std::vector<HdiLayer *> &layers);
    /* called by the post composition with the layer to show: render_service's layer or the client target */
    void Present(HdiLayer &layer, bool direct);

private:
    bool FullCopyForced();
    void VsyncLoop();
    void TouchPower(bool on);
    uint64_t PanelLevel(uint32_t value) const;
    int mSock;
    uint32_t mWidth, mHeight, mStride;
    uint8_t *mFrame;
    size_t mFrameSize;
    std::atomic<uint32_t> mMode { 0 };
    DispPowerStatus mPower = POWER_STATUS_ON;
    uint32_t mBacklight = 60; /* const.display.brightness.default */
    uint32_t mPeakNits = 2600;
    uint32_t mBacklightLogs = 0;
    char mBacklightPath[128] = {0};
    uint32_t mBacklightMax = 255;
    std::mutex mVsyncLock;
    VBlankCallback mVsyncCb = nullptr;
    void *mVsyncData = nullptr;
    std::atomic<bool> mVsyncOn { false };
    std::atomic<bool> mRunning { true };
    std::atomic<uint64_t> mLastVsync { 0 };
    std::thread mVsyncThread;
    struct Mapping { void *addr; size_t size; };
    std::unordered_map<uint64_t, Mapping> mMaps;
    std::vector<IRect> mClientDamage;
    bool mLastDirect = false;
    bool mNeedFull = true;          /* the next frame is copied whole (first one, a path or size change) */
    uint32_t mSinceFull = 0;        /* frames since the last whole copy */
    uint64_t mFlagChecked = 0;      /* when /data/hmos_display_full_copy was last looked for */
    bool mFlagFull = false;
    bool mFlagDirect = false;        /* /data/hmos_display_direct */
    uint64_t mStatSince = 0;
    uint64_t mStatFrames = 0, mStatDirect = 0, mStatRows = 0;
    /* per 10 s, in µs: acquire fence wait, sync + copy, gap between two presents (sum and worst) */
    uint64_t mStatFence = 0, mStatCopy = 0, mStatFenceMax = 0, mStatCopyMax = 0, mStatGapMax = 0, mLastPresent = 0;
    /* gaps between presents while something moves: <= 10 ms (120 Hz), <= 18 ms (60 Hz), <= 200 ms (late) */
    uint64_t mGap120 = 0, mGap60 = 0, mGapLate = 0;
};

class ShmDevice : public HdiDeviceInterface {
public:
    static std::shared_ptr<HdiDeviceInterface> Create();
    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> DiscoveryDisplay() override;
    bool HandleHotplug(uint32_t, bool) override
    {
        return false;
    }
    int32_t Init() override;
    void DeInit() override;
    ~ShmDevice() override;

private:
    int mSock = -1;
    uint32_t mWidth = 0, mHeight = 0, mStride = 0;
    void *mFrame = nullptr;
    size_t mFrameSize = 0;
    std::unordered_map<uint32_t, std::shared_ptr<HdiDisplay>> mDisplays;
};

} // namespace DISPLAY
} // namespace HDI
} // namespace OHOS
#endif

/*
 * hal_camera.cpp: see hal_camera.h.
 *
 * License: Apache-2.0
 */
#include "hal_camera.h"

#include <aidl/android/hardware/camera/device/BnCameraDeviceCallback.h>
#include <aidl/android/hardware/camera/device/ICameraDevice.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceSession.h>
#include <aidl/android/hardware/camera/provider/ICameraProvider.h>
#include <atomic>
#include <deque>
#include <poll.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

using namespace aidl::android::hardware::camera;
using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::graphics::common::BufferUsage;
using aidl::android::hardware::graphics::common::Dataspace;
using aidl::android::hardware::graphics::common::PixelFormat;

/* platform API of libnativewindow (vndk/hardware_buffer.h), not in the NDK's headers */
struct hmos_native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
};
extern "C" {
const hmos_native_handle *AHardwareBuffer_getNativeHandle(const AHardwareBuffer *buffer);
/* binder_manager.h / binder_process.h (platform API): platform_shim.cpp */
AIBinder *AServiceManager_checkService(const char *instance);
AIBinder *AServiceManager_waitForService(const char *instance);
bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
void ABinderProcess_startThreadPool(void);
}

namespace hmoscam {

static const char *kProvider = "android.hardware.camera.provider.ICameraProvider/internal/0";

extern void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static int64_t now_ns()
{
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

size_t jpeg_buffer_size(const acam::Meta &chars, int w, int h)
{
    const size_t minSize = 256 * 1024 + 8; /* + the CameraBlob trailer */
    int64_t jpegMax = 0;
    if (auto e = chars.find(acam::JPEG_MAX_SIZE))
        jpegMax = e->i32(0);
    int64_t maxArea = 0;
    for (uint32_t tag : { uint32_t(acam::SCALER_AVAILABLE_STREAM_CONFIGURATIONS),
                          uint32_t(acam::SCALER_AVAILABLE_STREAM_CONFIGURATIONS_MAXIMUM_RESOLUTION) })
        if (auto e = chars.find(tag))
            for (uint32_t i = 0; i + 3 < e->count; i += 4)
                if (e->i32(i) == FMT_BLOB && e->i32(i + 3) == 0)
                    maxArea = std::max(maxArea, int64_t(e->i32(i + 1)) * e->i32(i + 2));
    size_t size;
    if (jpegMax <= int64_t(minSize) || maxArea <= 0)
        size = jpegMax > 0 ? size_t(jpegMax) : size_t(w) * size_t(h) * 3 / 2 + minSize;
    else
        size = minSize + size_t(double(jpegMax - int64_t(minSize)) * (double(w) * h / double(maxArea)));
    if (jpegMax > 0 && size > size_t(jpegMax))
        size = size_t(jpegMax);
    /* Samsung's main camera keeps its 200 MP mode out of the standard lists, so the rule above still gives
     * 340 MB at 12.5 MP: never more than 2 bytes a pixel (a JPEG is well under 1 even at quality 100) */
    size = std::min(size, size_t(w) * size_t(h) * 2 + minSize);
    return (size + 4095) & ~size_t(4095);
}

void binder_threads()
{
    static std::once_flag once;
    std::call_once(once, [] {
        ABinderProcess_setThreadPoolMaxThreadCount(4);
        ABinderProcess_startThreadPool();
    });
}

static std::shared_ptr<provider::ICameraProvider> get_provider(std::string &err)
{
    binder_threads();
    static std::mutex m;
    static std::shared_ptr<provider::ICameraProvider> p;
    std::lock_guard<std::mutex> l(m);
    if (p && AIBinder_isAlive(p->asBinder().get()))
        return p;
    ndk::SpAIBinder b(AServiceManager_checkService(kProvider));
    if (!b.get())
        b = ndk::SpAIBinder(AServiceManager_waitForService(kProvider));
    p = provider::ICameraProvider::fromBinder(b);
    if (!p)
        err = std::string("no service ") + kProvider;
    return p;
}

static std::string status_str(const ndk::ScopedAStatus &s)
{
    char b[96];
    snprintf(b, sizeof(b), "exception %d, service error %d", s.getExceptionCode(), s.getServiceSpecificError());
    return b;
}

bool provider_list(std::vector<std::string> &names, std::string &err)
{
    auto p = get_provider(err);
    if (!p)
        return false;
    auto s = p->getCameraIdList(&names);
    if (!s.isOk()) {
        err = "getCameraIdList: " + status_str(s);
        return false;
    }
    return true;
}

static std::shared_ptr<device::ICameraDevice> get_device(const std::string &name, std::string &err)
{
    auto p = get_provider(err);
    if (!p)
        return nullptr;
    std::shared_ptr<device::ICameraDevice> d;
    auto s = p->getCameraDeviceInterface(name, &d);
    if (!s.isOk() || !d) {
        err = "getCameraDeviceInterface(" + name + "): " + status_str(s);
        return nullptr;
    }
    return d;
}

bool provider_characteristics(const std::string &name, acam::Meta &out, std::string &err)
{
    auto d = get_device(name, err);
    if (!d)
        return false;
    device::CameraMetadata md;
    auto s = d->getCameraCharacteristics(&md);
    if (!s.isOk()) {
        err = "getCameraCharacteristics: " + status_str(s);
        return false;
    }
    if (!out.parse(md.metadata.data(), md.metadata.size())) {
        err = "characteristics: unreadable camera_metadata";
        return false;
    }
    return true;
}

bool provider_physical_characteristics(const std::string &name, const std::string &physId, acam::Meta &out,
                                       std::string &err)
{
    auto d = get_device(name, err);
    if (!d)
        return false;
    device::CameraMetadata md;
    auto s = d->getPhysicalCameraCharacteristics(physId, &md);
    if (!s.isOk()) {
        err = "getPhysicalCameraCharacteristics: " + status_str(s);
        return false;
    }
    return out.parse(md.metadata.data(), md.metadata.size());
}

/* ---- one open camera ---- */

struct Buf {
    AHardwareBuffer *ahb = nullptr;
    int64_t id = 0;
    bool sent = false; /* the HAL has its handle (cached by id) */
};

struct StreamState {
    StreamSpec spec {};
    device::HalStream hal;
    size_t bufSize = 0; /* BLOB */
    std::vector<Buf> bufs;
    std::deque<int> free;
};

struct StillReq {
    std::vector<int> ids;
    acam::Meta tweak;
};

class Callback;

struct HalCamera::Impl : std::enable_shared_from_this<HalCamera::Impl> {
    std::string name;
    std::shared_ptr<device::ICameraDevice> dev;
    std::shared_ptr<device::ICameraDeviceSession> session;
    std::shared_ptr<Callback> cb;
    FrameFn onFrame;
    ErrorFn onError;
    bool halBufferManager = false;

    std::mutex m;
    std::condition_variable cv;
    std::map<int, StreamState> streams;
    std::map<uint32_t, int64_t> shutter;             /* frame -> timestamp */
    std::map<uint32_t, int> inflight;                /* frame -> buffers still out */
    std::map<uint32_t, bool> isStill;
    uint32_t nextFrame = 0;
    bool repeating = false, recordTemplate = false;
    std::vector<int> repIds;
    acam::Meta repTweak;
    bool repSettingsDirty = true;
    std::deque<StillReq> stills;
    acam::Meta oneShot;
    bool haveOneShot = false;
    bool lastWasStill = false;
    bool stop = false;
    std::thread submitter;
    int maxInflight = 6;
    std::atomic<int> afState { -1 }, aeState { -1 };

    void submitLoop();
    bool buildSettings(device::RequestTemplate t, const acam::Meta &tweak, device::CameraMetadata &out);
    void handleResult(const device::CaptureResult &r);
    void giveBack(int streamId, int64_t bufferId);
};

class Callback : public device::BnCameraDeviceCallback {
public:
    explicit Callback(std::weak_ptr<HalCamera::Impl> d) : d_(d) {}

    ndk::ScopedAStatus notify(const std::vector<device::NotifyMsg> &msgs) override
    {
        auto d = d_.lock();
        if (!d)
            return ndk::ScopedAStatus::ok();
        for (auto &msg : msgs) {
            if (msg.getTag() == device::NotifyMsg::Tag::shutter) {
                auto &s = msg.get<device::NotifyMsg::Tag::shutter>();
                std::lock_guard<std::mutex> l(d->m);
                d->shutter[uint32_t(s.frameNumber)] = s.timestamp;
            } else {
                auto &e = msg.get<device::NotifyMsg::Tag::error>();
                char b[128];
                snprintf(b, sizeof(b), "HAL error %d on frame %d stream %d", int(e.errorCode), e.frameNumber,
                         e.errorStreamId);
                log_line("%s", b);
                if (e.errorCode == device::ErrorCode::ERROR_DEVICE && d->onError)
                    d->onError(int(e.errorCode), b);
            }
        }
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus processCaptureResult(const std::vector<device::CaptureResult> &results) override
    {
        auto d = d_.lock();
        if (d)
            for (auto &r : results)
                d->handleResult(r);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus requestStreamBuffers(const std::vector<device::BufferRequest> &reqs,
                                            std::vector<device::StreamBufferRet> *out,
                                            device::BufferRequestStatus *ret) override
    {
        auto d = d_.lock();
        *ret = device::BufferRequestStatus::FAILED_UNKNOWN;
        if (!d)
            return ndk::ScopedAStatus::ok();
        int ok = 0, bad = 0;
        std::lock_guard<std::mutex> l(d->m);
        for (auto &rq : reqs) {
            device::StreamBufferRet r;
            r.streamId = rq.streamId;
            auto it = d->streams.find(rq.streamId);
            if (it == d->streams.end() || it->second.free.empty()) {
                r.val.set<device::StreamBuffersVal::Tag::error>(
                    it == d->streams.end() ? device::StreamBufferRequestError::STREAM_DISCONNECTED
                                           : device::StreamBufferRequestError::NO_BUFFER_AVAILABLE);
                bad++;
            } else {
                std::vector<device::StreamBuffer> v;
                for (int n = 0; n < rq.numBuffersRequested && !it->second.free.empty(); n++) {
                    int i = it->second.free.front();
                    it->second.free.pop_front();
                    Buf &b = it->second.bufs[i];
                    device::StreamBuffer sb;
                    sb.streamId = rq.streamId;
                    sb.bufferId = b.id;
                    const hmos_native_handle *h = AHardwareBuffer_getNativeHandle(b.ahb);
                    for (int k = 0; k < h->numFds; k++)
                        sb.buffer.fds.emplace_back(dup(h->data[k]));
                    sb.buffer.ints.assign(h->data + h->numFds, h->data + h->numFds + h->numInts);
                    sb.status = device::BufferStatus::OK;
                    b.sent = true;
                    v.push_back(std::move(sb));
                }
                r.val.set<device::StreamBuffersVal::Tag::buffers>(std::move(v));
                ok++;
            }
            out->push_back(std::move(r));
        }
        *ret = bad == 0 ? device::BufferRequestStatus::OK
                        : ok ? device::BufferRequestStatus::FAILED_PARTIAL : device::BufferRequestStatus::FAILED_UNKNOWN;
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus returnStreamBuffers(const std::vector<device::StreamBuffer> &bufs) override
    {
        auto d = d_.lock();
        if (d)
            for (auto &b : bufs)
                d->giveBack(b.streamId, b.bufferId);
        return ndk::ScopedAStatus::ok();
    }

private:
    std::weak_ptr<HalCamera::Impl> d_;
};

void HalCamera::Impl::giveBack(int streamId, int64_t bufferId)
{
    std::lock_guard<std::mutex> l(m);
    auto it = streams.find(streamId);
    if (it == streams.end())
        return;
    for (size_t i = 0; i < it->second.bufs.size(); i++)
        if (it->second.bufs[i].id == bufferId) {
            it->second.free.push_back(int(i));
            break;
        }
    cv.notify_all();
}

static void wait_fence(const NativeHandle &f)
{
    if (f.fds.empty())
        return;
    struct pollfd p = { f.fds[0].get(), POLLIN, 0 };
    poll(&p, 1, 1000);
}

void HalCamera::Impl::handleResult(const device::CaptureResult &r)
{
    uint32_t fn = uint32_t(r.frameNumber);
    if (r.fmqResultSize == 0 && !r.result.metadata.empty()) {
        acam::Meta md;
        if (md.parse(r.result.metadata.data(), r.result.metadata.size())) {
            if (auto e = md.find(acam::CONTROL_AF_STATE))
                afState = e->u8(0);
            if (auto e = md.find(acam::CONTROL_AE_STATE))
                aeState = e->u8(0);
        }
    }
    for (auto &sb : r.outputBuffers) {
        AHardwareBuffer *ahb = nullptr;
        StreamSpec spec {};
        size_t bufSize = 0;
        int64_t ts = 0;
        {
            std::lock_guard<std::mutex> l(m);
            auto it = streams.find(sb.streamId);
            if (it != streams.end()) {
                for (auto &b : it->second.bufs)
                    if (b.id == sb.bufferId)
                        ahb = b.ahb;
                spec = it->second.spec;
                bufSize = it->second.bufSize;
            }
            auto s = shutter.find(fn);
            ts = s != shutter.end() ? s->second : now_ns();
        }
        if (ahb && sb.status == device::BufferStatus::OK && onFrame) {
            wait_fence(sb.releaseFence);
            Frame f {};
            f.streamId = sb.streamId;
            f.timestampNs = ts;
            f.frameNumber = fn;
            f.format = spec.format;
            f.width = spec.width;
            f.height = spec.height;
            f.afState = afState;
            f.aeState = aeState;
            if (spec.format == FMT_BLOB) {
                void *p = nullptr;
                if (AHardwareBuffer_lock(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &p) == 0 && p) {
                    /* the JPEG, then at the buffer's end a CameraBlob {blobId 0x00FF, blobSizeBytes} */
                    const uint8_t *b = static_cast<const uint8_t *>(p);
                    int32_t blob[2] = { 0, 0 };
                    if (bufSize >= 8)
                        memcpy(blob, b + bufSize - 8, 8);
                    f.data[0] = b;
                    f.size = blob[0] == 0xff && blob[1] > 0 && size_t(blob[1]) <= bufSize - 8 ? size_t(blob[1]) : 0;
                    if (!f.size) /* no transport header: up to the JPEG's end marker */
                        for (size_t i = 2; i + 1 < bufSize; i++)
                            if (b[i] == 0xff && b[i + 1] == 0xd9) {
                                f.size = i + 2;
                                break;
                            }
                    onFrame(f);
                    AHardwareBuffer_unlock(ahb, nullptr);
                }
            } else {
                AHardwareBuffer_Planes pl {};
                if (AHardwareBuffer_lockPlanes(ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &pl) == 0) {
                    for (uint32_t k = 0; k < 3 && k < pl.planeCount; k++) {
                        f.data[k] = static_cast<const uint8_t *>(pl.planes[k].data);
                        f.rowStride[k] = int(pl.planes[k].rowStride);
                        f.pixelStride[k] = int(pl.planes[k].pixelStride);
                    }
                    f.size = size_t(f.width) * f.height * 3 / 2;
                    onFrame(f);
                    AHardwareBuffer_unlock(ahb, nullptr);
                }
            }
        } else if (sb.status != device::BufferStatus::OK) {
            log_line("frame %u stream %d: buffer returned with error", fn, sb.streamId);
        }
        giveBack(sb.streamId, sb.bufferId);
        std::lock_guard<std::mutex> l(m);
        auto in = inflight.find(fn);
        if (in != inflight.end() && --in->second <= 0) {
            inflight.erase(in);
            shutter.erase(fn);
            isStill.erase(fn);
        }
    }
    cv.notify_all();
}

bool HalCamera::Impl::buildSettings(device::RequestTemplate t, const acam::Meta &tweak, device::CameraMetadata &out)
{
    device::CameraMetadata md;
    auto s = session->constructDefaultRequestSettings(t, &md);
    acam::Meta m;
    if (!s.isOk() || !m.parse(md.metadata.data(), md.metadata.size())) {
        log_line("constructDefaultRequestSettings(%d): %s", int(t), status_str(s).c_str());
        return false;
    }
    for (auto &e : tweak.entries)
        m.set(e.tag, e.type, e.data.data(), e.count);
    auto v = m.serialize();
    out.metadata.assign(v.begin(), v.end());
    return true;
}

void HalCamera::Impl::submitLoop()
{
    device::CameraMetadata repSettings, sent;
    bool haveSent = false;
    while (true) {
        std::vector<device::CaptureRequest> reqs;
        {
            std::unique_lock<std::mutex> l(m);
            auto ready = [&](const std::vector<int> &ids) {
                for (int id : ids) {
                    auto it = streams.find(id);
                    if (it == streams.end() || (!halBufferManager && it->second.free.empty()))
                        return false;
                }
                return true;
            };
            cv.wait(l, [&] {
                if (stop)
                    return true;
                if (int(inflight.size()) >= maxInflight)
                    return false;
                if (!stills.empty())
                    return ready(stills.front().ids);
                return repeating && ready(repIds);
            });
            if (stop)
                return;
            device::CaptureRequest rq;
            rq.frameNumber = int32_t(nextFrame++);
            rq.fmqSettingsSize = 0;
            rq.inputBuffer.streamId = -1;
            rq.inputWidth = rq.inputHeight = 0;
            std::vector<int> ids;
            bool still = !stills.empty();
            acam::Meta tweak;
            if (still) {
                ids = stills.front().ids;
                tweak = stills.front().tweak;
                stills.pop_front();
            } else {
                ids = repIds;
                tweak = repTweak;
            }
            bool needSettings = still || lastWasStill || repSettingsDirty || !haveSent;
            if (!still)
                repSettingsDirty = false;
            if (!still && haveOneShot) {
                for (auto &e : oneShot.entries)
                    tweak.set(e.tag, e.type, e.data.data(), e.count);
                oneShot = acam::Meta();
                haveOneShot = false;
                needSettings = true;
                repSettingsDirty = true; /* the request after goes without the trigger */
            }
            lastWasStill = still;
            for (int id : ids) {
                StreamState &st = streams[id];
                device::StreamBuffer sb;
                sb.streamId = id;
                sb.status = device::BufferStatus::OK;
                if (!halBufferManager) {
                    int i = st.free.front();
                    st.free.pop_front();
                    Buf &b = st.bufs[i];
                    sb.bufferId = b.id;
                    if (!b.sent) {
                        const hmos_native_handle *h = AHardwareBuffer_getNativeHandle(b.ahb);
                        for (int k = 0; k < h->numFds; k++)
                            sb.buffer.fds.emplace_back(dup(h->data[k]));
                        sb.buffer.ints.assign(h->data + h->numFds, h->data + h->numFds + h->numInts);
                        b.sent = true;
                    }
                } else {
                    sb.bufferId = 0;
                }
                rq.outputBuffers.push_back(std::move(sb));
            }
            inflight[uint32_t(rq.frameNumber)] = int(ids.size());
            isStill[uint32_t(rq.frameNumber)] = still;
            l.unlock();
            if (needSettings) {
                device::CameraMetadata md;
                device::RequestTemplate t = still ? device::RequestTemplate::STILL_CAPTURE
                                            : recordTemplate ? device::RequestTemplate::VIDEO_RECORD
                                                             : device::RequestTemplate::PREVIEW;
                if (!buildSettings(t, tweak, md)) {
                    std::lock_guard<std::mutex> g(m);
                    inflight.erase(uint32_t(rq.frameNumber));
                    stop = true;
                    if (onError)
                        onError(-1, "no request settings");
                    return;
                }
                rq.settings = std::move(md);
                haveSent = true;
            }
            reqs.push_back(std::move(rq));
        }
        int32_t n = 0;
        auto s = session->processCaptureRequest(reqs, {}, &n);
        if (!s.isOk() || n != int32_t(reqs.size())) {
            log_line("processCaptureRequest: %s, %d of %zu taken", status_str(s).c_str(), n, reqs.size());
            std::lock_guard<std::mutex> l(m);
            for (auto &rq : reqs) {
                for (auto &sb : rq.outputBuffers) {
                    auto &st = streams[sb.streamId];
                    for (size_t i = 0; i < st.bufs.size(); i++)
                        if (st.bufs[i].id == sb.bufferId)
                            st.free.push_back(int(i));
                }
                inflight.erase(uint32_t(rq.frameNumber));
            }
            if (onError)
                onError(-2, "processCaptureRequest failed");
            stop = true;
            return;
        }
    }
}

HalCamera::~HalCamera() { close(); }

bool HalCamera::open(const std::string &name, FrameFn onFrame, ErrorFn onError)
{
    d_ = std::make_shared<Impl>();
    d_->name = name;
    d_->onFrame = std::move(onFrame);
    d_->onError = std::move(onError);
    d_->dev = get_device(name, err_);
    if (!d_->dev)
        return false;
    device::CameraMetadata md;
    auto s = d_->dev->getCameraCharacteristics(&md);
    if (!s.isOk() || !chars_.parse(md.metadata.data(), md.metadata.size())) {
        err_ = "getCameraCharacteristics: " + status_str(s);
        return false;
    }
    if (auto e = chars_.find(acam::INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION))
        d_->halBufferManager = e->u8(0) == 0; /* HIDL_DEVICE_3_5: the HAL asks for buffers */
    if (auto e = chars_.find(acam::REQUEST_PIPELINE_MAX_DEPTH))
        d_->maxInflight = std::max(2, std::min(8, int(e->u8(0))));
    d_->cb = ndk::SharedRefBase::make<Callback>(d_);
    s = d_->dev->open(d_->cb, &d_->session);
    if (!s.isOk() || !d_->session) {
        err_ = "open: " + status_str(s) + (s.getServiceSpecificError() == 2 ? " (camera in use)" : "");
        return false;
    }
    log_line("%s open (buffers: %s, %d requests in flight)", name.c_str(),
             d_->halBufferManager ? "the HAL asks" : "ours with every request", d_->maxInflight);
    return true;
}

bool HalCamera::configure(const std::vector<StreamSpec> &specs)
{
    if (!d_ || !d_->session)
        return false;
    stopRepeating();
    {
        /* wait for the HAL to give every buffer back before the old streams go */
        std::unique_lock<std::mutex> l(d_->m);
        d_->cv.wait_for(l, std::chrono::seconds(2), [&] { return d_->inflight.empty(); });
    }
    if (d_->submitter.joinable()) {
        {
            std::lock_guard<std::mutex> l(d_->m);
            d_->stop = true;
        }
        d_->cv.notify_all();
        d_->submitter.join();
    }
    device::StreamConfiguration cfg;
    for (auto &sp : specs) {
        device::Stream st;
        st.id = sp.id;
        st.streamType = device::StreamType::OUTPUT;
        st.width = sp.width;
        st.height = sp.height;
        st.format = PixelFormat(sp.format);
        st.usage = BufferUsage(int64_t(BufferUsage::CPU_READ_OFTEN));
        st.dataSpace = sp.format == FMT_BLOB ? Dataspace::JFIF : Dataspace::JFIF;
        st.rotation = device::StreamRotation::ROTATION_0;
        st.physicalCameraId = "";
        st.bufferSize = sp.format == FMT_BLOB ? int32_t(jpeg_buffer_size(chars_, sp.width, sp.height)) : 0;
        st.groupId = -1;
        st.sensorPixelModesUsed = { metadata::SensorPixelMode::ANDROID_SENSOR_PIXEL_MODE_DEFAULT };
        st.dynamicRangeProfile =
            metadata::RequestAvailableDynamicRangeProfilesMap::ANDROID_REQUEST_AVAILABLE_DYNAMIC_RANGE_PROFILES_MAP_STANDARD;
        st.useCase = metadata::ScalerAvailableStreamUseCases::ANDROID_SCALER_AVAILABLE_STREAM_USE_CASES_DEFAULT;
        st.colorSpace = -1;
        cfg.streams.push_back(std::move(st));
    }
    cfg.operationMode = device::StreamConfigurationMode::NORMAL_MODE;
    auto empty = acam::Meta().serialize();
    cfg.sessionParams.metadata.assign(empty.begin(), empty.end());
    static int counter = 0;
    cfg.streamConfigCounter = counter++;
    cfg.multiResolutionInputImage = false;
    std::vector<device::HalStream> hal;
    auto s = d_->session->configureStreams(cfg, &hal);
    if (!s.isOk()) {
        err_ = "configureStreams: " + status_str(s);
        return false;
    }
    std::lock_guard<std::mutex> l(d_->m);
    for (auto &st : d_->streams)
        for (auto &b : st.second.bufs)
            AHardwareBuffer_release(b.ahb);
    d_->streams.clear();
    static int64_t nextId = 1;
    for (auto &h : hal) {
        const StreamSpec *sp = nullptr;
        for (auto &x : specs)
            if (x.id == h.id)
                sp = &x;
        if (!sp)
            continue;
        StreamState &st = d_->streams[h.id];
        st.spec = *sp;
        st.hal = h;
        AHardwareBuffer_Desc desc {};
        if (sp->format == FMT_BLOB) {
            st.bufSize = jpeg_buffer_size(chars_, sp->width, sp->height);
            desc.width = uint32_t(st.bufSize);
            desc.height = 1;
            desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        } else {
            desc.width = uint32_t(sp->width);
            desc.height = uint32_t(sp->height);
            desc.format = uint32_t(h.overrideFormat);
        }
        desc.layers = 1;
        desc.usage = uint64_t(h.producerUsage) | uint64_t(h.consumerUsage) | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                     (1ULL << 17) /* BufferUsage::CAMERA_OUTPUT */;
        int n = std::max(2, h.maxBuffers) + 2;
        for (int i = 0; i < n; i++) {
            Buf b;
            int r = AHardwareBuffer_allocate(&desc, &b.ahb);
            if (r) {
                err_ = "AHardwareBuffer_allocate failed (" + std::to_string(r) + ")";
                log_line("stream %d: %s, format 0x%x usage 0x%llx", h.id, err_.c_str(), desc.format,
                         (unsigned long long)desc.usage);
                return false;
            }
            b.id = nextId++;
            st.bufs.push_back(b);
            st.free.push_back(i);
        }
        log_line("stream %d: %dx%d format 0x%x -> HAL format 0x%x, producer usage 0x%llx, %d buffers (HAL max %d)",
                 h.id, sp->width, sp->height, sp->format, int(h.overrideFormat),
                 (unsigned long long)h.producerUsage, n, h.maxBuffers);
    }
    d_->stop = false;
    d_->repSettingsDirty = true;
    auto self = d_;
    d_->submitter = std::thread([self] { self->submitLoop(); });
    return true;
}

bool HalCamera::startRepeating(const std::vector<int> &ids, bool record, const acam::Meta &tweak)
{
    if (!d_)
        return false;
    std::lock_guard<std::mutex> l(d_->m);
    d_->repIds = ids;
    d_->recordTemplate = record;
    d_->repTweak = tweak;
    d_->repSettingsDirty = true;
    d_->repeating = true;
    d_->cv.notify_all();
    return true;
}

void HalCamera::updateSettings(const acam::Meta &tweak)
{
    if (!d_)
        return;
    std::lock_guard<std::mutex> l(d_->m);
    for (auto &e : tweak.entries)
        d_->repTweak.set(e.tag, e.type, e.data.data(), e.count);
    d_->repSettingsDirty = true;
}

void HalCamera::triggerOnce(const acam::Meta &t)
{
    if (!d_)
        return;
    std::lock_guard<std::mutex> l(d_->m);
    for (auto &e : t.entries)
        d_->oneShot.set(e.tag, e.type, e.data.data(), e.count);
    d_->haveOneShot = true;
}

void HalCamera::stopRepeating()
{
    if (!d_)
        return;
    std::lock_guard<std::mutex> l(d_->m);
    d_->repeating = false;
}

bool HalCamera::captureStill(const std::vector<int> &ids, const acam::Meta &tweak)
{
    if (!d_)
        return false;
    std::lock_guard<std::mutex> l(d_->m);
    d_->stills.push_back({ ids, tweak });
    d_->cv.notify_all();
    return true;
}

void HalCamera::close()
{
    if (!d_)
        return;
    {
        std::lock_guard<std::mutex> l(d_->m);
        d_->repeating = false;
        d_->stills.clear();
    }
    if (d_->session) {
        {
            std::unique_lock<std::mutex> l(d_->m);
            d_->cv.wait_for(l, std::chrono::seconds(2), [&] { return d_->inflight.empty(); });
        }
        if (!d_->inflight.empty())
            d_->session->flush();
    }
    {
        std::lock_guard<std::mutex> l(d_->m);
        d_->stop = true;
    }
    d_->cv.notify_all();
    if (d_->submitter.joinable())
        d_->submitter.join();
    if (d_->session)
        d_->session->close();
    d_->session.reset();
    {
        std::lock_guard<std::mutex> l(d_->m);
        for (auto &st : d_->streams)
            for (auto &b : st.second.bufs)
                AHardwareBuffer_release(b.ahb);
        d_->streams.clear();
    }
    d_->dev.reset();
    d_.reset();
}

} // namespace hmoscam

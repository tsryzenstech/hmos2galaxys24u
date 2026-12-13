/*
 * Display buffer VDI for HarmonyOS on the Galaxy S24 Ultra (SM8650), from hmos2sweet.
 *
 * Allocates graphics buffers from a dma-buf heap (/dev/dma_heap/qcom,system or system), or, on a kernel
 * without heaps (sweet), as DRM "dumb" buffers exported with PRIME, and hands them out as dma-buf fds
 * inside a BufferHandle. Mesa (freedreno on KGSL) renders into them, the composer reads them.
 *
 * Interface: OpenHarmony 5.0.x IDisplayBufferVdi (vtable verified against the
 * HarmonyOS 5.0.5 vendor library).  License: Apache-2.0
 */
#define SWEET_LOG_TAG "HmosGralloc"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <xf86drm.h>
#include <drm.h>
#include <drm_mode.h>

#include "idisplay_buffer_vdi.h"
#include "v1_0/display_composer_type.h"
#include "hmos_log.h"

using namespace OHOS::HDI::Display::Buffer::V1_0;
using namespace OHOS::HDI::Display::Composer::V1_0;

namespace {
constexpr int32_t DISPLAY_SUCCESS_ = 0;
constexpr int32_t DISPLAY_FAILURE_ = -1;
constexpr int32_t DISPLAY_PARAM_ERR_ = -2;
constexpr int32_t DISPLAY_NOMEM_ = -6;
constexpr int32_t DISPLAY_NOT_SUPPORT_ = -5;

struct FormatInfo {
    uint32_t bitsPerPixel;   /* for the first plane, used for the dumb allocation */
    uint32_t heightNum;      /* total height = height * heightNum / heightDen */
    uint32_t heightDen;
};

bool GetFormatInfo(uint32_t format, FormatInfo &fi)
{
    switch (format) {
        case PIXEL_FMT_RGBX_8888:
        case PIXEL_FMT_RGBA_8888:
        case PIXEL_FMT_BGRX_8888:
        case PIXEL_FMT_BGRA_8888:
        case PIXEL_FMT_RGBA_1010102:
            fi = {32, 1, 1}; return true;
        case PIXEL_FMT_RGB_888:
            fi = {24, 1, 1}; return true;
        case PIXEL_FMT_RGB_565:
        case PIXEL_FMT_BGR_565:
        case PIXEL_FMT_RGBA_4444:
        case PIXEL_FMT_RGBX_4444:
        case PIXEL_FMT_BGRA_4444:
        case PIXEL_FMT_BGRX_4444:
        case PIXEL_FMT_RGBA_5551:
        case PIXEL_FMT_RGBX_5551:
        case PIXEL_FMT_BGRA_5551:
        case PIXEL_FMT_BGRX_5551:
        case PIXEL_FMT_YUYV_422_PKG:
        case PIXEL_FMT_UYVY_422_PKG:
        case PIXEL_FMT_YVYU_422_PKG:
        case PIXEL_FMT_VYUY_422_PKG:
        case PIXEL_FMT_YUV_422_I:
            fi = {16, 1, 1}; return true;
        case 38: /* PIXEL_FMT_BLOB: camera JPEG output, sized like a 4:2:0 frame */
        case PIXEL_FMT_YCBCR_420_SP:
        case PIXEL_FMT_YCRCB_420_SP:
        case PIXEL_FMT_YCBCR_420_P:
        case PIXEL_FMT_YCRCB_420_P:
            fi = {8, 3, 2}; return true;
        case PIXEL_FMT_YCBCR_422_SP:
        case PIXEL_FMT_YCRCB_422_SP:
        case PIXEL_FMT_YCBCR_422_P:
        case PIXEL_FMT_YCRCB_422_P:
            fi = {8, 2, 1}; return true;
        default:
            return false;
    }
}

int DrmFd()
{
    static int fd = -1;
    static std::once_flag once;
    std::call_once(once, [] {
        const char *nodes[] = {"/dev/dri/card0", "/dev/dri/renderD128"};
        for (const char *n : nodes) {
            fd = open(n, O_RDWR | O_CLOEXEC);
            if (fd >= 0) {
                /* never keep DRM master: the composer needs it for KMS */
                if (drmIsMaster(fd)) {
                    drmDropMaster(fd);
                }
                SLOGI("using %{public}s fd %{public}d", n, fd);
                break;
            }
            SLOGE("open %{public}s failed: %{public}d", n, errno);
        }
    });
    return fd;
}

/*
 * Galaxy S24 Ultra (GKI 6.1): buffers come from a dma-buf heap. In a OneOS session /dev/dri/card0 belongs
 * to One UI's composer, and the heap's buffers import into KGSL (Mesa) and map in the composer alike.
 * Cached heap first: the composer copies the client target with the CPU (DMA_BUF_IOCTL_SYNC around it).
 */
int HeapFd()
{
    static int fd = -1;
    static std::once_flag once;
    std::call_once(once, [] {
        const char *heaps[] = {"/dev/dma_heap/qcom,system", "/dev/dma_heap/system"};
        for (const char *h : heaps) {
            fd = open(h, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                SLOGI("using dma-buf heap %{public}s", h);
                break;
            }
        }
    });
    return fd;
}

int HeapAlloc(uint64_t size)
{
    int heap = HeapFd();
    if (heap < 0) {
        return -1;
    }
    struct dma_heap_allocation_data a = {};
    a.len = size;
    a.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &a) != 0) {
        SLOGE("dma-heap alloc %{public}llu failed: %{public}d", (unsigned long long)size, errno);
        return -1;
    }
    return static_cast<int>(a.fd);
}

int DumbAlloc(uint32_t w, uint32_t h, uint32_t bpp, uint32_t &pitch, uint64_t &size)
{
    int drm = DrmFd();
    if (drm < 0) {
        return -1;
    }
    struct drm_mode_create_dumb create = {};
    create.width = w;
    create.height = h;
    create.bpp = bpp;
    if (drmIoctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
        SLOGE("CREATE_DUMB %{public}ux%{public}u bpp %{public}u failed: %{public}d", w, h, bpp, errno);
        return -1;
    }
    int dmaFd = -1;
    int ret = drmPrimeHandleToFD(drm, create.handle, DRM_CLOEXEC | DRM_RDWR, &dmaFd);
    struct drm_mode_destroy_dumb destroy = {create.handle};
    drmIoctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy); /* the dma-buf keeps the object alive */
    if (ret != 0 || dmaFd < 0) {
        SLOGE("PRIME export failed: %{public}d", errno);
        return -1;
    }
    pitch = create.pitch;
    size = create.size;
    return dmaFd;
}

struct MetaKey {
    dev_t dev;
    ino_t ino;
    bool operator<(const MetaKey &o) const { return dev != o.dev ? dev < o.dev : ino < o.ino; }
};

/* the metadata tail of a buffer we allocated: kMetaBytes at offset handle.size (page aligned) of the dma-buf,
 * "HMMD", used bytes, then {key, length, value padded to 4}... */
constexpr uint32_t kMetaBytes = 16384;
constexpr uint32_t kMetaMagic = 0x444d4d48; /* "HMMD" */

class SharedMeta {
public:
    /* init: AllocMem's new buffer (stamps the tail); otherwise a buffer without the stamp is not ours */
    explicit SharedMeta(const BufferHandle &h, bool init = false)
    {
        if (h.fd < 0 || h.size <= 0 || (h.size & 4095) != 0) {
            return;
        }
        off_t end = lseek(h.fd, 0, SEEK_END);
        if (end < static_cast<off_t>(h.size) + static_cast<off_t>(kMetaBytes)) {
            return; /* no tail: not one of ours */
        }
        void *p = mmap(nullptr, kMetaBytes, PROT_READ | PROT_WRITE, MAP_SHARED, h.fd, h.size);
        if (p == MAP_FAILED) {
            return;
        }
        p_ = static_cast<uint8_t *>(p);
        if (Get32(0) != kMetaMagic) {
            if (!init) {
                munmap(p_, kMetaBytes);
                p_ = nullptr;
                return;
            }
            Put32(0, kMetaMagic);
            Put32(4, 8);
        }
    }
    ~SharedMeta()
    {
        if (p_ != nullptr) {
            munmap(p_, kMetaBytes);
        }
    }
    bool ok() const { return p_ != nullptr; }

    void Read(std::map<uint32_t, std::vector<uint8_t>> &all) const
    {
        uint32_t used = std::min(Get32(4), kMetaBytes);
        for (uint32_t o = 8; o + 8 <= used;) {
            uint32_t key = Get32(o), len = Get32(o + 4);
            if (len > used - o - 8) {
                break;
            }
            all[key].assign(p_ + o + 8, p_ + o + 8 + len);
            o += 8 + ((len + 3) & ~3u);
        }
    }
    bool Write(const std::map<uint32_t, std::vector<uint8_t>> &all)
    {
        uint32_t o = 8;
        for (auto &kv : all) {
            uint32_t len = static_cast<uint32_t>(kv.second.size());
            if (o + 8 + ((len + 3) & ~3u) > kMetaBytes) {
                return false;
            }
            Put32(o, kv.first);
            Put32(o + 4, len);
            if (len != 0) {
                memcpy(p_ + o + 8, kv.second.data(), len);
            }
            o += 8 + ((len + 3) & ~3u);
        }
        Put32(4, o);
        return true;
    }

private:
    uint32_t Get32(uint32_t o) const
    {
        uint32_t v;
        memcpy(&v, p_ + o, 4);
        return v;
    }
    void Put32(uint32_t o, uint32_t v) { memcpy(p_ + o, &v, 4); }
    uint8_t *p_ = nullptr;
};

class SweetBufferVdi : public IDisplayBufferVdi {
public:
    int32_t AllocMem(const AllocInfo &info, BufferHandle *&handle) const override
    {
        FormatInfo fi;
        if (info.width == 0 || info.height == 0 || !GetFormatInfo(info.format, fi)) {
            SLOGE("unsupported alloc %{public}ux%{public}u fmt %{public}u", info.width, info.height, info.format);
            return DISPLAY_NOT_SUPPORT_;
        }
        /* width aligned to 64 px (Adreno needs >= 64-byte pitch alignment), height covers all planes */
        uint32_t alignedW = (info.width + 63) & ~63u;
        uint32_t allocH = (info.height * fi.heightNum + fi.heightDen - 1) / fi.heightDen;
        uint32_t pitch = alignedW * fi.bitsPerPixel / 8;
        uint64_t size = ((uint64_t)pitch * allocH + 4095) & ~4095ull;
        int dmaFd = HeapAlloc(size + kMetaBytes); /* + the shared metadata tail (SharedMeta) */
        bool tail = dmaFd >= 0;
        if (dmaFd < 0) {
            /* no dma-buf heap (sweet's 4.14 kernel): a DRM dumb buffer exported with PRIME */
            dmaFd = DumbAlloc(alignedW, allocH, fi.bitsPerPixel, pitch, size);
        }
        if (dmaFd < 0) {
            return DISPLAY_NOMEM_;
        }
        auto *bh = static_cast<BufferHandle *>(calloc(1, sizeof(BufferHandle)));
        if (bh == nullptr) {
            close(dmaFd);
            return DISPLAY_NOMEM_;
        }
        bh->fd = dmaFd;
        bh->width = static_cast<int32_t>(info.width);
        bh->height = static_cast<int32_t>(info.height);
        bh->stride = static_cast<int32_t>(pitch);
        bh->size = static_cast<int32_t>(size);
        bh->format = static_cast<int32_t>(info.format);
        bh->usage = info.usage;
        bh->virAddr = nullptr;
        bh->phyAddr = 0;
        bh->reserveFds = 0;
        bh->reserveInts = 0;
        if (tail) {
            SharedMeta stamp(*bh, true);
        }
        handle = bh;
        SLOGI("alloc %{public}ux%{public}u fmt %{public}u -> fd %{public}d stride %{public}u size %{public}llu",
            info.width, info.height, info.format, dmaFd, pitch, (unsigned long long)size);
        return DISPLAY_SUCCESS_;
    }

    void FreeMem(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr != nullptr) {
            munmap(bh->virAddr, bh->size);
            bh->virAddr = nullptr;
        }
        if (bh->fd >= 0) {
            close(bh->fd);
        }
        for (uint32_t i = 0; i < bh->reserveFds; i++) {
            if (bh->reserve[i] >= 0) {
                close(bh->reserve[i]);
            }
        }
        free(bh);
    }

    void *Mmap(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr != nullptr) {
            return bh->virAddr;
        }
        void *p = mmap(nullptr, bh->size, PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
        if (p == MAP_FAILED) {
            SLOGE("mmap fd %{public}d size %{public}d failed: %{public}d", bh->fd, bh->size, errno);
            return nullptr;
        }
        bh->virAddr = p;
        return p;
    }

    int32_t Unmap(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr == nullptr) {
            return DISPLAY_PARAM_ERR_;
        }
        munmap(bh->virAddr, bh->size);
        bh->virAddr = nullptr;
        return DISPLAY_SUCCESS_;
    }

    int32_t FlushCache(const BufferHandle &handle) const override
    {
        struct dma_buf_sync s = {DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW};
        ioctl(handle.fd, DMA_BUF_IOCTL_SYNC, &s);
        return DISPLAY_SUCCESS_;
    }

    int32_t InvalidateCache(const BufferHandle &handle) const override
    {
        struct dma_buf_sync s = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
        ioctl(handle.fd, DMA_BUF_IOCTL_SYNC, &s);
        return DISPLAY_SUCCESS_;
    }

    int32_t IsSupportedAlloc(const std::vector<VerifyAllocInfo> &infos, std::vector<bool> &supporteds) const override
    {
        supporteds.clear();
        for (const auto &i : infos) {
            FormatInfo fi;
            supporteds.push_back(GetFormatInfo(i.format, fi));
        }
        return DISPLAY_SUCCESS_;
    }

    int32_t RegisterBuffer(const BufferHandle &handle) override
    {
        return DISPLAY_SUCCESS_;
    }

    /* Metadata (colour space, HDR, ...) lives in the buffer: AllocMem reserves kMetaBytes after the image, so
     * every process that gets the buffer reads what the producer set, as a real gralloc's shared metadata
     * region gives (the media library's YUV -> RGBA thumbnail conversion fails without the photo's colour
     * space). Buffers without that tail (not ours) keep metadata per process, keyed by the dma-buf inode. */
    int32_t SetMetadata(const BufferHandle &handle, uint32_t key, const std::vector<uint8_t> &value) override
    {
        std::map<uint32_t, std::vector<uint8_t>> all;
        SharedMeta sm(handle);
        if (sm.ok()) {
            sm.Read(all);
            all[key] = value;
            return sm.Write(all) ? DISPLAY_SUCCESS_ : DISPLAY_NOMEM_;
        }
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        meta_[k][key] = value;
        return DISPLAY_SUCCESS_;
    }

    int32_t GetMetadata(const BufferHandle &handle, uint32_t key, std::vector<uint8_t> &value) override
    {
        std::map<uint32_t, std::vector<uint8_t>> all;
        if (!AllMetadata(handle, all)) {
            return DISPLAY_PARAM_ERR_;
        }
        auto it = all.find(key);
        if (it == all.end()) {
            return DISPLAY_NOT_SUPPORT_;
        }
        value = it->second;
        return DISPLAY_SUCCESS_;
    }

    int32_t ListMetadataKeys(const BufferHandle &handle, std::vector<uint32_t> &keys) override
    {
        keys.clear();
        std::map<uint32_t, std::vector<uint8_t>> all;
        if (!AllMetadata(handle, all)) {
            return DISPLAY_PARAM_ERR_;
        }
        for (auto &kv : all) {
            keys.push_back(kv.first);
        }
        return DISPLAY_SUCCESS_;
    }

    int32_t EraseMetadataKey(const BufferHandle &handle, uint32_t key) override
    {
        SharedMeta sm(handle);
        if (sm.ok()) {
            std::map<uint32_t, std::vector<uint8_t>> all;
            sm.Read(all);
            all.erase(key);
            return sm.Write(all) ? DISPLAY_SUCCESS_ : DISPLAY_NOMEM_;
        }
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        auto it = meta_.find(k);
        if (it != meta_.end()) {
            it->second.erase(key);
        }
        return DISPLAY_SUCCESS_;
    }

    /* YUV 4:2:0 planes as AllocMem lays them out (Y rows of `stride` bytes, chroma after `height` rows), as
     * Y, U, V like Android's ycbcr: SurfaceBuffer::GetPlanesInfo hands them on, and image_utils'
     * GetYuvInfoFromDmaBuffer (camera_service's YUV photos) reads columnStride (vStride) as the row stride
     * and the chroma plane from U (NV12) or V (NV21). Other formats: not supported, as before. */
    /* composer v1_1 PixelFormat (not in the 5.0 display_type.h we build against) */
    static constexpr int32_t kFmtYcbcrP010 = 35;
    static constexpr int32_t kFmtYcrcbP010 = 36;

    int32_t GetImageLayout(const BufferHandle &handle, OHOS::HDI::Display::Buffer::V1_2::ImageLayout &layout) const override
    {
        using OHOS::HDI::Display::Buffer::V1_2::ImagePlane;
        uint32_t s = static_cast<uint32_t>(handle.stride), h = static_cast<uint32_t>(handle.height);
        uint32_t c = s * h;
        layout.pixelFormat = static_cast<uint32_t>(handle.format);
        layout.planes.clear();
        switch (handle.format) {
            case PIXEL_FMT_YCBCR_420_SP:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c, s, s}, ImagePlane{c + 1, s, s}};
                return DISPLAY_SUCCESS_;
            case PIXEL_FMT_YCRCB_420_SP:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c + 1, s, s}, ImagePlane{c, s, s}};
                return DISPLAY_SUCCESS_;
            case PIXEL_FMT_YCBCR_420_P:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c, s / 2, s / 2}, ImagePlane{c + c / 4, s / 2, s / 2}};
                return DISPLAY_SUCCESS_;
            case PIXEL_FMT_YCRCB_420_P:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c + c / 4, s / 2, s / 2}, ImagePlane{c, s / 2, s / 2}};
                return DISPLAY_SUCCESS_;
            case PIXEL_FMT_YCBCR_422_SP:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c, s, s}, ImagePlane{c + 1, s, s}};
                return DISPLAY_SUCCESS_;
            case PIXEL_FMT_YCRCB_422_SP:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c + 1, s, s}, ImagePlane{c, s, s}};
                return DISPLAY_SUCCESS_;
            case kFmtYcbcrP010: /* 16-bit samples; the stride is in bytes */
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c, s, s}, ImagePlane{c + 2, s, s}};
                return DISPLAY_SUCCESS_;
            case kFmtYcrcbP010:
                layout.planes = {ImagePlane{0, s, s}, ImagePlane{c + 2, s, s}, ImagePlane{c, s, s}};
                return DISPLAY_SUCCESS_;
            default:
                /* packed formats (RGBA, RGB565, YUYV...): one plane. image_utils' CreateMemory asks for the layout of
                 * every DMA PixelMap it allocates, an RGBA thumbnail included */
                layout.planes = {ImagePlane{0, s, s}};
                return DISPLAY_SUCCESS_;
        }
    }

    /* HarmonyOS 7's buffer services (OpenHarmony 6) call three more slots of the VDI: 0x78, 0x80 and 0x88
     * (checked in 7.0.0.111's libmapper_service_1.0 and liballocator_service_1.0). The 5.0 header we build
     * against ends at GetImageLayout, so they are declared here, in the same order, and appended to the
     * vtable. They answer as upstream's default does: NOT_SUPPORT (-2). HarmonyOS 5 never calls them. */
    virtual int32_t IsSupportAllocPassthrough(const AllocInfo &info) const
    {
        (void)info;
        return -2;
    }
    virtual int32_t ReAllocMem(const AllocInfo &info, const BufferHandle &inHandle, BufferHandle *&outHandle) const
    {
        (void)info;
        (void)inHandle;
        (void)outHandle;
        return -2;
    }
    virtual int32_t CloneDmaBufferHandle(const BufferHandle &inHandle, BufferHandle *&outHandle) const
    {
        (void)inHandle;
        (void)outHandle;
        return -2;
    }

private:
    bool AllMetadata(const BufferHandle &handle, std::map<uint32_t, std::vector<uint8_t>> &all)
    {
        SharedMeta sm(handle);
        if (sm.ok()) {
            sm.Read(all);
            return true;
        }
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return false;
        }
        std::lock_guard<std::mutex> l(mutex_);
        auto it = meta_.find(k);
        if (it != meta_.end()) {
            all = it->second;
        }
        return true;
    }

    static bool KeyOf(const BufferHandle &h, MetaKey &k)
    {
        struct stat st;
        if (h.fd < 0 || fstat(h.fd, &st) != 0) {
            return false;
        }
        k = {st.st_dev, st.st_ino};
        return true;
    }
    std::mutex mutex_;
    std::map<MetaKey, std::map<uint32_t, std::vector<uint8_t>>> meta_;
};
} // namespace

extern "C" IDisplayBufferVdi *CreateDisplayBufferVdi()
{
    SLOGI("hmos2galaxys24u display buffer VDI (dma-buf heap, DRM dumb fallback)");
    return new SweetBufferVdi();
}

extern "C" void DestroyDisplayBufferVdi(IDisplayBufferVdi *vdi)
{
    delete vdi;
}

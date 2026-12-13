/*
 * oh_meta.h: HarmonyOS camera metadata as the HDI carries it (MetadataUtils::ConvertMetadataToVec /
 * ConvertVecToMetadata, drivers_interface/camera/metadata): u32 tagCount, u32 itemCapacity, u32 dataCapacity,
 * then per item u32 index, u32 tag, u32 type, u32 count and the values. Written and read here without
 * libmetadata, whose CameraMetadata class changed shape in HarmonyOS 7 (a vtable and a virtual base).
 * The receiver checks each tag's type against its own table: every tag below carries its own type.
 *
 * License: Apache-2.0
 */
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace ohmeta {

enum Type : uint32_t { BYTE = 0, INT32 = 1, UINT32 = 2, FLOAT = 3, INT64 = 4, DOUBLE = 5, RATIONAL = 6 };

inline size_t type_size(uint32_t t)
{
    static const size_t s[] = { 1, 4, 4, 4, 8, 8, 8 };
    return t < 7 ? s[t] : 0;
}

/* drivers_interface/camera/metadata/include/camera_device_ability_items.h (OpenHarmony 5.x values) */
enum Tag : uint32_t {
    ABILITY_CAMERA_POSITION = 0x0,                    /* byte */
    ABILITY_CAMERA_TYPE = 0x1,                        /* byte */
    ABILITY_CAMERA_CONNECTION_TYPE = 0x2,             /* byte */
    ABILITY_FPS_RANGES = 0x4,                         /* int32 */
    ABILITY_FLASH_AVAILABLE = 0x5,                    /* byte */
    ABILITY_CAMERA_MODES = 0x9,                       /* byte */
    SENSOR_EXPOSURE_TIME = 0x20000,                   /* int64 */
    SENSOR_ORIENTATION = 0x20002,                     /* int32 */
    ABILITY_MUTE_MODES = 0x20003,                     /* byte */
    SENSOR_INFO_ACTIVE_ARRAY_SIZE = 0x30000,          /* int32 */
    SENSOR_INFO_PHYSICAL_SIZE = 0x30003,              /* float */
    SENSOR_INFO_PIXEL_ARRAY_SIZE = 0x30004,           /* int32 */
    STATISTICS_FACE_DETECT_MODE = 0x40000,            /* byte */
    CONTROL_AE_EXPOSURE_COMPENSATION = 0x10000001,    /* int32 */
    CONTROL_AE_LOCK = 0x10000002,                     /* byte */
    CONTROL_FPS_RANGES = 0x10000006,                  /* int32 */
    CONTROL_AWB_LOCK = 0x1000000c,                    /* byte */
    CONTROL_AWB_MODE = 0x1000000d,                    /* byte */
    ABILITY_AE_COMPENSATION_RANGE = 0x10000012,       /* int32: CameraDevice's exposure bias range */
    ABILITY_AE_COMPENSATION_STEP = 0x10000013,        /* rational */
    CONTROL_AE_COMPENSATION_RANGE = 0x10000014,       /* int32 */
    CONTROL_AE_COMPENSATION_STEP = 0x10000015,        /* rational */
    CONTROL_CAPTURE_MIRROR_SUPPORTED = 0x10000018,    /* byte */
    CONTROL_CAPTURE_MIRROR = 0x10000019,              /* byte */
    CONTROL_FOCUS_STATE = 0x1000001a,                 /* byte */
    CONTROL_METER_POINT = 0x1000001b,                 /* int32 */
    CONTROL_EXPOSURE_STATE = 0x1000001d,              /* byte */
    /* HarmonyOS 7 "supportedGenerateOriginalImage": the modes in which PhotoOutput.enableOriginalImage works */
    ABILITY_GENERATE_ORIGINAL_IMAGE = 0x10000043,     /* byte: mode... */
    ABILITY_EXPOSURE_MODES = 0x10010002,              /* byte */
    CONTROL_EXPOSURE_MODE = 0x10010003,               /* byte */
    ABILITY_FOCUS_MODES = 0x10020002,                 /* byte */
    CONTROL_FOCUS_MODE = 0x10020003,                  /* byte */
    ABILITY_FOCAL_LENGTH = 0x10020004,                /* float */
    /* HarmonyOS 7 only (libmetadata "lensEquivalentFocus", after OpenHarmony's equivalentFocus 0x1002000a):
     * CameraDevice.lensEquivalentFocalLength; the Camera app fails its init while it is missing */
    ABILITY_LENS_EQUIVALENT_FOCUS = 0x1002000b,       /* int32 */
    ABILITY_DEVICE_AVAILABLE_AWBMODES = 0x10030000,   /* byte */
    ABILITY_FLASH_MODES = 0x10040002,                 /* byte */
    CONTROL_FLASH_MODE = 0x10040003,                  /* byte */
    CONTROL_FLASH_STATE = 0x10040004,                 /* byte */
    ABILITY_ZOOM_RATIO_RANGE = 0x10050000,            /* float */
    ABILITY_ZOOM_CAP = 0x10050003,                    /* int32: min*100, max*100 */
    ABILITY_SCENE_ZOOM_CAP = 0x10050004,              /* int32: {mode, min*100, max*100}... (GetZoomRatioRange) */
    CONTROL_ZOOM_RATIO = 0x10050001,                  /* float */
    ABILITY_STREAM_AVAILABLE_BASIC_CONFIGURATIONS = 0x30000000, /* int32 */
    STREAM_AVAILABLE_FORMATS = 0x30000001,            /* int32: {mode, photo format..., -1}... */
    ABILITY_STREAM_AVAILABLE_EXTEND_CONFIGURATIONS = 0x30000002, /* int32 */
    JPEG_ORIENTATION = 0x30020003,                    /* int32 */
    JPEG_QUALITY = 0x30020004,                        /* byte */
    ABILITY_VIDEO_STABILIZATION_MODES = 0x30030000,   /* byte */
    CONTROL_VIDEO_STABILIZATION_MODE = 0x30030001,    /* byte */
};

/* enum values used */
enum {
    POSITION_FRONT = 0, POSITION_BACK = 1, POSITION_OTHER = 2,
    TYPE_WIDE_ANGLE = 0, TYPE_ULTRA_WIDE = 1, TYPE_TELEPHOTO = 2, TYPE_UNSPECIFIED = 5,
    CONNECTION_BUILTIN = 0,
    EXPOSURE_MODE_MANUAL = 0, EXPOSURE_MODE_CONTINUOUS_AUTO = 1, EXPOSURE_MODE_LOCKED = 2, EXPOSURE_MODE_AUTO = 3,
    FOCUS_MODE_MANUAL = 0, FOCUS_MODE_CONTINUOUS_AUTO = 1, FOCUS_MODE_AUTO = 2, FOCUS_MODE_LOCKED = 3,
    FLASH_MODE_CLOSE = 0, FLASH_MODE_OPEN = 1, FLASH_MODE_AUTO = 2, FLASH_MODE_ALWAYS_OPEN = 3,
    FOCUS_STATE_SCAN = 0, FOCUS_STATE_FOCUSED = 1, FOCUS_STATE_UNFOCUSED = 2,
    EXPOSURE_STATE_SCAN = 0, EXPOSURE_STATE_CONVERGED = 1,
    JPEG_LEVEL_LOW = 0, JPEG_LEVEL_MIDDLE = 1, JPEG_LEVEL_HIGH = 2,
    STAB_OFF = 0, STAB_LOW = 1, STAB_MIDDLE = 2, STAB_HIGH = 3, STAB_AUTO = 4,
    MUTE_MODE_OFF = 0,
    /* OHOS_CAMERA_FORMAT_* (stream configurations) */
    FORMAT_RGBA_8888 = 1, FORMAT_YCBCR_420_888 = 2, FORMAT_YCRCB_420_SP = 3, FORMAT_YCBCR_420_SP = 4,
    FORMAT_JPEG = 5,
};

struct Item {
    uint32_t tag = 0, type = 0, count = 0;
    std::vector<uint8_t> data;

    int32_t i32(size_t i) const { int32_t v = 0; if ((i + 1) * 4 <= data.size()) memcpy(&v, &data[i * 4], 4); return v; }
    float f(size_t i) const { float v = 0; if ((i + 1) * 4 <= data.size()) memcpy(&v, &data[i * 4], 4); return v; }
    int64_t i64(size_t i) const { int64_t v = 0; if ((i + 1) * 8 <= data.size()) memcpy(&v, &data[i * 8], 8); return v; }
    uint8_t u8(size_t i) const { return i < data.size() ? data[i] : 0; }
};

class Meta {
public:
    std::vector<Item> items;

    void add(uint32_t tag, uint32_t type, const void *v, size_t count)
    {
        for (auto &it : items)
            if (it.tag == tag) {
                fill(it, type, v, count);
                return;
            }
        items.emplace_back();
        items.back().tag = tag;
        fill(items.back(), type, v, count);
    }
    void u8(uint32_t tag, const std::vector<uint8_t> &v) { add(tag, BYTE, v.data(), v.size()); }
    void i32(uint32_t tag, const std::vector<int32_t> &v) { add(tag, INT32, v.data(), v.size()); }
    void f32(uint32_t tag, const std::vector<float> &v) { add(tag, FLOAT, v.data(), v.size()); }
    void i64(uint32_t tag, const std::vector<int64_t> &v) { add(tag, INT64, v.data(), v.size()); }
    void rational(uint32_t tag, int32_t num, int32_t den) { int32_t r[2] = { num, den }; add(tag, RATIONAL, r, 1); }

    const Item *find(uint32_t tag) const
    {
        for (auto &it : items)
            if (it.tag == tag)
                return &it;
        return nullptr;
    }

    std::vector<uint8_t> toVec() const
    {
        std::vector<uint8_t> out;
        auto put = [&](uint32_t v) { out.insert(out.end(), reinterpret_cast<uint8_t *>(&v), reinterpret_cast<uint8_t *>(&v) + 4); };
        size_t dataBytes = 0;
        for (auto &it : items)
            dataBytes += (it.data.size() + 7) & ~size_t(7);
        put(uint32_t(items.size()));
        put(uint32_t(items.size() + 32));     /* item capacity */
        put(uint32_t(dataBytes + 4096));      /* data capacity */
        for (size_t i = 0; i < items.size(); i++) {
            put(uint32_t(i));
            put(items[i].tag);
            put(items[i].type);
            put(items[i].count);
            out.insert(out.end(), items[i].data.begin(), items[i].data.end());
        }
        return out;
    }

    bool fromVec(const std::vector<uint8_t> &v)
    {
        items.clear();
        size_t p = 0;
        auto get = [&](uint32_t &x) {
            if (p + 4 > v.size())
                return false;
            memcpy(&x, &v[p], 4);
            p += 4;
            return true;
        };
        uint32_t n, cap, dcap;
        if (!get(n) || !get(cap) || !get(dcap))
            return v.empty();
        for (uint32_t i = 0; i < n; i++) {
            Item it;
            uint32_t idx;
            if (!get(idx) || !get(it.tag) || !get(it.type) || !get(it.count))
                return false;
            size_t sz = type_size(it.type) * it.count;
            if (!type_size(it.type) || p + sz > v.size())
                return false;
            it.data.assign(v.begin() + long(p), v.begin() + long(p + sz));
            p += sz;
            items.push_back(std::move(it));
        }
        return true;
    }

private:
    static void fill(Item &it, uint32_t type, const void *v, size_t count)
    {
        it.type = type;
        it.count = uint32_t(count);
        const uint8_t *b = static_cast<const uint8_t *>(v);
        it.data.assign(b, b + type_size(type) * count);
    }
};

} // namespace ohmeta

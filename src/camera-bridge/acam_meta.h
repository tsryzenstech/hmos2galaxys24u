/*
 * acam_meta.h: Android's camera_metadata buffer (system/media/camera, camera_metadata.c) read, edited and
 * written again without libcamera_metadata, which is not a public library. Layout version 1:
 *
 *   header (48 bytes): size, version, flags, entry_count, entry_capacity, entries_start, data_count,
 *                      data_capacity, data_start, padding, vendor_id (u64)
 *   entries (16 bytes each, 4-aligned): tag, count, data (offset into the data area, or the value itself
 *                      when it fits in 4 bytes), type (u8), 3 reserved bytes
 *   data area (8-aligned), every value 8-aligned
 *
 * The HAL checks a buffer with validate_camera_metadata_structure(): sizes and offsets in range, data
 * aligned, and each entry's type the tag's own (entries copied from the HAL's own buffers keep theirs).
 *
 * License: Apache-2.0
 */
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace acam {

enum Type : uint8_t { BYTE = 0, INT32 = 1, FLOAT = 2, INT64 = 3, DOUBLE = 4, RATIONAL = 5 };

inline size_t type_size(uint8_t t)
{
    static const size_t s[] = { 1, 4, 4, 8, 8, 8 };
    return t < 6 ? s[t] : 0;
}

/* the tags this bridge reads or writes (CameraMetadataTag.aidl, metadata V2) */
enum Tag : uint32_t {
    CONTROL_AE_ANTIBANDING_MODE = 0x10000,
    CONTROL_AE_EXPOSURE_COMPENSATION = 0x10001,
    CONTROL_AE_LOCK = 0x10002,
    CONTROL_AE_MODE = 0x10003,
    CONTROL_AE_REGIONS = 0x10004,
    CONTROL_AE_TARGET_FPS_RANGE = 0x10005,
    CONTROL_AE_PRECAPTURE_TRIGGER = 0x10006,
    CONTROL_AF_MODE = 0x10007,
    CONTROL_AF_REGIONS = 0x10008,
    CONTROL_AF_TRIGGER = 0x10009,
    CONTROL_AWB_LOCK = 0x1000a,
    CONTROL_AWB_MODE = 0x1000b,
    CONTROL_CAPTURE_INTENT = 0x1000d,
    CONTROL_MODE = 0x1000f,
    CONTROL_VIDEO_STABILIZATION_MODE = 0x10011,
    CONTROL_AE_AVAILABLE_MODES = 0x10013,
    CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES = 0x10014,
    CONTROL_AE_COMPENSATION_RANGE = 0x10015,
    CONTROL_AE_COMPENSATION_STEP = 0x10016,
    CONTROL_AF_AVAILABLE_MODES = 0x10017,
    CONTROL_AWB_AVAILABLE_MODES = 0x1001b,
    CONTROL_AE_STATE = 0x1001f,
    CONTROL_AF_STATE = 0x10020,
    CONTROL_ZOOM_RATIO_RANGE = 0x1002e,
    CONTROL_ZOOM_RATIO = 0x1002f,
    FLASH_MODE = 0x40002,
    FLASH_INFO_AVAILABLE = 0x50000,
    JPEG_ORIENTATION = 0x70003,
    JPEG_QUALITY = 0x70004,
    JPEG_THUMBNAIL_SIZE = 0x70006,
    JPEG_AVAILABLE_THUMBNAIL_SIZES = 0x70007,
    JPEG_MAX_SIZE = 0x70008,
    LENS_FACING = 0x80005,
    LENS_INFO_AVAILABLE_APERTURES = 0x90000,
    LENS_INFO_AVAILABLE_FOCAL_LENGTHS = 0x90002,
    LENS_INFO_MINIMUM_FOCUS_DISTANCE = 0x90005,
    REQUEST_PIPELINE_MAX_DEPTH = 0xc000a,
    REQUEST_PARTIAL_RESULT_COUNT = 0xc000b,
    REQUEST_AVAILABLE_CAPABILITIES = 0xc000c,
    SCALER_CROP_REGION = 0xd0000,
    SCALER_AVAILABLE_MAX_DIGITAL_ZOOM = 0xd0004,
    SCALER_AVAILABLE_STREAM_CONFIGURATIONS = 0xd000a,
    SCALER_AVAILABLE_STREAM_CONFIGURATIONS_MAXIMUM_RESOLUTION = 0xd0014,
    SCALER_AVAILABLE_MIN_FRAME_DURATIONS = 0xd000b,
    SCALER_AVAILABLE_STALL_DURATIONS = 0xd000c,
    SENSOR_ORIENTATION = 0xe000e,
    SENSOR_TIMESTAMP = 0xe0010,
    SENSOR_INFO_ACTIVE_ARRAY_SIZE = 0xf0000,
    SENSOR_INFO_SENSITIVITY_RANGE = 0xf0001,
    SENSOR_INFO_EXPOSURE_TIME_RANGE = 0xf0003,
    SENSOR_INFO_PHYSICAL_SIZE = 0xf0005,
    SENSOR_INFO_PIXEL_ARRAY_SIZE = 0xf0006,
    STATISTICS_FACE_DETECT_MODE = 0x110000,
    INFO_SUPPORTED_HARDWARE_LEVEL = 0x150000,
    INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION = 0x150002,
    LOGICAL_MULTI_CAMERA_PHYSICAL_IDS = 0x1a0000,
};

struct Entry {
    uint32_t tag = 0;
    uint8_t type = 0;
    uint32_t count = 0;
    std::vector<uint8_t> data;

    int32_t i32(size_t i) const { int32_t v = 0; if ((i + 1) * 4 <= data.size()) memcpy(&v, &data[i * 4], 4); return v; }
    int64_t i64(size_t i) const { int64_t v = 0; if ((i + 1) * 8 <= data.size()) memcpy(&v, &data[i * 8], 8); return v; }
    float f(size_t i) const { float v = 0; if ((i + 1) * 4 <= data.size()) memcpy(&v, &data[i * 4], 4); return v; }
    uint8_t u8(size_t i) const { return i < data.size() ? data[i] : 0; }
};

class Meta {
public:
    std::vector<Entry> entries;
    uint64_t vendorId = ~0ull;

    bool parse(const void *buf, size_t len)
    {
        entries.clear();
        const uint8_t *b = static_cast<const uint8_t *>(buf);
        if (len < 48)
            return len == 0;
        uint32_t h[10];
        memcpy(h, b, sizeof(h));
        uint32_t size = h[0], entryCount = h[3], entriesStart = h[5], dataCount = h[6], dataStart = h[8];
        memcpy(&vendorId, b + 40, 8);
        if (size > len || entriesStart > size || uint64_t(entriesStart) + uint64_t(entryCount) * 16 > size ||
            uint64_t(dataStart) + dataCount > size)
            return false;
        for (uint32_t i = 0; i < entryCount; i++) {
            const uint8_t *e = b + entriesStart + i * 16;
            Entry x;
            memcpy(&x.tag, e, 4);
            memcpy(&x.count, e + 4, 4);
            x.type = e[12];
            size_t n = type_size(x.type) * x.count;
            if (!type_size(x.type))
                return false;
            if (n <= 4) {
                x.data.assign(e + 8, e + 8 + n);
            } else {
                uint32_t off;
                memcpy(&off, e + 8, 4);
                if (uint64_t(off) + n > dataCount)
                    return false;
                x.data.assign(b + dataStart + off, b + dataStart + off + n);
            }
            entries.push_back(std::move(x));
        }
        return true;
    }

    std::vector<uint8_t> serialize() const
    {
        auto align = [](size_t v, size_t a) { return (v + a - 1) & ~(a - 1); };
        size_t dataCount = 0;
        for (auto &e : entries) {
            size_t n = e.data.size();
            if (n > 4)
                dataCount = align(dataCount, 8) + align(n, 8);
        }
        size_t entriesStart = 48;
        size_t dataStart = align(entriesStart + entries.size() * 16, 8);
        size_t size = align(dataStart + dataCount, 8);
        std::vector<uint8_t> out(size, 0);
        uint32_t h[10] = { uint32_t(size), 1, 0, uint32_t(entries.size()), uint32_t(entries.size()),
                           uint32_t(entriesStart), uint32_t(dataCount), uint32_t(dataCount), uint32_t(dataStart), 0 };
        memcpy(out.data(), h, sizeof(h));
        memcpy(out.data() + 40, &vendorId, 8);
        size_t off = 0;
        for (size_t i = 0; i < entries.size(); i++) {
            const Entry &e = entries[i];
            uint8_t *p = out.data() + entriesStart + i * 16;
            memcpy(p, &e.tag, 4);
            memcpy(p + 4, &e.count, 4);
            p[12] = e.type;
            if (e.data.size() <= 4) {
                if (!e.data.empty())
                    memcpy(p + 8, e.data.data(), e.data.size());
            } else {
                off = align(off, 8);
                uint32_t o = uint32_t(off);
                memcpy(p + 8, &o, 4);
                memcpy(out.data() + dataStart + off, e.data.data(), e.data.size());
                off += align(e.data.size(), 8);
            }
        }
        return out;
    }

    const Entry *find(uint32_t tag) const
    {
        for (auto &e : entries)
            if (e.tag == tag)
                return &e;
        return nullptr;
    }

    void set(uint32_t tag, uint8_t type, const void *v, uint32_t count)
    {
        Entry *e = nullptr;
        for (auto &x : entries)
            if (x.tag == tag)
                e = &x;
        if (!e) {
            entries.push_back(Entry());
            e = &entries.back();
            e->tag = tag;
        }
        e->type = type;
        e->count = count;
        const uint8_t *p = static_cast<const uint8_t *>(v);
        e->data.assign(p, p + type_size(type) * count);
    }
    void setU8(uint32_t tag, uint8_t v) { set(tag, BYTE, &v, 1); }
    void setI32(uint32_t tag, std::initializer_list<int32_t> v) { std::vector<int32_t> x(v); set(tag, INT32, x.data(), uint32_t(x.size())); }
    void setF(uint32_t tag, float v) { set(tag, FLOAT, &v, 1); }
    void erase(uint32_t tag)
    {
        entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Entry &e) { return e.tag == tag; }),
                      entries.end());
    }
};

} // namespace acam

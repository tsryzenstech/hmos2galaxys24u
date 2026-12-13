/*
 * hmos-camera: the One UI side of HarmonyOS' cameras on the Galaxy S24 Ultra.
 *
 * One UI's cameraserver is of no use in a session (every client is checked against system_server's
 * permission service, which is stopped), so this program is a client of Samsung's camera provider HAL, as
 * cameraserver is (hal_camera.cpp). Started by hmos-host like hmos-audio; the HarmonyOS camera VDI
 * (src/camera) talks to it over a unix socket the guest sees as /dev/hmos/camera.sock (cam_proto.h).
 *
 *   hmos-camera --socket PATH                 the bridge
 *   hmos-camera list                          the provider's cameras (test)
 *   hmos-camera grab NAME W H SECONDS [JPEG]  a YUV stream (and one still when JPEG is given) (test)
 *
 * License: Apache-2.0
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <atomic>

#include "hal_camera.h"

namespace hmoscam {
void log_line(const char *fmt, ...)
{
    va_list ap;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%ld.%03ld] hmos-camera ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
int bridge_main(const char *sock);
} // namespace hmoscam

using namespace hmoscam;

static void describe(const std::string &name, const acam::Meta &m)
{
    auto e = m.find(acam::LENS_FACING);
    const char *facing[] = { "front", "back", "external" };
    int f = e ? e->u8(0) : -1;
    e = m.find(acam::SENSOR_ORIENTATION);
    int orient = e ? e->i32(0) : -1;
    float focal = 0;
    if ((e = m.find(acam::LENS_INFO_AVAILABLE_FOCAL_LENGTHS)))
        focal = e->f(0);
    printf("%s: %s, turned %d, focal %.2f mm", name.c_str(), f >= 0 && f < 3 ? facing[f] : "?", orient, focal);
    if ((e = m.find(acam::SENSOR_INFO_ACTIVE_ARRAY_SIZE)))
        printf(", active array %dx%d", e->i32(2), e->i32(3));
    if ((e = m.find(acam::INFO_SUPPORTED_HARDWARE_LEVEL)))
        printf(", level %d", e->u8(0));
    if ((e = m.find(acam::INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION)))
        printf(", buffer management %d", e->u8(0));
    if ((e = m.find(acam::LOGICAL_MULTI_CAMERA_PHYSICAL_IDS))) {
        printf(", physical:");
        std::string s;
        for (auto c : e->data) {
            if (c) {
                s += char(c);
            } else {
                printf(" %s", s.c_str());
                s.clear();
            }
        }
    }
    printf("\n  yuv:");
    if ((e = m.find(acam::SCALER_AVAILABLE_STREAM_CONFIGURATIONS)))
        for (uint32_t k = 0; k + 3 < e->count; k += 4)
            if (e->i32(k) == FMT_YCBCR_420_888 && e->i32(k + 3) == 0)
                printf(" %dx%d", e->i32(k + 1), e->i32(k + 2));
    printf("\n  jpeg:");
    if (e)
        for (uint32_t k = 0; k + 3 < e->count; k += 4)
            if (e->i32(k) == FMT_BLOB && e->i32(k + 3) == 0)
                printf(" %dx%d", e->i32(k + 1), e->i32(k + 2));
    printf("\n  fps:");
    if ((e = m.find(acam::CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)))
        for (uint32_t k = 0; k + 1 < e->count; k += 2)
            printf(" %d-%d", e->i32(k), e->i32(k + 1));
    if ((e = m.find(acam::CONTROL_ZOOM_RATIO_RANGE)))
        printf("\n  zoom %.2f-%.2f", e->f(0), e->f(1));
    if ((e = m.find(acam::FLASH_INFO_AVAILABLE)))
        printf(", flash %d", e->u8(0));
    if ((e = m.find(acam::JPEG_MAX_SIZE)))
        printf(", jpeg max %d bytes", e->i32(0));
    if ((e = m.find(acam::SCALER_AVAILABLE_STREAM_CONFIGURATIONS)))
        for (uint32_t k = 0; k + 3 < e->count; k += 4)
            if (e->i32(k) == FMT_BLOB && e->i32(k + 3) == 0) {
                printf(", jpeg buffer at %dx%d: %zu bytes", e->i32(k + 1), e->i32(k + 2),
                       jpeg_buffer_size(m, e->i32(k + 1), e->i32(k + 2)));
                break;
            }
    printf("\n");
}

static int do_list()
{
    std::vector<std::string> names;
    std::string err;
    if (!provider_list(names, err)) {
        fprintf(stderr, "%s\n", err.c_str());
        return 1;
    }
    printf("%zu cameras\n", names.size());
    for (auto &n : names) {
        acam::Meta m;
        if (!provider_characteristics(n, m, err)) {
            printf("%s: %s\n", n.c_str(), err.c_str());
            continue;
        }
        describe(n, m);
    }
    return 0;
}

static int do_grab(const char *name, int w, int h, int secs, const char *jpegSize)
{
    std::atomic<int> frames { 0 }, stills { 0 };
    int64_t firstTs = 0, lastTs = 0;
    HalCamera cam;
    auto onFrame = [&](const Frame &f) {
        if (f.format == FMT_BLOB) {
            FILE *o = fopen("/data/local/tmp/hmos-camera.jpg", "wb");
            if (o) {
                fwrite(f.data[0], 1, f.size, o);
                fclose(o);
            }
            printf("still: frame %u, %zu bytes JPEG -> /data/local/tmp/hmos-camera.jpg\n", f.frameNumber, f.size);
            stills++;
            return;
        }
        int n = ++frames;
        if (n == 1)
            firstTs = f.timestampNs;
        lastTs = f.timestampNs;
        if (n % 30 == 0) {
            long sum = 0, cnt = 0;
            for (int y = 0; y < f.height; y += 16)
                for (int x = 0; x < f.width; x += 16, cnt++)
                    sum += f.data[0][size_t(y) * f.rowStride[0] + x];
            printf("frame %d (#%u) %dx%d strides %d/%d/%d pixel strides %d/%d mean luma %ld\n", n, f.frameNumber,
                   f.width, f.height, f.rowStride[0], f.rowStride[1], f.rowStride[2], f.pixelStride[1],
                   f.pixelStride[2], cnt ? sum / cnt : 0);
            FILE *o = fopen("/data/local/tmp/hmos-camera.y", "wb");
            if (o) {
                for (int y = 0; y < f.height; y++)
                    fwrite(f.data[0] + size_t(y) * f.rowStride[0], 1, size_t(f.width), o);
                fclose(o);
            }
        }
    };
    auto onError = [&](int code, const std::string &what) { printf("camera error %d: %s\n", code, what.c_str()); };
    if (!cam.open(name, onFrame, onError)) {
        printf("open: %s\n", cam.lastError().c_str());
        return 1;
    }
    std::vector<StreamSpec> specs = { { 0, w, h, FMT_YCBCR_420_888 } };
    int jw = 0, jh = 0;
    if (jpegSize && sscanf(jpegSize, "%dx%d", &jw, &jh) == 2)
        specs.push_back({ 1, jw, jh, FMT_BLOB });
    if (!cam.configure(specs)) {
        printf("configure: %s\n", cam.lastError().c_str());
        return 1;
    }
    acam::Meta tweak;
    cam.startRepeating({ 0 }, false, tweak);
    if (jw) {
        sleep(2);
        acam::Meta st;
        st.setI32(acam::JPEG_ORIENTATION, { 0 });
        st.setU8(acam::JPEG_QUALITY, 95);
        cam.captureStill({ 0, 1 }, st);
        sleep(secs > 2 ? secs - 2 : 1);
    } else {
        sleep(secs);
    }
    cam.stopRepeating();
    cam.close();
    double fps = frames > 1 && lastTs > firstTs ? (frames - 1) * 1e9 / double(lastTs - firstTs) : 0;
    printf("frames %d, %.1f fps by the sensor's time, stills %d\n", frames.load(), fps, stills.load());
    return frames ? 0 : 2;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "--socket"))
        return bridge_main(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "list"))
        return do_list();
    if (argc >= 6 && !strcmp(argv[1], "grab"))
        return do_grab(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5]), argc > 6 ? argv[6] : nullptr);
    fprintf(stderr, "usage: hmos-camera --socket PATH | list | grab NAME W H SECONDS [JPEG_WxH]\n");
    return 2;
}

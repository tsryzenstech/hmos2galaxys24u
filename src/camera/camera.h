/*
 * camera.h: what the OpenHarmony camera VDI headers (vdi_base/interfaces/v1_0) take from vdi_base/common's
 * camera.h: its log macros. The real one pulls in the whole v4l2 pipeline's headers.
 *
 * License: Apache-2.0
 */
#pragma once
#include <cstdio>

void HmosCamLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define CAMERA_LOGE(fmt, ...) HmosCamLog("E " fmt, ##__VA_ARGS__)
#define CAMERA_LOGW(fmt, ...) HmosCamLog("W " fmt, ##__VA_ARGS__)
#define CAMERA_LOGI(fmt, ...) HmosCamLog("I " fmt, ##__VA_ARGS__)
#define CAMERA_LOGD(fmt, ...) do { } while (0)
#define CAMERA_LOGV(fmt, ...) do { } while (0)

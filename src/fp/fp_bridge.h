#pragma once
#include <stdint.h>

#define HMOS_FP_SOCK_PATH "/dev/hmos/fp.sock"
#define HMOS_FP_MAGIC     0x46503130u /* "FP10" */
#define HMOS_FP_MAX_IDS   16

enum hmos_fp_cmd {
	FP_CMD_PING      = 1,
	FP_CMD_ENROLL    = 2,
	FP_CMD_AUTH      = 3, /* arg = operationId */
	FP_CMD_CANCEL    = 4,
	FP_CMD_ENUMERATE = 5,
	FP_CMD_REMOVE    = 6, /* payload = int32_t ids[] */
	FP_CMD_UI_READY  = 7,
	FP_CMD_PTR_DOWN  = 8, /* param1 = x, param2 = y */
	FP_CMD_PTR_UP    = 9,
};

enum hmos_fp_msg_type {
	FP_MSG_REPLY           = 1,
	FP_MSG_ACQUIRED        = 2, /* param1 = acquiredInfo, param2 = vendorCode */
	FP_MSG_ERROR           = 3, /* param1 = error, param2 = vendorCode */
	FP_MSG_ENROLL_PROGRESS = 4, /* param1 = enrollmentId, param2 = remaining */
	FP_MSG_AUTH_OK         = 5, /* param1 = enrollmentId */
	FP_MSG_AUTH_FAIL       = 6,
	FP_MSG_LOCKOUT         = 7, /* arg = durationMs (-1 = permanent) */
	FP_MSG_LOCKOUT_CLEARED = 8,
	FP_MSG_ENUMERATED      = 9, /* payload = int32_t ids[] */
	FP_MSG_REMOVED         = 10,/* payload = int32_t ids[] */
	FP_MSG_CHALLENGE       = 11,/* arg = challenge */
};

struct hmos_fp_hdr {
	uint32_t magic;
	uint32_t type;
	uint32_t seq;
	int32_t  status;
	int32_t  param1;
	int32_t  param2;
	int64_t  arg;
	uint32_t len;
};

struct hmos_fp_sensor_info {
	int32_t sensorId;
	int32_t sensorType; /* 3 = ULTRASONIC, 2 = OPTICAL, 1 = CAPACITIVE */
	int32_t maxEnrollments;
	int32_t centerX;
	int32_t centerY;
	int32_t radius;
};

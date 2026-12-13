#pragma once
#include <stdint.h>

#define HMOS_NFC_SOCK_PATH "/dev/hmos/nfc.sock"
#define HMOS_NFC_MAGIC     0x4E464331u /* "NFC1" */

enum hmos_nfc_msg_type {
	NFC_MSG_REPLY = 1,
	NFC_MSG_EVENT = 2,
	NFC_MSG_DATA  = 3,
};

enum hmos_nfc_cmd {
	NFC_CMD_OPEN            = 1,
	NFC_CMD_CORE_INIT       = 2,
	NFC_CMD_PREDISC         = 3,
	NFC_CMD_WRITE           = 4,
	NFC_CMD_CONTROL_GRANTED = 5,
	NFC_CMD_POWER_CYCLE     = 6,
	NFC_CMD_CLOSE           = 7,
	NFC_CMD_GET_CONFIG      = 8,
	NFC_CMD_FACTORY_RESET   = 9,
	NFC_CMD_SHUTDOWN        = 10,
};

struct hmos_nfc_hdr {
	uint32_t magic;
	uint32_t type;   /* req: hmos_nfc_cmd; resp/async: hmos_nfc_msg_type */
	uint32_t seq;    /* req/reply seq; for EVENT: event enum value */
	int32_t  status; /* NfcStatus (0=OK, 1=FAILED, ...) */
	uint32_t len;    /* payload length following header */
};

#define HMOS_NFC_MAX_LIST 64
struct hmos_nfc_config {
	uint32_t isoDepExtApduLength;
	uint8_t  defaultOffHostRoute;
	uint8_t  defaultOffHostRouteFelica;
	uint8_t  defaultSysCodeRoute;
	uint8_t  defaultSysCodePwrState;
	uint8_t  defaultUnconfiguredRoute;
	uint8_t  esePipeId;
	uint8_t  simPipeId;
	uint8_t  pollBailOutMode;
	uint8_t  checkAlgorithm;
	uint8_t  defaultIsoDepRoute;
	uint8_t  vendorCfgSize;
	uint8_t  vendorCfg[9];
	uint8_t  hostWhitelistLen;
	uint8_t  offHostRouteUiccLen;
	uint8_t  offHostRouteEseLen;
	uint8_t  reserved;
	uint8_t  hostWhitelist[HMOS_NFC_MAX_LIST];
	uint8_t  offHostRouteUicc[HMOS_NFC_MAX_LIST];
	uint8_t  offHostRouteEse[HMOS_NFC_MAX_LIST];
};

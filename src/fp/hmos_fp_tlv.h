#ifndef HMOS_FP_TLV_H
#define HMOS_FP_TLV_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int HmosFpCryptoInit(uint8_t outPubKey[32]);
int HmosFpBuildResultTlv(int32_t resultCode, uint64_t scheduleId, uint64_t templateId,
			 int32_t remainAttempts, int32_t lockoutDuration,
			 uint32_t acl, uint8_t *outBuf, uint32_t *inOutLen);

#ifdef __cplusplus
}
#endif

#endif

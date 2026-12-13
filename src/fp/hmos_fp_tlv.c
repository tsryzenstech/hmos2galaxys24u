/*
 * Ed25519 key management and Attribute TLV signing matching OpenHarmony user_auth.
 */

#include "hmos_fp_tlv.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

#include "adaptor_algorithm.h"
#include "adaptor_log.h"
#include "attribute.h"
#include "buffer.h"
#include "defines.h"

#define FP_KEY_PATH "/data/vendor/fingerprint_dump/hmos_fp_ed25519.key"
#define ED25519_RAW_LEN 32

static pthread_mutex_t g_key_mu = PTHREAD_MUTEX_INITIALIZER;
static KeyPair *g_keyPair = NULL;

static int load_or_create_key_locked(void)
{
	if (IsEd25519KeyPairValid(g_keyPair))
		return 0;

	uint8_t raw[64];
	int fd = open(FP_KEY_PATH, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		ssize_t r = read(fd, raw, sizeof(raw));
		close(fd);
		if (r == (ssize_t)sizeof(raw)) {
			KeyPair *kp = malloc(sizeof(KeyPair));
			if (kp) {
				kp->pubKey = CreateBufferByData(raw, ED25519_RAW_LEN);
				kp->priKey = CreateBufferByData(raw + ED25519_RAW_LEN, ED25519_RAW_LEN);
				if (IsEd25519KeyPairValid(kp)) {
					g_keyPair = kp;
					memset(raw, 0, sizeof(raw));
					return 0;
				}
				DestroyKeyPair(kp);
			}
		}
		memset(raw, 0, sizeof(raw));
	}

	DestroyKeyPair(g_keyPair);
	g_keyPair = GenerateEd25519KeyPair();
	if (!IsEd25519KeyPairValid(g_keyPair))
		return -1;

	if (g_keyPair->pubKey->contentSize == ED25519_RAW_LEN &&
	    g_keyPair->priKey->contentSize == ED25519_RAW_LEN) {
		memcpy(raw, g_keyPair->pubKey->buf, ED25519_RAW_LEN);
		memcpy(raw + ED25519_RAW_LEN, g_keyPair->priKey->buf, ED25519_RAW_LEN);
		int wfd = open(FP_KEY_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
		if (wfd >= 0) {
			(void)write(wfd, raw, sizeof(raw));
			close(wfd);
		}
		memset(raw, 0, sizeof(raw));
	}
	return 0;
}

int HmosFpCryptoInit(uint8_t outPubKey[32])
{
	pthread_mutex_lock(&g_key_mu);
	int rc = load_or_create_key_locked();
	if (rc == 0) {
		uint32_t len = 32;
		if (GetBufferData(g_keyPair->pubKey, outPubKey, &len) != RESULT_SUCCESS)
			rc = -1;
	}
	pthread_mutex_unlock(&g_key_mu);
	return rc;
}

int HmosFpBuildResultTlv(int32_t resultCode, uint64_t scheduleId, uint64_t templateId,
			 int32_t remainAttempts, int32_t lockoutDuration,
			 uint32_t acl, uint8_t *outBuf, uint32_t *inOutLen)
{
	if (!outBuf || !inOutLen || *inOutLen < 256)
		return -1;

	pthread_mutex_lock(&g_key_mu);
	if (load_or_create_key_locked() != 0) {
		pthread_mutex_unlock(&g_key_mu);
		return -1;
	}

	Attribute *data = CreateEmptyAttribute();
	Attribute *dataAndSign = CreateEmptyAttribute();
	Attribute *root = CreateEmptyAttribute();
	Buffer *sign = NULL;
	uint8_t *tmp = malloc(*inOutLen);
	int rc = -1;

	if (!data || !dataAndSign || !root || !tmp)
		goto out;

	if (SetAttributeInt32(data, ATTR_RESULT_CODE, resultCode) != RESULT_SUCCESS ||
	    SetAttributeUint64(data, ATTR_TEMPLATE_ID, templateId) != RESULT_SUCCESS ||
	    SetAttributeUint64(data, ATTR_SCHEDULE_ID, scheduleId) != RESULT_SUCCESS ||
	    SetAttributeUint64(data, ATTR_PIN_SUB_TYPE, 0) != RESULT_SUCCESS ||
	    SetAttributeInt32(data, ATTR_REMAIN_ATTEMPTS, remainAttempts) != RESULT_SUCCESS ||
	    SetAttributeInt32(data, ATTR_LOCKOUT_DURATION, lockoutDuration) != RESULT_SUCCESS ||
	    SetAttributeUint32(data, ATTR_ACL, acl) != RESULT_SUCCESS)
		goto out;

	Uint8Array dataSer = { .data = tmp, .len = *inOutLen };
	if (GetAttributeSerializedMsg(data, &dataSer) != RESULT_SUCCESS)
		goto out;

	Buffer dataBuf = GetTmpBuffer(dataSer.data, dataSer.len, dataSer.len);
	if (Ed25519Sign(g_keyPair, &dataBuf, &sign) != RESULT_SUCCESS || !IsBufferValid(sign))
		goto out;

	Uint8Array signArr = { .data = sign->buf, .len = sign->contentSize };
	if (SetAttributeUint8Array(dataAndSign, ATTR_DATA, dataSer) != RESULT_SUCCESS ||
	    SetAttributeUint8Array(dataAndSign, ATTR_SIGNATURE, signArr) != RESULT_SUCCESS)
		goto out;

	Uint8Array midSer = { .data = tmp, .len = *inOutLen };
	if (GetAttributeSerializedMsg(dataAndSign, &midSer) != RESULT_SUCCESS)
		goto out;

	if (SetAttributeUint8Array(root, ATTR_ROOT, midSer) != RESULT_SUCCESS)
		goto out;

	Uint8Array finalSer = { .data = outBuf, .len = *inOutLen };
	if (GetAttributeSerializedMsg(root, &finalSer) != RESULT_SUCCESS)
		goto out;

	*inOutLen = finalSer.len;
	rc = 0;

out:
	free(tmp);
	DestroyBuffer(sign);
	FreeAttribute(&root);
	FreeAttribute(&dataAndSign);
	FreeAttribute(&data);
	pthread_mutex_unlock(&g_key_mu);
	return rc;
}

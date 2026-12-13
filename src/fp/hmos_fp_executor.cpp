/*
 * HarmonyOS FingerprintAuth IAllInOneExecutor over /dev/hmos/fp.sock.
 */

#include "hmos_fp_executor.h"
#include "hmos_fp_tlv.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <hdf_base.h>
#include <hdf_log.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "hmos_fp"
#ifdef LOG_DOMAIN
#undef LOG_DOMAIN
#endif
#define LOG_DOMAIN 0xD002421

namespace OHOS {
namespace HDI {
namespace FingerprintAuth {
namespace V2_0 {

namespace {

constexpr uint16_t HMOS_SENSOR_ID = 1;
constexpr uint32_t HMOS_EXECUTOR_MATCHER = 0;
constexpr uint32_t HMOS_CAPABILITY_LEVEL = 3;

/* UserAuth framework result codes */
enum FwkResult : int32_t {
	FWK_SUCCESS = 0,
	FWK_FAIL = 1,
	FWK_GENERAL_ERROR = 2,
	FWK_CANCELED = 3,
	FWK_TIMEOUT = 4,
	FWK_BUSY = 5,
	FWK_INVALID_PARAMETERS = 6,
	FWK_LOCKED = 7,
};

bool ReadExact(int fd, void *buf, size_t n)
{
	uint8_t *p = static_cast<uint8_t *>(buf);
	while (n > 0) {
		ssize_t r = read(fd, p, n);
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			return false;
		}
		p += r;
		n -= static_cast<size_t>(r);
	}
	return true;
}

bool WriteExact(int fd, const void *buf, size_t n)
{
	const uint8_t *p = static_cast<const uint8_t *>(buf);
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w <= 0) {
			if (w < 0 && errno == EINTR)
				continue;
			return false;
		}
		p += w;
		n -= static_cast<size_t>(w);
	}
	return true;
}

int32_t MapAcquiredToTip(int32_t info)
{
	switch (info) {
	case 1: return FINGERPRINT_AUTH_TIP_GOOD;         /* GOOD */
	case 2: return FINGERPRINT_AUTH_TIP_PARTIAL;      /* PARTIAL */
	case 3: return FINGERPRINT_AUTH_TIP_INSUFFICIENT; /* INSUFFICIENT */
	case 4: return FINGERPRINT_AUTH_TIP_DIRTY;        /* SENSOR_DIRTY */
	case 5: return FINGERPRINT_AUTH_TIP_TOO_SLOW;     /* TOO_SLOW */
	case 6: return FINGERPRINT_AUTH_TIP_TOO_FAST;     /* TOO_FAST */
	default: return FINGERPRINT_AUTH_TIP_GOOD;
	}
}

int32_t MapErrorToFwk(int32_t err)
{
	switch (err) {
	case 3: return FWK_TIMEOUT;
	case 5: return FWK_CANCELED;
	case 7: return FWK_LOCKED;
	default: return FWK_GENERAL_ERROR;
	}
}

std::vector<uint8_t> BuildSignedTlv(int32_t fwkResult, uint64_t scheduleId,
				    uint64_t templateId, int32_t remainAttempts, int32_t lockoutSec)
{
	std::vector<uint8_t> buf(1024);
	uint32_t len = static_cast<uint32_t>(buf.size());
	if (HmosFpBuildResultTlv(fwkResult, scheduleId, templateId, remainAttempts, lockoutSec,
				 HMOS_CAPABILITY_LEVEL, buf.data(), &len) != 0) {
		return {};
	}
	buf.resize(len);
	return buf;
}

} // namespace

HmosFpExecutor::HmosFpExecutor()
{
	std::vector<uint8_t> pub(32, 0);
	(void)HmosFpCryptoInit(pub.data());
	executorInfo_ = {
		.sensorId = HMOS_SENSOR_ID,
		.executorMatcher = HMOS_EXECUTOR_MATCHER,
		.executorRole = ExecutorRole::ALL_IN_ONE,
		.authType = AuthType::FINGERPRINT,
		.esl = ExecutorSecureLevel::ESL2,
		.maxTemplateAcl = HMOS_CAPABILITY_LEVEL,
		.publicKey = std::move(pub),
		.extraInfo = {},
	};
	sensorInfo_.sensorId = 0;
	sensorInfo_.sensorType = 3;
	sensorInfo_.maxEnrollments = 4;
	sensorInfo_.centerX = 500;
	sensorInfo_.centerY = 815;
	sensorInfo_.radius = 90;
}

HmosFpExecutor::~HmosFpExecutor()
{
	std::lock_guard<std::mutex> lk(sockMu_);
	DisconnectLocked();
}

void *HmosFpExecutor::ReaderEntry(void *arg)
{
	static_cast<HmosFpExecutor *>(arg)->ReaderLoop();
	return nullptr;
}

void HmosFpExecutor::EmitTip(int32_t tip, const std::string &json)
{
	sptr<IExecutorCallback> cb;
	{
		std::lock_guard<std::mutex> lk(opMu_);
		if (activeOp_ == OP_NONE)
			return;
		cb = activeCb_;
	}
	if (cb != nullptr) {
		std::vector<uint8_t> extra(json.begin(), json.end());
		cb->OnTip(tip, extra);
	}
}

void HmosFpExecutor::FinishActiveOp(int32_t fwkResult, uint64_t templateId,
				    int32_t remainAttempts, int32_t lockoutSec)
{
	uint64_t sid = 0;
	sptr<IExecutorCallback> cb;
	{
		std::lock_guard<std::mutex> lk(opMu_);
		if (activeOp_ == OP_NONE)
			return;
		sid = activeScheduleId_;
		cb = activeCb_;
		activeOp_ = OP_NONE;
		activeCb_ = nullptr;
	}
	if (cb != nullptr) {
		auto tlv = BuildSignedTlv(fwkResult, sid, templateId, remainAttempts, lockoutSec);
		cb->OnResult(fwkResult, tlv);
	}
}

void HmosFpExecutor::ReaderLoop()
{
	for (;;) {
		int fd;
		{
			std::lock_guard<std::mutex> lk(sockMu_);
			fd = fd_;
		}
		if (fd < 0)
			break;
		struct hmos_fp_hdr h {};
		if (!ReadExact(fd, &h, sizeof(h)) || h.magic != HMOS_FP_MAGIC || h.len > (64 * 1024))
			break;
		std::vector<uint8_t> payload(h.len);
		if (h.len > 0 && !ReadExact(fd, payload.data(), h.len))
			break;

		switch (h.type) {
		case FP_MSG_REPLY: {
			std::lock_guard<std::mutex> lk(replyMu_);
			replySeq_ = h.seq;
			replyStatus_ = h.status;
			replyPayload_ = std::move(payload);
			hasReply_ = true;
			replyCv_.notify_all();
			break;
		}
		case FP_MSG_ACQUIRED:
			EmitTip(MapAcquiredToTip(h.param1), {});
			break;
		case FP_MSG_ENROLL_PROGRESS: {
			lastRemaining_ = h.param2;
			if (h.param2 == 0 && h.param1 > 0) {
				uint64_t tid = static_cast<uint64_t>(static_cast<uint32_t>(h.param1));
				FinishActiveOp(FWK_SUCCESS, tid, 5, 0);
			} else {
				char jb[64];
				snprintf(jb, sizeof(jb), "{\"remaining\":%d}", h.param2);
				EmitTip(FINGERPRINT_AUTH_TIP_GOOD, jb);
			}
			break;
		}
		case FP_MSG_AUTH_OK: {
			uint64_t tid = static_cast<uint64_t>(static_cast<uint32_t>(h.param1));
			bool match = false;
			{
				std::lock_guard<std::mutex> lk(opMu_);
				if (allowedTemplates_.empty()) {
					match = (tid != 0);
				} else {
					match = std::find(allowedTemplates_.begin(),
							  allowedTemplates_.end(), tid) != allowedTemplates_.end();
				}
			}
			if (match) {
				FinishActiveOp(FWK_SUCCESS, tid, 5, 0);
			} else {
				HDF_LOGW("matched android finger id=%{public}llu not in HarmonyOS template list",
					 static_cast<unsigned long long>(tid));
				EmitTip(FINGERPRINT_AUTH_TIP_SINGLE_AUTH_RESULT,
					"{\"authResult\":1,\"authRemainAttempts\":3,\"lockoutDuration\":0}");
			}
			break;
		}
		case FP_MSG_AUTH_FAIL: {
			bool endFail = false;
			{
				std::lock_guard<std::mutex> lk(opMu_);
				endFail = endAfterFirstFail_;
			}
			if (endFail) {
				FinishActiveOp(FWK_FAIL, 0, 4, 0);
			} else {
				EmitTip(FINGERPRINT_AUTH_TIP_SINGLE_AUTH_RESULT,
					"{\"authResult\":1,\"authRemainAttempts\":3,\"lockoutDuration\":0}");
			}
			break;
		}
		case FP_MSG_LOCKOUT: {
			int32_t sec = (h.arg > 0) ? static_cast<int32_t>(h.arg / 1000) : 86400;
			FinishActiveOp(FWK_LOCKED, 0, 0, sec > 0 ? sec : 30);
			break;
		}
		case FP_MSG_ERROR:
			FinishActiveOp(MapErrorToFwk(h.param1), 0, 5, 0);
			break;
		default:
			break;
		}
	}

	{
		std::lock_guard<std::mutex> lk(replyMu_);
		replyStatus_ = -1;
		replyPayload_.clear();
		hasReply_ = true;
		replyCv_.notify_all();
	}
	FinishActiveOp(FWK_GENERAL_ERROR, 0, 5, 0);
}

void HmosFpExecutor::DisconnectLocked()
{
	int fd = fd_;
	fd_ = -1;
	if (fd >= 0) {
		shutdown(fd, SHUT_RDWR);
		close(fd);
	}
	if (readerRunning_) {
		pthread_t t = readerThr_;
		readerRunning_ = false;
		sockMu_.unlock();
		pthread_join(t, nullptr);
		sockMu_.lock();
	}
}

bool HmosFpExecutor::EnsureConnectedLocked()
{
	if (fd_ >= 0)
		return true;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return false;
	struct sockaddr_un a {};
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", HMOS_FP_SOCK_PATH);
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) != 0) {
		HDF_LOGE("connect(%s): %{public}s", HMOS_FP_SOCK_PATH, strerror(errno));
		close(fd);
		return false;
	}
	fd_ = fd;
	if (pthread_create(&readerThr_, nullptr, ReaderEntry, this) != 0) {
		close(fd);
		fd_ = -1;
		return false;
	}
	readerRunning_ = true;
	return true;
}

int32_t HmosFpExecutor::Transact(uint32_t cmd, int32_t p1, int32_t p2, int64_t arg,
				 const void *payload, uint32_t len, std::vector<uint8_t> *replyOut)
{
	std::unique_lock<std::mutex> lk(sockMu_);
	if (!EnsureConnectedLocked())
		return HDF_FAILURE;
	uint32_t seq = nextSeq_++;
	{
		std::lock_guard<std::mutex> rlk(replyMu_);
		hasReply_ = false;
		replyPayload_.clear();
	}
	struct hmos_fp_hdr h = {
		.magic = HMOS_FP_MAGIC,
		.type = cmd,
		.seq = seq,
		.status = 0,
		.param1 = p1,
		.param2 = p2,
		.arg = arg,
		.len = len,
	};
	bool ok = WriteExact(fd_, &h, sizeof(h)) && (len == 0 || WriteExact(fd_, payload, len));
	if (!ok) {
		DisconnectLocked();
		return HDF_FAILURE;
	}
	lk.unlock();

	std::unique_lock<std::mutex> rlk(replyMu_);
	replyCv_.wait(rlk, [&] { return hasReply_; });
	if (replySeq_ != seq || replyStatus_ != 0)
		return HDF_FAILURE;
	if (replyOut)
		*replyOut = std::move(replyPayload_);
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::GetExecutorInfo(ExecutorInfo &executorInfo)
{
	std::vector<uint8_t> raw;
	if (Transact(FP_CMD_PING, 0, 0, 0, nullptr, 0, &raw) == HDF_SUCCESS &&
	    raw.size() >= sizeof(sensorInfo_)) {
		memcpy(&sensorInfo_, raw.data(), sizeof(sensorInfo_));
	}
	executorInfo = executorInfo_;
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::OnRegisterFinish(const std::vector<uint64_t> &templateIdList,
					 const std::vector<uint8_t> &frameworkPublicKey,
					 const std::vector<uint8_t> &extraInfo)
{
	(void)templateIdList;
	(void)frameworkPublicKey;
	(void)extraInfo;
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::Enroll(uint64_t scheduleId, const std::vector<uint8_t> &extraInfo,
			       const sptr<IExecutorCallback> &callbackObj)
{
	(void)extraInfo;
	if (callbackObj == nullptr)
		return HDF_ERR_INVALID_PARAM;
	{
		std::lock_guard<std::mutex> lk(opMu_);
		activeOp_ = OP_ENROLL;
		activeScheduleId_ = scheduleId;
		activeCb_ = callbackObj;
		lastRemaining_ = 100;
	}
	if (Transact(FP_CMD_ENROLL, 0, 0, 0, nullptr, 0) != HDF_SUCCESS) {
		FinishActiveOp(FWK_GENERAL_ERROR, 0, 5, 0);
		return HDF_SUCCESS;
	}
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::Authenticate(uint64_t scheduleId, const std::vector<uint64_t> &templateIdList,
				     bool endAfterFirstFail, const std::vector<uint8_t> &extraInfo,
				     const sptr<IExecutorCallback> &callbackObj)
{
	(void)extraInfo;
	if (callbackObj == nullptr)
		return HDF_ERR_INVALID_PARAM;
	{
		std::lock_guard<std::mutex> lk(opMu_);
		activeOp_ = OP_AUTH;
		activeScheduleId_ = scheduleId;
		endAfterFirstFail_ = endAfterFirstFail;
		allowedTemplates_ = templateIdList;
		activeCb_ = callbackObj;
	}
	if (Transact(FP_CMD_AUTH, 0, 0, static_cast<int64_t>(scheduleId), nullptr, 0) != HDF_SUCCESS) {
		FinishActiveOp(FWK_GENERAL_ERROR, 0, 5, 0);
		return HDF_SUCCESS;
	}
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::Identify(uint64_t scheduleId, const std::vector<uint8_t> &extraInfo,
				 const sptr<IExecutorCallback> &callbackObj)
{
	(void)scheduleId;
	(void)extraInfo;
	if (callbackObj != nullptr) {
		auto tlv = BuildSignedTlv(FWK_GENERAL_ERROR, scheduleId, 0, 5, 0);
		callbackObj->OnResult(FWK_GENERAL_ERROR, tlv);
	}
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::Cancel(uint64_t scheduleId)
{
	bool isCurrent = false;
	{
		std::lock_guard<std::mutex> lk(opMu_);
		isCurrent = (activeOp_ != OP_NONE && activeScheduleId_ == scheduleId);
	}
	if (isCurrent) {
		(void)Transact(FP_CMD_CANCEL, 0, 0, 0, nullptr, 0);
		FinishActiveOp(FWK_CANCELED, 0, 5, 0);
	}
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::Delete(const std::vector<uint64_t> &templateIdList)
{
	if (templateIdList.empty())
		return HDF_SUCCESS;
	std::vector<int32_t> ids;
	ids.reserve(templateIdList.size());
	for (uint64_t tid : templateIdList)
		ids.push_back(static_cast<int32_t>(tid));
	(void)Transact(FP_CMD_REMOVE, 0, 0, 0, ids.data(),
		       static_cast<uint32_t>(ids.size() * sizeof(int32_t)));
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::SendCommand(int32_t commandId, const std::vector<uint8_t> &extraInfo,
				    const sptr<IExecutorCallback> &callbackObj)
{
	(void)commandId;
	(void)extraInfo;
	if (callbackObj != nullptr) {
		auto tlv = BuildSignedTlv(FWK_SUCCESS, 0, 0, 5, 0);
		callbackObj->OnResult(FWK_SUCCESS, tlv);
	}
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::GetProperty(const std::vector<uint64_t> &templateIdList,
				    const std::vector<int32_t> &propertyTypes, Property &property)
{
	(void)templateIdList;
	(void)propertyTypes;
	std::vector<uint8_t> raw;
	if (Transact(FP_CMD_PING, 0, 0, 0, nullptr, 0, &raw) == HDF_SUCCESS &&
	    raw.size() >= sizeof(sensorInfo_)) {
		memcpy(&sensorInfo_, raw.data(), sizeof(sensorInfo_));
	}
	property.authSubType = 0;
	property.lockoutDuration = 0;
	property.remainAttempts = 5;
	char prog[48], sinfo[320];
	snprintf(prog, sizeof(prog), "{\"remaining\":%d}", lastRemaining_);
	/* Huawei Settings requires sensorType="UNDER_SCREEN_SENSOR" (as returned by libfingerprint_algo.z.so)
	 * along with udSensor* keys for the ultrasonic under-display sensor UI. */
	snprintf(sinfo, sizeof(sinfo),
		 "{\"sensorType\":\"UNDER_SCREEN_SENSOR\","
		 "\"udSensorCenterXInThousandth\":%d,\"udSensorCenterYInThousandth\":%d,\"udSensorRadiusInPx\":%d,"
		 "\"centerX\":%d,\"centerY\":%d,\"radius\":%d}",
		 sensorInfo_.centerX, sensorInfo_.centerY, sensorInfo_.radius,
		 sensorInfo_.centerX, sensorInfo_.centerY, sensorInfo_.radius);
	property.enrollmentProgress = prog;
	property.sensorInfo = sinfo;
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::SetCachedTemplates(const std::vector<uint64_t> &templateIdList)
{
	(void)templateIdList;
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::RegisterSaCommandCallback(const sptr<ISaCommandCallback> &callbackObj)
{
	std::lock_guard<std::mutex> lk(opMu_);
	saCb_ = callbackObj;
	return HDF_SUCCESS;
}

int32_t HmosFpExecutor::SendMessage(uint64_t scheduleId, int32_t srcRole, const std::vector<uint8_t> &msg)
{
	(void)scheduleId;
	(void)srcRole;
	(void)msg;
	return HDF_SUCCESS;
}

} // namespace V2_0
} // namespace FingerprintAuth
} // namespace HDI
} // namespace OHOS

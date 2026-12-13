#ifndef HMOS_FP_EXECUTOR_H
#define HMOS_FP_EXECUTOR_H

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <pthread.h>
#include <vector>

#include "v2_0/iall_in_one_executor.h"
#include "fp_bridge.h"

namespace OHOS {
namespace HDI {
namespace FingerprintAuth {
namespace V2_0 {

class HmosFpExecutor : public IAllInOneExecutor {
public:
	HmosFpExecutor();
	~HmosFpExecutor() override;

	int32_t GetExecutorInfo(ExecutorInfo &executorInfo) override;
	int32_t OnRegisterFinish(const std::vector<uint64_t> &templateIdList,
				 const std::vector<uint8_t> &frameworkPublicKey,
				 const std::vector<uint8_t> &extraInfo) override;
	int32_t Cancel(uint64_t scheduleId) override;
	int32_t SendMessage(uint64_t scheduleId, int32_t srcRole, const std::vector<uint8_t> &msg) override;
	int32_t Enroll(uint64_t scheduleId, const std::vector<uint8_t> &extraInfo,
		       const sptr<IExecutorCallback> &callbackObj) override;
	int32_t Authenticate(uint64_t scheduleId, const std::vector<uint64_t> &templateIdList,
			     bool endAfterFirstFail, const std::vector<uint8_t> &extraInfo,
			     const sptr<IExecutorCallback> &callbackObj) override;
	int32_t Identify(uint64_t scheduleId, const std::vector<uint8_t> &extraInfo,
			 const sptr<IExecutorCallback> &callbackObj) override;
	int32_t Delete(const std::vector<uint64_t> &templateIdList) override;
	int32_t SendCommand(int32_t commandId, const std::vector<uint8_t> &extraInfo,
			    const sptr<IExecutorCallback> &callbackObj) override;
	int32_t GetProperty(const std::vector<uint64_t> &templateIdList,
			    const std::vector<int32_t> &propertyTypes, Property &property) override;
	int32_t SetCachedTemplates(const std::vector<uint64_t> &templateIdList) override;
	int32_t RegisterSaCommandCallback(const sptr<ISaCommandCallback> &callbackObj) override;

private:
	enum ActiveOp { OP_NONE = 0, OP_ENROLL = 1, OP_AUTH = 2 };

	bool EnsureConnectedLocked();
	void DisconnectLocked();
	void ReaderLoop();
	static void *ReaderEntry(void *arg);
	int32_t Transact(uint32_t cmd, int32_t p1, int32_t p2, int64_t arg,
			 const void *payload, uint32_t len, std::vector<uint8_t> *replyOut = nullptr);
	void FinishActiveOp(int32_t fwkResult, uint64_t templateId,
			    int32_t remainAttempts, int32_t lockoutSec);
	void EmitTip(int32_t tip, const std::string &json);

	ExecutorInfo executorInfo_{};
	struct hmos_fp_sensor_info sensorInfo_{};

	std::mutex sockMu_;
	int fd_ = -1;
	pthread_t readerThr_{};
	bool readerRunning_ = false;
	uint32_t nextSeq_ = 1;

	std::mutex replyMu_;
	std::condition_variable replyCv_;
	bool hasReply_ = false;
	uint32_t replySeq_ = 0;
	int32_t replyStatus_ = -1;
	std::vector<uint8_t> replyPayload_;

	std::mutex opMu_;
	ActiveOp activeOp_ = OP_NONE;
	uint64_t activeScheduleId_ = 0;
	bool endAfterFirstFail_ = false;
	std::vector<uint64_t> allowedTemplates_;
	sptr<IExecutorCallback> activeCb_;
	sptr<ISaCommandCallback> saCb_;
	int32_t lastRemaining_ = 0;
};

} // namespace V2_0
} // namespace FingerprintAuth
} // namespace HDI
} // namespace OHOS

#endif

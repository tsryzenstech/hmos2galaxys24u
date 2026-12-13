#ifndef HMOS_NFC_IMPL_H
#define HMOS_NFC_IMPL_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <pthread.h>
#include <vector>

#include "iremote_object.h"
#include "v1_1/infc_interface.h"

namespace OHOS {
namespace HDI {
namespace Nfc {
namespace V1_1 {

class HmosNfcImpl : public INfcInterface {
public:
	HmosNfcImpl();
	~HmosNfcImpl() override;

	int32_t Open(const sptr<V1_0::INfcCallback> &callbackObj, V1_0::NfcStatus &status) override;
	int32_t CoreInitialized(const std::vector<uint8_t> &data, V1_0::NfcStatus &status) override;
	int32_t Prediscover(V1_0::NfcStatus &status) override;
	int32_t Write(const std::vector<uint8_t> &data, V1_0::NfcStatus &status) override;
	int32_t ControlGranted(V1_0::NfcStatus &status) override;
	int32_t PowerCycle(V1_0::NfcStatus &status) override;
	int32_t Close(V1_0::NfcStatus &status) override;
	int32_t Ioctl(V1_0::NfcCommand cmd, const std::vector<uint8_t> &data, V1_0::NfcStatus &status) override;
	int32_t IoctlWithResponse(V1_0::NfcCommand cmd, const std::vector<uint8_t> &data,
				  std::vector<uint8_t> &response, V1_0::NfcStatus &status) override;
	int32_t GetVendorConfig(NfcVendorConfig &config, V1_0::NfcStatus &status) override;
	int32_t DoFactoryReset(V1_0::NfcStatus &status) override;
	int32_t Shutdown(V1_0::NfcStatus &status) override;

	void OnClientDied();

private:
	bool EnsureConnectedLocked();
	void DisconnectLocked();
	void ReaderLoop();
	static void *ReaderEntry(void *arg);
	int32_t Transact(uint32_t cmd, const void *payload, uint32_t len,
			 V1_0::NfcStatus &status, std::vector<uint8_t> *replyOut = nullptr);

	std::mutex sockMu_;
	int fd_ = -1;
	pthread_t readerThr_{};
	bool readerRunning_ = false;
	uint32_t nextSeq_ = 1;

	std::mutex replyMu_;
	std::condition_variable replyCv_;
	bool hasReply_ = false;
	uint32_t replySeq_ = 0;
	int32_t replyStatus_ = 1;
	std::vector<uint8_t> replyPayload_;

	std::mutex cbMu_;
	sptr<V1_0::INfcCallback> callback_;
	sptr<IRemoteObject::DeathRecipient> deathRecipient_;
};

} // namespace V1_1
} // namespace Nfc
} // namespace HDI
} // namespace OHOS

#endif

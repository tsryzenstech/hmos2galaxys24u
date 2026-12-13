/*
 * HarmonyOS NFC HDI service (libnfc_interface_service_1.1.z.so replacement).
 * Connects to host hmos-nfc daemon over /dev/hmos/nfc.sock.
 */

#include "hmos_nfc_impl.h"
#include "nfc_bridge.h"

#include <cerrno>
#include <cstring>
#include <hdf_base.h>
#include <hdf_log.h>
#include <iproxy_broker.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "hmos_nfc"
#ifdef LOG_DOMAIN
#undef LOG_DOMAIN
#endif
#define LOG_DOMAIN 0xD000306

namespace OHOS {
namespace HDI {
namespace Nfc {
namespace V1_1 {

namespace {

class NfcDeathRecipient : public IRemoteObject::DeathRecipient {
public:
	explicit NfcDeathRecipient(HmosNfcImpl *owner) : owner_(owner) {}
	void OnRemoteDied(const wptr<IRemoteObject> &object) override
	{
		(void)object;
		if (owner_)
			owner_->OnClientDied();
	}
private:
	HmosNfcImpl *owner_;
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

V1_0::NfcStatus ToNfcStatus(int32_t s)
{
	switch (s) {
	case 0: return V1_0::OK;
	case 1: return V1_0::FAILED;
	case 2: return V1_0::ERR_TRANSPORT;
	case 3: return V1_0::ERR_CMD_TIMEOUT;
	case 4: return V1_0::REFUSED;
	default: return V1_0::FAILED;
	}
}

} // namespace

HmosNfcImpl::HmosNfcImpl()
{
	deathRecipient_ = new NfcDeathRecipient(this);
}

HmosNfcImpl::~HmosNfcImpl()
{
	{
		std::lock_guard<std::mutex> lk(cbMu_);
		if (callback_ != nullptr && deathRecipient_ != nullptr) {
			sptr<IRemoteObject> rem = OHOS::HDI::hdi_objcast<V1_0::INfcCallback>(callback_);
			if (rem != nullptr)
				rem->RemoveDeathRecipient(deathRecipient_);
		}
		callback_ = nullptr;
	}
	std::lock_guard<std::mutex> lk(sockMu_);
	DisconnectLocked();
}

void HmosNfcImpl::OnClientDied()
{
	HDF_LOGW("nfc_service died, closing bridge connection");
	V1_0::NfcStatus st = V1_0::OK;
	Close(st);
}

void *HmosNfcImpl::ReaderEntry(void *arg)
{
	static_cast<HmosNfcImpl *>(arg)->ReaderLoop();
	return nullptr;
}

void HmosNfcImpl::ReaderLoop()
{
	for (;;) {
		int fd;
		{
			std::lock_guard<std::mutex> lk(sockMu_);
			fd = fd_;
		}
		if (fd < 0)
			break;
		struct hmos_nfc_hdr h {};
		if (!ReadExact(fd, &h, sizeof(h)) || h.magic != HMOS_NFC_MAGIC || h.len > (256 * 1024)) {
			HDF_LOGW("bridge socket closed or bad header");
			break;
		}
		std::vector<uint8_t> payload(h.len);
		if (h.len > 0 && !ReadExact(fd, payload.data(), h.len)) {
			HDF_LOGW("bridge socket payload EOF");
			break;
		}
		if (h.type == NFC_MSG_REPLY) {
			std::lock_guard<std::mutex> lk(replyMu_);
			replySeq_ = h.seq;
			replyStatus_ = h.status;
			replyPayload_ = std::move(payload);
			hasReply_ = true;
			replyCv_.notify_all();
		} else if (h.type == NFC_MSG_EVENT) {
			sptr<V1_0::INfcCallback> cb;
			{
				std::lock_guard<std::mutex> lk(cbMu_);
				cb = callback_;
			}
			if (cb != nullptr)
				cb->OnEvent(static_cast<V1_0::NfcEvent>(h.seq), ToNfcStatus(h.status));
		} else if (h.type == NFC_MSG_DATA) {
			sptr<V1_0::INfcCallback> cb;
			{
				std::lock_guard<std::mutex> lk(cbMu_);
				cb = callback_;
			}
			if (cb != nullptr)
				cb->OnData(payload);
		}
	}
	/* Wake any blocked synchronous caller on socket drop */
	{
		std::lock_guard<std::mutex> lk(replyMu_);
		replyStatus_ = 1;
		replyPayload_.clear();
		hasReply_ = true;
		replyCv_.notify_all();
	}
}

void HmosNfcImpl::DisconnectLocked()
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

bool HmosNfcImpl::EnsureConnectedLocked()
{
	if (fd_ >= 0)
		return true;
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		HDF_LOGE("socket: %{public}s", strerror(errno));
		return false;
	}
	struct sockaddr_un a {};
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", HMOS_NFC_SOCK_PATH);
	if (connect(fd, reinterpret_cast<struct sockaddr *>(&a), sizeof(a)) != 0) {
		HDF_LOGE("connect(%s): %{public}s", HMOS_NFC_SOCK_PATH, strerror(errno));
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
	HDF_LOGI("connected to %s", HMOS_NFC_SOCK_PATH);
	return true;
}

int32_t HmosNfcImpl::Transact(uint32_t cmd, const void *payload, uint32_t len,
			      V1_0::NfcStatus &status, std::vector<uint8_t> *replyOut)
{
	std::unique_lock<std::mutex> lk(sockMu_);
	if (!EnsureConnectedLocked()) {
		status = V1_0::ERR_TRANSPORT;
		return HDF_FAILURE;
	}
	uint32_t seq = nextSeq_++;
	{
		std::lock_guard<std::mutex> rlk(replyMu_);
		hasReply_ = false;
		replyPayload_.clear();
	}
	struct hmos_nfc_hdr h = {
		.magic = HMOS_NFC_MAGIC,
		.type = cmd,
		.seq = seq,
		.status = 0,
		.len = len,
	};
	bool ok = WriteExact(fd_, &h, sizeof(h)) &&
		  (len == 0 || WriteExact(fd_, payload, len));
	if (!ok) {
		DisconnectLocked();
		status = V1_0::ERR_TRANSPORT;
		return HDF_FAILURE;
	}
	lk.unlock();

	std::unique_lock<std::mutex> rlk(replyMu_);
	replyCv_.wait(rlk, [&] { return hasReply_; });
	if (replySeq_ != seq) {
		status = V1_0::FAILED;
		return HDF_FAILURE;
	}
	status = ToNfcStatus(replyStatus_);
	if (replyOut)
		*replyOut = std::move(replyPayload_);
	return status == V1_0::OK ? HDF_SUCCESS : HDF_FAILURE;
}

int32_t HmosNfcImpl::Open(const sptr<V1_0::INfcCallback> &callbackObj, V1_0::NfcStatus &status)
{
	if (callbackObj == nullptr) {
		HDF_LOGE("Open: callbackObj is null");
		return HDF_ERR_INVALID_PARAM;
	}
	{
		std::lock_guard<std::mutex> lk(cbMu_);
		if (callback_ != nullptr && deathRecipient_ != nullptr) {
			sptr<IRemoteObject> oldRem = OHOS::HDI::hdi_objcast<V1_0::INfcCallback>(callback_);
			if (oldRem != nullptr)
				oldRem->RemoveDeathRecipient(deathRecipient_);
		}
		callback_ = callbackObj;
		if (deathRecipient_ != nullptr) {
			sptr<IRemoteObject> rem = OHOS::HDI::hdi_objcast<V1_0::INfcCallback>(callbackObj);
			if (rem != nullptr)
				rem->AddDeathRecipient(deathRecipient_);
		}
	}
	return Transact(NFC_CMD_OPEN, nullptr, 0, status);
}

int32_t HmosNfcImpl::CoreInitialized(const std::vector<uint8_t> &data, V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_CORE_INIT, data.empty() ? nullptr : data.data(),
			static_cast<uint32_t>(data.size()), status);
}

int32_t HmosNfcImpl::Prediscover(V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_PREDISC, nullptr, 0, status);
}

int32_t HmosNfcImpl::Write(const std::vector<uint8_t> &data, V1_0::NfcStatus &status)
{
	if (data.empty()) {
		status = V1_0::FAILED;
		return HDF_ERR_INVALID_PARAM;
	}
	return Transact(NFC_CMD_WRITE, data.data(), static_cast<uint32_t>(data.size()), status);
}

int32_t HmosNfcImpl::ControlGranted(V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_CONTROL_GRANTED, nullptr, 0, status);
}

int32_t HmosNfcImpl::PowerCycle(V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_POWER_CYCLE, nullptr, 0, status);
}

int32_t HmosNfcImpl::Close(V1_0::NfcStatus &status)
{
	int32_t rc = Transact(NFC_CMD_CLOSE, nullptr, 0, status);
	std::lock_guard<std::mutex> lk(cbMu_);
	if (callback_ != nullptr && deathRecipient_ != nullptr) {
		sptr<IRemoteObject> rem = OHOS::HDI::hdi_objcast<V1_0::INfcCallback>(callback_);
		if (rem != nullptr)
			rem->RemoveDeathRecipient(deathRecipient_);
	}
	callback_ = nullptr;
	return rc;
}

int32_t HmosNfcImpl::Ioctl(V1_0::NfcCommand cmd, const std::vector<uint8_t> &data, V1_0::NfcStatus &status)
{
	(void)cmd;
	(void)data;
	status = V1_0::OK;
	return HDF_SUCCESS;
}

int32_t HmosNfcImpl::IoctlWithResponse(V1_0::NfcCommand cmd, const std::vector<uint8_t> &data,
				       std::vector<uint8_t> &response, V1_0::NfcStatus &status)
{
	(void)cmd;
	(void)data;
	response.clear();
	status = V1_0::OK;
	return HDF_SUCCESS;
}

int32_t HmosNfcImpl::GetVendorConfig(NfcVendorConfig &config, V1_0::NfcStatus &status)
{
	std::vector<uint8_t> raw;
	int32_t rc = Transact(NFC_CMD_GET_CONFIG, nullptr, 0, status, &raw);
	if (rc != HDF_SUCCESS || raw.size() < sizeof(struct hmos_nfc_config)) {
		status = V1_0::FAILED;
		return HDF_FAILURE;
	}
	struct hmos_nfc_config cfg {};
	memcpy(&cfg, raw.data(), sizeof(cfg));
	config.isoDepExtApduLength = cfg.isoDepExtApduLength;
	config.defaultOffHostRoute = cfg.defaultOffHostRoute;
	config.defaultOffHostRouteFelica = cfg.defaultOffHostRouteFelica;
	config.defaultSysCodeRoute = cfg.defaultSysCodeRoute;
	config.defaultSysCodePwrState = cfg.defaultSysCodePwrState;
	config.defaultUnconfiguredRoute = cfg.defaultUnconfiguredRoute;
	config.esePipeId = cfg.esePipeId;
	config.simPipeId = cfg.simPipeId;
	config.pollBailOutMode = (cfg.pollBailOutMode != 0);
	config.checkAlgorithm = cfg.checkAlgorithm;
	config.vendorProtocalDiscoveryCfgSize = cfg.vendorCfgSize;
	config.vendorProtocalDiscoveryCfg.assign(cfg.vendorCfg,
						  cfg.vendorCfg + (cfg.vendorCfgSize <= 9 ? cfg.vendorCfgSize : 9));
	auto copyList = [](std::vector<uint8_t> &dst, const uint8_t *src, uint8_t n) {
		if (n > HMOS_NFC_MAX_LIST)
			n = HMOS_NFC_MAX_LIST;
		dst.assign(src, src + n);
	};
	copyList(config.hostWhitelist, cfg.hostWhitelist, cfg.hostWhitelistLen);
	copyList(config.offHostRouteUicc, cfg.offHostRouteUicc, cfg.offHostRouteUiccLen);
	copyList(config.offHostRouteEse, cfg.offHostRouteEse, cfg.offHostRouteEseLen);
	config.defaultIsoDepRoute = cfg.defaultIsoDepRoute;
	status = V1_0::OK;
	return HDF_SUCCESS;
}

int32_t HmosNfcImpl::DoFactoryReset(V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_FACTORY_RESET, nullptr, 0, status);
}

int32_t HmosNfcImpl::Shutdown(V1_0::NfcStatus &status)
{
	return Transact(NFC_CMD_SHUTDOWN, nullptr, 0, status);
}

extern "C" INfcInterface *NfcInterfaceImplGetInstance(void)
{
	return new (std::nothrow) HmosNfcImpl();
}

} // namespace V1_1
} // namespace Nfc
} // namespace HDI
} // namespace OHOS

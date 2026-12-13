/*
 * HarmonyOS NFC HDI driver (libnfc_hdi_driver.z.so replacement, built without CFI).
 * Matches drivers_peripheral/nfc/hdi_service/nfc_interface_driver.cpp.
 */

#include <hdf_base.h>
#include <hdf_device_desc.h>
#include <hdf_log.h>
#include <hdf_sbuf_ipc.h>
#include <object_collector.h>
#include "v1_1/infc_interface.h"

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "hdf_nfc_dal"
#ifdef LOG_DOMAIN
#undef LOG_DOMAIN
#endif
#define LOG_DOMAIN 0xD000306

using namespace OHOS::HDI::Nfc::V1_1;

struct HdfNfcInterfaceHost {
	struct IDeviceIoService ioService;
	OHOS::sptr<OHOS::IRemoteObject> stub;
};

static int32_t NfcInterfaceDriverDispatch(struct HdfDeviceIoClient *client, int cmdId,
					  struct HdfSBuf *data, struct HdfSBuf *reply)
{
	auto *host = CONTAINER_OF(client->device->service, struct HdfNfcInterfaceHost, ioService);
	OHOS::MessageParcel *dataParcel = nullptr;
	OHOS::MessageParcel *replyParcel = nullptr;
	OHOS::MessageOption option;

	if (SbufToParcel(data, &dataParcel) != HDF_SUCCESS) {
		HDF_LOGE("NfcInterfaceDriverDispatch: invalid data sbuf");
		return HDF_ERR_INVALID_PARAM;
	}
	if (SbufToParcel(reply, &replyParcel) != HDF_SUCCESS) {
		HDF_LOGE("NfcInterfaceDriverDispatch: invalid reply sbuf");
		return HDF_ERR_INVALID_PARAM;
	}
	return host->stub->SendRequest(cmdId, *dataParcel, *replyParcel, option);
}

static int HdfNfcInterfaceDriverInit(struct HdfDeviceObject *deviceObject)
{
	(void)deviceObject;
	HDF_LOGI("HdfNfcInterfaceDriverInit");
	return HDF_SUCCESS;
}

static int HdfNfcInterfaceDriverBind(struct HdfDeviceObject *deviceObject)
{
	auto *host = new (std::nothrow) HdfNfcInterfaceHost;
	if (!host)
		return HDF_FAILURE;

	host->ioService.Dispatch = NfcInterfaceDriverDispatch;
	host->ioService.Open = nullptr;
	host->ioService.Release = nullptr;

	auto serviceImpl = OHOS::HDI::Nfc::V1_1::INfcInterface::Get(true);
	if (!serviceImpl) {
		HDF_LOGE("HdfNfcInterfaceDriverBind: INfcInterface::Get failed");
		delete host;
		return HDF_FAILURE;
	}

	host->stub = OHOS::HDI::ObjectCollector::GetInstance().GetOrNewObject(
		serviceImpl, OHOS::HDI::Nfc::V1_1::INfcInterface::GetDescriptor());
	if (!host->stub) {
		HDF_LOGE("HdfNfcInterfaceDriverBind: GetOrNewObject failed");
		delete host;
		return HDF_FAILURE;
	}

	deviceObject->service = &host->ioService;
	HDF_LOGI("HdfNfcInterfaceDriverBind success");
	return HDF_SUCCESS;
}

static void HdfNfcInterfaceDriverRelease(struct HdfDeviceObject *deviceObject)
{
	if (!deviceObject || !deviceObject->service)
		return;
	auto *host = CONTAINER_OF(deviceObject->service, struct HdfNfcInterfaceHost, ioService);
	delete host;
	deviceObject->service = nullptr;
}

static struct HdfDriverEntry g_nfcinterfaceDriverEntry = {
	.moduleVersion = 1,
	.moduleName = "nfc_service",
	.Bind = HdfNfcInterfaceDriverBind,
	.Init = HdfNfcInterfaceDriverInit,
	.Release = HdfNfcInterfaceDriverRelease,
};

#ifdef __cplusplus
extern "C" {
#endif
HDF_INIT(g_nfcinterfaceDriverEntry);
#ifdef __cplusplus
}
#endif

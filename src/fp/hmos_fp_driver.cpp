/*
 * HarmonyOS FingerprintAuth HDI driver (libfingerprint_auth_driver.z.so, no CFI).
 * Matches drivers_peripheral/fingerprint_auth/hdi_service/src/fingerprint_auth_interface_driver.cpp.
 */

#include <hdf_base.h>
#include <hdf_device_desc.h>
#include <hdf_log.h>
#include <hdf_sbuf_ipc.h>
#include <object_collector.h>
#include "v2_0/ifingerprint_auth_interface.h"

#ifdef LOG_TAG
#undef LOG_TAG
#endif
#define LOG_TAG "hmos_fp_drv"

using namespace OHOS::HDI::FingerprintAuth::V2_0;

struct HdfFingerprintAuthInterfaceHost {
	struct IDeviceIoService ioService;
	OHOS::sptr<OHOS::IRemoteObject> stub;
};

static int32_t FingerprintAuthInterfaceDriverDispatch(struct HdfDeviceIoClient *client, int cmdId,
						      struct HdfSBuf *data, struct HdfSBuf *reply)
{
	if (!client || !data || !reply || !client->device || !client->device->service)
		return HDF_ERR_INVALID_PARAM;

	auto *host = CONTAINER_OF(client->device->service, struct HdfFingerprintAuthInterfaceHost, ioService);
	OHOS::MessageParcel *dataParcel = nullptr;
	OHOS::MessageParcel *replyParcel = nullptr;
	OHOS::MessageOption option;

	if (SbufToParcel(data, &dataParcel) != HDF_SUCCESS)
		return HDF_ERR_INVALID_PARAM;
	if (SbufToParcel(reply, &replyParcel) != HDF_SUCCESS)
		return HDF_ERR_INVALID_PARAM;

	return host->stub->SendRequest(cmdId, *dataParcel, *replyParcel, option);
}

static int HdfFingerprintAuthInterfaceDriverInit(struct HdfDeviceObject *deviceObject)
{
	if (!deviceObject)
		return HDF_ERR_INVALID_PARAM;
	if (!HdfDeviceSetClass(deviceObject, DEVICE_CLASS_USERAUTH)) {
		HDF_LOGE("set fingerprint auth hdf class failed");
		return HDF_FAILURE;
	}
	return HDF_SUCCESS;
}

static int HdfFingerprintAuthInterfaceDriverBind(struct HdfDeviceObject *deviceObject)
{
	if (!deviceObject)
		return HDF_ERR_INVALID_PARAM;
	auto *host = new (std::nothrow) HdfFingerprintAuthInterfaceHost;
	if (!host)
		return HDF_FAILURE;

	host->ioService.Dispatch = FingerprintAuthInterfaceDriverDispatch;
	host->ioService.Open = nullptr;
	host->ioService.Release = nullptr;

	auto serviceImpl = IFingerprintAuthInterface::Get(true);
	if (!serviceImpl) {
		HDF_LOGE("IFingerprintAuthInterface::Get failed");
		delete host;
		return HDF_FAILURE;
	}

	host->stub = OHOS::HDI::ObjectCollector::GetInstance().GetOrNewObject(
		serviceImpl, IFingerprintAuthInterface::GetDescriptor());
	if (!host->stub) {
		HDF_LOGE("GetOrNewObject failed");
		delete host;
		return HDF_FAILURE;
	}

	deviceObject->service = &host->ioService;
	return HDF_SUCCESS;
}

static void HdfFingerprintAuthInterfaceDriverRelease(struct HdfDeviceObject *deviceObject)
{
	if (!deviceObject || !deviceObject->service)
		return;
	auto *host = CONTAINER_OF(deviceObject->service, struct HdfFingerprintAuthInterfaceHost, ioService);
	delete host;
	deviceObject->service = nullptr;
}

static struct HdfDriverEntry g_fingerprintAuthInterfaceDriverEntry = {
	.moduleVersion = 1,
	.moduleName = "drivers_peripheral_fingerprint_auth",
	.Bind = HdfFingerprintAuthInterfaceDriverBind,
	.Init = HdfFingerprintAuthInterfaceDriverInit,
	.Release = HdfFingerprintAuthInterfaceDriverRelease,
};

#ifdef __cplusplus
extern "C" {
#endif
HDF_INIT(g_fingerprintAuthInterfaceDriverEntry);
#ifdef __cplusplus
}
#endif

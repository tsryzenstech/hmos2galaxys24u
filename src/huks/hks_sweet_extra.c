/*
 * Extra entry points exported by Huawei's TEE-backed libhuks_ca_hdi.z.so that
 * the open-source software engine does not implement.  They are not used by
 * libhuks_hdi_service_1.1 (it only imports the standard HuksHdi* set) but are
 * provided so any other caller fails cleanly instead of failing to load.
 */
#include "hks_type.h"
#include "hks_param.h"

#define HKS_SWEET_UNSUPPORTED(name) \
    int32_t name(void) { return HKS_ERROR_NOT_SUPPORTED; }

HKS_SWEET_UNSUPPORTED(HuksHdiWrapKey)
HKS_SWEET_UNSUPPORTED(HuksHdiUnwrapKey)
HKS_SWEET_UNSUPPORTED(HuksHdiBatchUnwrapKey)
HKS_SWEET_UNSUPPORTED(HuksHdiMigrateKey)
HKS_SWEET_UNSUPPORTED(HuksHdiWrapData)
HKS_SWEET_UNSUPPORTED(HuksHdiUnwrapData)
HKS_SWEET_UNSUPPORTED(HuksHdiUpgradeData)
/* HarmonyOS 7's libhuks_hdi_service_1.2 imports these (key encapsulation and diagnostics):
 * without them dlopen (FLAGS_1: NOW) fails and huks_service never registers SA 3510 */
HKS_SWEET_UNSUPPORTED(HuksHdiEncapsulate)
HKS_SWEET_UNSUPPORTED(HuksHdiDecapsulate)
HKS_SWEET_UNSUPPORTED(HuksHdiGetErrorInfo)
HKS_SWEET_UNSUPPORTED(HuksHdiGetStatInfo)

/* HarmonyOS 7's libhuks_ext_hdi_service_1.1.z.so imports these from libhuks_ca_hdi.z.so */
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiSliceKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiPrePackKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiPackKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiPostPackKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiLoadKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiCheckKeyValidity)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiRecoveryKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiClearRecoveredKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiExistsRecoveredKey)
HKS_SWEET_UNSUPPORTED(DistributeKeyHdiRefreshKey)

/* key material lives in the key blob files owned by huks_service; the
 * software engine keeps no per-key state to delete */
int32_t HuksHdiDeleteKey(void) { return HKS_SUCCESS; }

/* HarmonyOS 7's libhuks_service.z.so forwards extra tags (e.g. 0x40000208, 0x40007548)
 * unknown to OpenHarmony 5.0.3's g_validTags; allow any well-typed tag via --wrap */
int32_t __real_HksCheckParamSetTag(const struct HksParamSet *paramSet);
int32_t __wrap_HksCheckParamSetTag(const struct HksParamSet *paramSet)
{
    if (paramSet == NULL) {
        return HKS_ERROR_NULL_POINTER;
    }
    if (paramSet->paramsCnt > HKS_DEFAULT_PARAM_CNT) {
        return HKS_ERROR_INVALID_ARGUMENT;
    }
    for (uint32_t i = 0; i < paramSet->paramsCnt; ++i) {
        uint32_t tag = paramSet->params[i].tag;
        uint32_t t = tag & (uint32_t)HKS_TAG_TYPE_MASK;
        if (t != HKS_TAG_TYPE_INT && t != HKS_TAG_TYPE_UINT && t != HKS_TAG_TYPE_ULONG &&
            t != HKS_TAG_TYPE_BOOL && t != HKS_TAG_TYPE_BYTES) {
            return HKS_ERROR_INVALID_ARGUMENT;
        }
        for (uint32_t j = i + 1; j < paramSet->paramsCnt; ++j) {
            if (tag == paramSet->params[j].tag) {
                return HKS_ERROR_INVALID_ARGUMENT;
            }
        }
    }
    return HKS_SUCCESS;
}

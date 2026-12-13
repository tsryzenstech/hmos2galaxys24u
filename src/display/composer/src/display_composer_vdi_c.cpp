/*
 * C entry points of the composer VDI, for HarmonyOS 7.
 *
 * HarmonyOS 5's composer service (libdisplay_composer_service_1.2) creates the VDI through
 * CreateComposerVdi() and calls the IDisplayComposerVdi object. HarmonyOS 7's service
 * (libdisplay_composer_service_1.5) instead dlsym()s one C function per call ("RegHotPlugCallback",
 * "Commit", "SetLayerBuffer", ...) and fails to start if any of the first 39 is missing, so the shm
 * composer was never loaded there. The functions take the IDisplayComposerVdi method's arguments
 * unchanged (checked against Huawei's 7.0.0.111 libdisplay_composer_vdi_impl, whose exports forward
 * the same registers to a static instance), so each one forwards to one shared DisplayComposerVdiImpl.
 * Calls with no counterpart here answer "not supported"; the service treats those as optional.
 */

#include <unistd.h>
#include <hdf_base.h>
#include "display_composer_vdi_impl.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
namespace {
DisplayComposerVdiImpl &Vdi()
{
    static DisplayComposerVdiImpl *impl = new DisplayComposerVdiImpl(); /* lives as long as composer_host */
    return *impl;
}
} // namespace

#define VDI_FWD(name, params, args) \
    extern "C" __attribute__((visibility("default"))) int32_t name params { return Vdi().name args; }
#define VDI_NOT_SUPPORTED(name) \
    extern "C" __attribute__((visibility("default"))) int32_t name() { return HDF_ERR_NOT_SUPPORT; }

VDI_FWD(RegHotPlugCallback, (HotPlugCallback cb, void *data), (cb, data))
VDI_FWD(GetDisplayCapability, (uint32_t devId, DisplayCapability &info), (devId, info))
VDI_FWD(GetDisplaySupportedModes, (uint32_t devId, std::vector<DisplayModeInfo> &modes), (devId, modes))
VDI_FWD(GetDisplayMode, (uint32_t devId, uint32_t &modeId), (devId, modeId))
VDI_FWD(SetDisplayMode, (uint32_t devId, uint32_t modeId), (devId, modeId))
VDI_FWD(GetDisplayPowerStatus, (uint32_t devId, V1_0::DispPowerStatus &status), (devId, status))
VDI_FWD(SetDisplayPowerStatus, (uint32_t devId, V1_0::DispPowerStatus status), (devId, status))
VDI_FWD(GetDisplayBacklight, (uint32_t devId, uint32_t &level), (devId, level))
VDI_FWD(SetDisplayBacklight, (uint32_t devId, uint32_t level), (devId, level))
VDI_FWD(GetDisplayProperty, (uint32_t devId, uint32_t id, uint64_t &value), (devId, id, value))
VDI_FWD(SetDisplayProperty, (uint32_t devId, uint32_t id, uint64_t value), (devId, id, value))
VDI_FWD(GetDisplayCompChange, (uint32_t devId, std::vector<uint32_t> &layers, std::vector<int32_t> &types),
    (devId, layers, types))
VDI_FWD(SetDisplayClientCrop, (uint32_t devId, const IRect &rect), (devId, rect))
/*
 * Acquire fences: HarmonyOS 7's service hands the fence over to the VDI (it calls HdifdParcelable::Move() and
 * never closes it) after every SetLayerBuffer call and after a SetDisplayClientBuffer call that succeeded
 * (libdisplay_composer_service_1.5, 7.0.0.111). HarmonyOS 5 closed it itself, so the layer code keeps a dup();
 * here the original is closed, or composer_host keeps one sync_file per frame and runs out of fds.
 */
extern "C" __attribute__((visibility("default"))) int32_t SetDisplayClientBuffer(uint32_t devId,
    const BufferHandle &buffer, int32_t fence)
{
    int32_t ret = Vdi().SetDisplayClientBuffer(devId, buffer, fence);
    if (ret == HDF_SUCCESS && fence >= 0) {
        close(fence);
    }
    return ret;
}
VDI_FWD(SetDisplayClientDamage, (uint32_t devId, std::vector<IRect> &rects), (devId, rects))
VDI_FWD(SetDisplayVsyncEnabled, (uint32_t devId, bool enabled), (devId, enabled))
VDI_FWD(RegDisplayVBlankCallback, (uint32_t devId, VBlankCallback cb, void *data), (devId, cb, data))
VDI_FWD(GetDisplayReleaseFence, (uint32_t devId, std::vector<uint32_t> &layers, std::vector<int32_t> &fences),
    (devId, layers, fences))
VDI_FWD(CreateVirtualDisplay, (uint32_t width, uint32_t height, int32_t &format, uint32_t &devId),
    (width, height, format, devId))
VDI_FWD(DestroyVirtualDisplay, (uint32_t devId), (devId))
VDI_FWD(SetVirtualDisplayBuffer, (uint32_t devId, const BufferHandle &buffer, const int32_t fence),
    (devId, buffer, fence))
VDI_FWD(Commit, (uint32_t devId, int32_t &fence), (devId, fence))
VDI_FWD(CreateLayer, (uint32_t devId, const LayerInfo &layerInfo, uint32_t &layerId), (devId, layerInfo, layerId))
VDI_FWD(DestroyLayer, (uint32_t devId, uint32_t layerId), (devId, layerId))
VDI_FWD(PrepareDisplayLayers, (uint32_t devId, bool &needFlushFb), (devId, needFlushFb))
VDI_FWD(SetLayerAlpha, (uint32_t devId, uint32_t layerId, const LayerAlpha &alpha), (devId, layerId, alpha))
VDI_FWD(SetLayerRegion, (uint32_t devId, uint32_t layerId, const IRect &rect), (devId, layerId, rect))
VDI_FWD(SetLayerCrop, (uint32_t devId, uint32_t layerId, const IRect &rect), (devId, layerId, rect))
VDI_FWD(SetLayerZorder, (uint32_t devId, uint32_t layerId, uint32_t zorder), (devId, layerId, zorder))
VDI_FWD(SetLayerPreMulti, (uint32_t devId, uint32_t layerId, bool preMul), (devId, layerId, preMul))
VDI_FWD(SetLayerTransformMode, (uint32_t devId, uint32_t layerId, TransformType type), (devId, layerId, type))
VDI_FWD(SetLayerDirtyRegion, (uint32_t devId, uint32_t layerId, const std::vector<IRect> &rects),
    (devId, layerId, rects))
VDI_FWD(SetLayerVisibleRegion, (uint32_t devId, uint32_t layerId, std::vector<IRect> &rects), (devId, layerId, rects))
extern "C" __attribute__((visibility("default"))) int32_t SetLayerBuffer(uint32_t devId, uint32_t layerId,
    const BufferHandle &buffer, int32_t fence)
{
    int32_t ret = Vdi().SetLayerBuffer(devId, layerId, buffer, fence);
    if (fence >= 0) {
        close(fence); /* the service gave it up whatever the result, see SetDisplayClientBuffer */
    }
    return ret;
}
VDI_FWD(SetLayerCompositionType, (uint32_t devId, uint32_t layerId, V1_0::CompositionType type),
    (devId, layerId, type))
VDI_FWD(SetLayerBlendType, (uint32_t devId, uint32_t layerId, BlendType type), (devId, layerId, type))
VDI_FWD(SetLayerMaskInfo, (uint32_t devId, uint32_t layerId, const MaskInfo maskInfo), (devId, layerId, maskInfo))
VDI_FWD(SetLayerColor, (uint32_t devId, uint32_t layerId, const LayerColor &layerColor), (devId, layerId, layerColor))
VDI_FWD(RegSeamlessChangeCallback, (SeamlessChangeCallback cb, void *data), (cb, data))
VDI_FWD(GetDisplaySupportedModesExt, (uint32_t devId, std::vector<V1_1::DisplayModeInfoExt> &modes), (devId, modes))
VDI_FWD(SetDisplayModeAsync, (uint32_t devId, uint32_t modeId, ModeCallback cb, void *data), (devId, modeId, cb, data))
VDI_FWD(GetDisplayVBlankPeriod, (uint32_t devId, uint64_t &period), (devId, period))
VDI_FWD(SetLayerPerFrameParameter,
    (uint32_t devId, uint32_t layerId, const std::string &key, const std::vector<int8_t> &value),
    (devId, layerId, key, value))
VDI_FWD(GetSupportedLayerPerFrameParameterKey, (std::vector<std::string> &keys), (keys))
VDI_FWD(SetDisplayOverlayResolution, (uint32_t devId, uint32_t width, uint32_t height), (devId, width, height))
VDI_FWD(RegRefreshCallback, (RefreshCallback cb, void *data), (cb, data))
VDI_FWD(GetDisplaySupportedColorGamuts, (uint32_t devId, std::vector<ColorGamut> &gamuts), (devId, gamuts))
VDI_FWD(GetHDRCapabilityInfos, (uint32_t devId, HDRCapability &info), (devId, info))
VDI_FWD(RegDisplayVBlankIdleCallback, (VBlankIdleCallback cb, void *data), (cb, data))
VDI_FWD(SetDisplayConstraint, (uint32_t devId, uint64_t frameID, uint64_t ns, uint32_t type),
    (devId, frameID, ns, type))
VDI_FWD(EnableHardwareCursorStats, (uint32_t devId, bool enable), (devId, enable))
VDI_FWD(GetHardwareCursorStats, (uint32_t devId, uint32_t &frameCount, uint32_t &vsyncCount),
    (devId, frameCount, vsyncCount))
VDI_FWD(SetDisplayActiveRegion, (uint32_t devId, const IRect &rect), (devId, rect))

/* the panel is the phone's own: an internal connection (DisplayConnectionType 0) */
extern "C" __attribute__((visibility("default"))) int32_t GetDisplayConnectionType(uint32_t devId, int32_t *type)
{
    (void)devId;
    if (type == nullptr) {
        return HDF_ERR_INVALID_PARAM;
    }
    *type = 0;
    return HDF_SUCCESS;
}

/* sRGB only: accept the request, the shm copy has no colour pipeline to switch */
extern "C" __attribute__((visibility("default"))) int32_t SetDisplayColorGamut(uint32_t devId, int32_t gamut)
{
    (void)devId;
    (void)gamut;
    return HDF_SUCCESS;
}

VDI_NOT_SUPPORTED(UpdateHardwareCursor)
VDI_NOT_SUPPORTED(FastPresent)
VDI_NOT_SUPPORTED(ClearDisplayClientBuffer)
VDI_NOT_SUPPORTED(ClearLayerBuffer)
VDI_NOT_SUPPORTED(SetDisplayPerFrameParameter)
VDI_NOT_SUPPORTED(GetDisplayIdentificationData)
VDI_NOT_SUPPORTED(GetSupportLayerType)
VDI_NOT_SUPPORTED(SetTunnelLayerId)
VDI_NOT_SUPPORTED(SetTunnelLayerProperty)
VDI_NOT_SUPPORTED(SetTunnelLayerPosition)
VDI_NOT_SUPPORTED(SetTunnelLayerBuffer)
VDI_NOT_SUPPORTED(CommitTunnelLayer)
VDI_NOT_SUPPORTED(RegHwcEventCallback)
VDI_NOT_SUPPORTED(GetPanelPowerStatus)
extern "C" __attribute__((visibility("default"))) int32_t GetDisplayClientTargetProperty(uint32_t devId,
    int32_t *pixelFormat, int32_t *dataspace)
{
    (void)devId;
    if (pixelFormat == nullptr || dataspace == nullptr) {
        return HDF_ERR_INVALID_PARAM;
    }
    *pixelFormat = V1_0::PIXEL_FMT_RGBA_8888;
    *dataspace = 0;
    return HDF_SUCCESS;
}
VDI_NOT_SUPPORTED(GetDisplayVCPFeature)
VDI_NOT_SUPPORTED(SetDisplayVCPFeature)
VDI_NOT_SUPPORTED(GetLayerColor)
} // DISPLAY
} // HDI
} // OHOS

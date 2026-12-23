#pragma once

#include <aquamarine/backend/DRM.hpp>
#include <optional>

namespace Aquamarine {
    constexpr uint32_t DRM_CURSOR_ONLY_PROPS = COutputState::AQ_OUTPUT_STATE_CURSOR_POS | COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE;

    inline bool        isDRMCursorOnlyCommit(uint32_t committed) noexcept {
        return (committed & DRM_CURSOR_ONLY_PROPS) != 0 && (committed & ~DRM_CURSOR_ONLY_PROPS) == 0;
    }

    inline uint64_t    drmPrimaryZpos(const SDRMCRTC* crtc) noexcept {
        if (crtc && crtc->primary && crtc->primary->props.values.zpos)
            return crtc->primary->zpos.immutable ? crtc->primary->zpos.initial : crtc->primary->zpos.min;
        return 0;
    }

    inline bool        drmPlaneCanOverlayPrimary(const SDRMPlane& plane, uint64_t primaryZpos) noexcept {
        if (!plane.props.values.zpos)
            return true;
        if (plane.zpos.immutable)
            return plane.zpos.initial > primaryZpos;
        return plane.zpos.max < plane.zpos.min || plane.zpos.max > primaryZpos;
    }

    struct SDRMAtomicAddObserver {
        using CallbackFn = void (*)(uint32_t objId, uint32_t propId, uint64_t val, void* userData);
        CallbackFn fn       = nullptr;
        void*      userData = nullptr;
    };

    void                    setDRMAtomicAddObserver(const SDRMAtomicAddObserver* observer) noexcept;
    void                    notifyDRMAtomicAdd(uint32_t objId, uint32_t propId, uint64_t val) noexcept;

    bool                    getDRMConnectorProps(int fd, uint32_t id, SDRMConnector::UDRMConnectorProps* out);
    bool                    getDRMConnectorColorspace(int fd, uint32_t id, SDRMConnector::UDRMConnectorColorspace* out);
    bool                    getDRMCRTCProps(int fd, uint32_t id, SDRMCRTC::UDRMCRTCProps* out);
    bool                    getDRMPlaneProps(int fd, uint32_t id, SDRMPlane::UDRMPlaneProps* out);
    bool                    getDRMPlaneColorRange(int fd, uint32_t id, SDRMPlane::UDRMPlaneColorRange* out);
    bool                    getDRMPlaneColorEncoding(int fd, uint32_t propId, SDRMPlane* out);
    bool                    getDRMPlaneZpos(int fd, uint32_t planeId, uint32_t propId, SDRMPlane* out);
    bool                    getDRMPlaneAlpha(int fd, uint32_t propId, SDRMPlane* out);
    bool                    getDRMPlanePixelBlendMode(int fd, uint32_t propId, SDRMPlane* out);

    bool                    isDRMFormatYUV(uint32_t drmFormat) noexcept;
    bool                    isDRMFormatHighBitDepthYUV(uint32_t drmFormat) noexcept;
    std::optional<uint32_t> selectDRMPlaneColorEncoding(uint32_t drmFormat, uint32_t width, uint32_t height, bool wideColorGamut, const SDRMPlane& plane) noexcept;
    bool                    getDRMProp(int fd, uint32_t obj, uint32_t prop, uint64_t* ret);
    void*                   getDRMPropBlob(int fd, uint32_t obj, uint32_t prop, size_t* ret_len);
    char*                   getDRMPropEnum(int fd, uint32_t obj, uint32_t prop_id);
    bool                    introspectDRMPropRange(int fd, uint32_t prop_id, uint64_t* min, uint64_t* max);
};

#pragma once

#include <aquamarine/backend/DRM.hpp>
#include <optional>
#include <vector>

namespace Aquamarine {
    struct SDRMPlaneExtProps {
        uint32_t                colorEncodingProp  = 0;
        uint32_t                inFormatsAsyncProp = 0;
        std::optional<uint32_t> bt601;
        std::optional<uint32_t> bt709;
        std::optional<uint32_t> bt2020;
        std::vector<SDRMFormat> asyncFormats;
    };

    constexpr uint32_t DRM_CURSOR_ONLY_PROPS = COutputState::AQ_OUTPUT_STATE_CURSOR_POS | COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE;

    inline bool        isDRMCursorOnlyCommit(uint32_t committed) noexcept {
        return (committed & DRM_CURSOR_ONLY_PROPS) != 0 && (committed & ~DRM_CURSOR_ONLY_PROPS) == 0;
    }

    bool                             getDRMConnectorProps(int fd, uint32_t id, SDRMConnector::UDRMConnectorProps* out);
    bool                             getDRMConnectorColorspace(int fd, uint32_t id, SDRMConnector::UDRMConnectorColorspace* out);
    bool                             getDRMCRTCProps(int fd, uint32_t id, SDRMCRTC::UDRMCRTCProps* out);
    bool                             getDRMPlaneProps(int fd, uint32_t id, SDRMPlane::UDRMPlaneProps* out);
    bool                             getDRMPlaneColorRange(int fd, uint32_t id, SDRMPlane::UDRMPlaneColorRange* out);
    bool                             getDRMPlaneExtProps(int fd, uint32_t id, SDRMPlaneExtProps* out);
    bool                             getDRMPlaneColorEncoding(int fd, uint32_t propId, SDRMPlaneExtProps* out);
    void                             setDRMPlaneExt(const SDRMPlane* plane, SDRMPlaneExtProps ext);
    std::optional<SDRMPlaneExtProps> getDRMPlaneExt(const SDRMPlane* plane);
    void                             eraseDRMPlaneExt(const SDRMPlane* plane);
    void                             setDRMConnectorCachedFormat(const SDRMConnector* conn, uint32_t format);
    std::optional<uint32_t>          getDRMConnectorCachedFormat(const SDRMConnector* conn);
    void                             eraseDRMConnectorCachedFormat(const SDRMConnector* conn);
    bool                             isDRMFormatYUV(uint32_t drmFormat) noexcept;
    bool                             isDRMFormatHighBitDepthYUV(uint32_t drmFormat) noexcept;
    std::optional<uint32_t>          selectDRMPlaneColorEncoding(uint32_t drmFormat, uint32_t width, uint32_t height, bool wideColorGamut,
                                                                 const SDRMPlaneExtProps& ext) noexcept;
    bool                             getDRMProp(int fd, uint32_t obj, uint32_t prop, uint64_t* ret);
    void*                            getDRMPropBlob(int fd, uint32_t obj, uint32_t prop, size_t* ret_len);
    char*                            getDRMPropEnum(int fd, uint32_t obj, uint32_t prop_id);
    bool                             introspectDRMPropRange(int fd, uint32_t prop_id, uint64_t* min, uint64_t* max);
};

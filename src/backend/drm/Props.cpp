#include "Props.hpp"
#include <drm_fourcc.h>

extern "C" {
#include <libseat.h>
#include <libudev.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
}

#include <cstring>
#include <mutex>
#include <unordered_map>

using namespace Aquamarine;
using namespace Hyprutils::Memory;
#define SP CSharedPointer

struct prop_info {
    const char* name;
    size_t      index;
};

static const struct prop_info connector_info[] = {
#define INDEX(name) (offsetof(SDRMConnector::UDRMConnectorProps, values.name) / sizeof(uint32_t))
    {.name = "CRTC_ID", .index = INDEX(crtc_id)},
    {.name = "Colorspace", .index = INDEX(Colorspace)},
    {.name = "DPMS", .index = INDEX(dpms)},
    {.name = "EDID", .index = INDEX(edid)},
    {.name = "HDR_OUTPUT_METADATA", .index = INDEX(hdr_output_metadata)},
    {.name = "PATH", .index = INDEX(path)},
    {.name = "TILE", .index = INDEX(tile)},
    {.name = "content type", .index = INDEX(content_type)},
    {.name = "link-status", .index = INDEX(link_status)},
    {.name = "max bpc", .index = INDEX(max_bpc)},
    {.name = "non-desktop", .index = INDEX(non_desktop)},
    {.name = "panel orientation", .index = INDEX(panel_orientation)},
    {.name = "subconnector", .index = INDEX(subconnector)},
    {.name = "vrr_capable", .index = INDEX(vrr_capable)},
#undef INDEX
};

static const struct prop_info colorspace_info[] = {
#define INDEX(name) (offsetof(SDRMConnector::UDRMConnectorColorspace, values.name) / sizeof(uint32_t))
    {.name = "BT2020_RGB", .index = INDEX(BT2020_RGB)},
    {.name = "BT2020_YCC", .index = INDEX(BT2020_YCC)},
    {.name = "Default", .index = INDEX(Default)},
#undef INDEX
};

static const struct prop_info crtc_info[] = {
#define INDEX(name) (offsetof(SDRMCRTC::UDRMCRTCProps, values.name) / sizeof(uint32_t))
    {.name = "ACTIVE", .index = INDEX(active)},           {.name = "CTM", .index = INDEX(ctm)},
    {.name = "DEGAMMA_LUT", .index = INDEX(degamma_lut)}, {.name = "DEGAMMA_LUT_SIZE", .index = INDEX(degamma_lut_size)},
    {.name = "GAMMA_LUT", .index = INDEX(gamma_lut)},     {.name = "GAMMA_LUT_SIZE", .index = INDEX(gamma_lut_size)},
    {.name = "MODE_ID", .index = INDEX(mode_id)},         {.name = "OUT_FENCE_PTR", .index = INDEX(out_fence_ptr)},
    {.name = "VRR_ENABLED", .index = INDEX(vrr_enabled)},
#undef INDEX
};

static const struct prop_info plane_info[] = {
#define INDEX(name) (offsetof(SDRMPlane::UDRMPlaneProps, values.name) / sizeof(uint32_t))
    {.name = "COLOR_RANGE", .index = INDEX(color_range)},
    {.name = "CRTC_H", .index = INDEX(crtc_h)},
    {.name = "CRTC_ID", .index = INDEX(crtc_id)},
    {.name = "CRTC_W", .index = INDEX(crtc_w)},
    {.name = "CRTC_X", .index = INDEX(crtc_x)},
    {.name = "CRTC_Y", .index = INDEX(crtc_y)},
    {.name = "FB_DAMAGE_CLIPS", .index = INDEX(fb_damage_clips)},
    {.name = "FB_ID", .index = INDEX(fb_id)},
    {.name = "HOTSPOT_X", .index = INDEX(hotspot_x)},
    {.name = "HOTSPOT_Y", .index = INDEX(hotspot_y)},
    {.name = "IN_FENCE_FD", .index = INDEX(in_fence_fd)},
    {.name = "IN_FORMATS", .index = INDEX(in_formats)},
    {.name = "SIZE_HINTS", .index = INDEX(size_hints)},
    {.name = "SRC_H", .index = INDEX(src_h)},
    {.name = "SRC_W", .index = INDEX(src_w)},
    {.name = "SRC_X", .index = INDEX(src_x)},
    {.name = "SRC_Y", .index = INDEX(src_y)},
    {.name = "rotation", .index = INDEX(rotation)},
    {.name = "type", .index = INDEX(type)},
#undef INDEX
};

static const struct prop_info colorrange_info[] = {
#define INDEX(name) (offsetof(SDRMPlane::UDRMPlaneColorRange, values.name) / sizeof(uint32_t))
    {.name = "YCbCr full range", .index = INDEX(Full_YCbCr)},
    {.name = "YCbCr limited range", .index = INDEX(Limited_YCbCr)},
#undef INDEX
};

struct SPlaneExtraPropSlots {
    uint32_t props[2] = {0};
};

static const struct prop_info plane_ext_info[] = {
    {.name = "COLOR_ENCODING", .index = 0},
    {.name = "IN_FORMATS_ASYNC", .index = 1},
};

namespace {
    std::mutex                                         gPlaneExtMutex;
    std::unordered_map<const SDRMPlane*, SDRMPlaneExtProps> gPlaneExtMap;
    std::unordered_map<const SDRMConnector*, uint32_t> gConnectorCachedFormatMap;
}

namespace Aquamarine {

    static int comparePropInfo(const void* arg1, const void* arg2) {
        const char*      key  = (const char*)arg1;
        const prop_info* elem = (prop_info*)arg2;

        return strcmp(key, elem->name);
    }

    static bool scanProperties(int fd, uint32_t id, uint32_t type, uint32_t* result, const prop_info* info, size_t info_len) {
        drmModeObjectProperties* props = drmModeObjectGetProperties(fd, id, type);
        if (!props)
            return false;

        for (uint32_t i = 0; i < props->count_props; ++i) {
            drmModePropertyRes* prop = drmModeGetProperty(fd, props->props[i]);
            if (!prop)
                continue;

            const prop_info* p = (prop_info*)bsearch(prop->name, info, info_len, sizeof(info[0]), comparePropInfo);
            if (p)
                result[p->index] = prop->prop_id;

            drmModeFreeProperty(prop);
        }

        drmModeFreeObjectProperties(props);
        return true;
    }

    static bool scanPropertyEnum(int fd, uint32_t propertyId, uint32_t* result, const prop_info* info, size_t info_len) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, propertyId);
        if (!prop)
            return false;

        for (int i = 0; i < prop->count_enums; ++i) {
            const prop_info* p = (prop_info*)bsearch(prop->enums[i].name, info, info_len, sizeof(info[0]), comparePropInfo);
            if (p)
                result[p->index] = prop->enums[i].value;
        }

        drmModeFreeProperty(prop);

        return true;
    }

    bool getDRMConnectorProps(int fd, uint32_t id, SDRMConnector::UDRMConnectorProps* out) {
        return scanProperties(fd, id, DRM_MODE_OBJECT_CONNECTOR, out->props, connector_info, sizeof(connector_info) / sizeof(connector_info[0]));
    }

    bool getDRMConnectorColorspace(int fd, uint32_t id, SDRMConnector::UDRMConnectorColorspace* out) {
        return scanPropertyEnum(fd, id, out->props, colorspace_info, sizeof(colorspace_info) / sizeof(colorspace_info[0]));
    }

    bool getDRMCRTCProps(int fd, uint32_t id, SDRMCRTC::UDRMCRTCProps* out) {
        return scanProperties(fd, id, DRM_MODE_OBJECT_CRTC, out->props, crtc_info, sizeof(crtc_info) / sizeof(crtc_info[0]));
    }

    bool getDRMPlaneProps(int fd, uint32_t id, SDRMPlane::UDRMPlaneProps* out) {
        return scanProperties(fd, id, DRM_MODE_OBJECT_PLANE, out->props, plane_info, sizeof(plane_info) / sizeof(plane_info[0]));
    }

    bool getDRMPlaneColorRange(int fd, uint32_t id, SDRMPlane::UDRMPlaneColorRange* out) {
        return scanPropertyEnum(fd, id, out->props, colorrange_info, sizeof(colorrange_info) / sizeof(colorrange_info[0]));
    }

    bool getDRMPlaneExtProps(int fd, uint32_t id, SDRMPlaneExtProps* out) {
        if (!out)
            return false;

        SPlaneExtraPropSlots slots;
        if (!scanProperties(fd, id, DRM_MODE_OBJECT_PLANE, slots.props, plane_ext_info, sizeof(plane_ext_info) / sizeof(plane_ext_info[0])))
            return false;

        out->colorEncodingProp  = slots.props[0];
        out->inFormatsAsyncProp = slots.props[1];
        return true;
    }

    bool getDRMPlaneColorEncoding(int fd, uint32_t propId, SDRMPlaneExtProps* out) {
        if (!out || !propId)
            return false;

        drmModePropertyRes* prop = drmModeGetProperty(fd, propId);
        if (!prop)
            return false;

        for (int i = 0; i < prop->count_enums; ++i) {
            if (strcmp(prop->enums[i].name, "ITU-R BT.601 YCbCr") == 0)
                out->bt601 = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "ITU-R BT.709 YCbCr") == 0)
                out->bt709 = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "ITU-R BT.2020 YCbCr") == 0)
                out->bt2020 = static_cast<uint32_t>(prop->enums[i].value);
        }

        drmModeFreeProperty(prop);
        return true;
    }

    void setDRMPlaneExt(const SDRMPlane* plane, SDRMPlaneExtProps ext) {
        if (!plane)
            return;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        gPlaneExtMap[plane] = std::move(ext);
    }

    std::optional<SDRMPlaneExtProps> getDRMPlaneExt(const SDRMPlane* plane) {
        if (!plane)
            return std::nullopt;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        const auto                  it = gPlaneExtMap.find(plane);
        if (it == gPlaneExtMap.end())
            return std::nullopt;
        return it->second;
    }

    void eraseDRMPlaneExt(const SDRMPlane* plane) {
        if (!plane)
            return;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        gPlaneExtMap.erase(plane);
    }

    void setDRMConnectorCachedFormat(const SDRMConnector* conn, uint32_t format) {
        if (!conn)
            return;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        gConnectorCachedFormatMap[conn] = format;
    }

    std::optional<uint32_t> getDRMConnectorCachedFormat(const SDRMConnector* conn) {
        if (!conn)
            return std::nullopt;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        const auto                  it = gConnectorCachedFormatMap.find(conn);
        if (it == gConnectorCachedFormatMap.end())
            return std::nullopt;
        return it->second;
    }

    void eraseDRMConnectorCachedFormat(const SDRMConnector* conn) {
        if (!conn)
            return;

        std::lock_guard<std::mutex> lock(gPlaneExtMutex);
        gConnectorCachedFormatMap.erase(conn);
    }

    bool isDRMFormatHighBitDepthYUV(uint32_t drmFormat) noexcept {
        switch (drmFormat) {
            case DRM_FORMAT_P010:
            case DRM_FORMAT_P012:
            case DRM_FORMAT_P016:
#ifdef DRM_FORMAT_P210
            case DRM_FORMAT_P210:
#endif
#ifdef DRM_FORMAT_NV15
            case DRM_FORMAT_NV15:
#endif
#ifdef DRM_FORMAT_NV20
            case DRM_FORMAT_NV20:
#endif
#ifdef DRM_FORMAT_NV30
            case DRM_FORMAT_NV30:
#endif
#ifdef DRM_FORMAT_Y210
            case DRM_FORMAT_Y210:
#endif
#ifdef DRM_FORMAT_Y212
            case DRM_FORMAT_Y212:
#endif
#ifdef DRM_FORMAT_Y216
            case DRM_FORMAT_Y216:
#endif
#ifdef DRM_FORMAT_Y410
            case DRM_FORMAT_Y410:
#endif
#ifdef DRM_FORMAT_Y412
            case DRM_FORMAT_Y412:
#endif
#ifdef DRM_FORMAT_Y416
            case DRM_FORMAT_Y416:
#endif
#ifdef DRM_FORMAT_Q410
            case DRM_FORMAT_Q410:
#endif
#ifdef DRM_FORMAT_YUV420_10BIT
            case DRM_FORMAT_YUV420_10BIT:
#endif
                return true;
            default: return false;
        }
    }

    bool isDRMFormatYUV(uint32_t drmFormat) noexcept {
        if (isDRMFormatHighBitDepthYUV(drmFormat))
            return true;

        switch (drmFormat) {
            case DRM_FORMAT_NV12:
            case DRM_FORMAT_NV21:
            case DRM_FORMAT_NV16:
            case DRM_FORMAT_NV61:
            case DRM_FORMAT_NV24:
            case DRM_FORMAT_NV42:
            case DRM_FORMAT_YUV410:
            case DRM_FORMAT_YVU410:
            case DRM_FORMAT_YUV411:
            case DRM_FORMAT_YVU411:
            case DRM_FORMAT_YUV420:
            case DRM_FORMAT_YVU420:
            case DRM_FORMAT_YUV422:
            case DRM_FORMAT_YVU422:
            case DRM_FORMAT_YUV444:
            case DRM_FORMAT_YVU444:
            case DRM_FORMAT_YUYV:
            case DRM_FORMAT_YVYU:
            case DRM_FORMAT_UYVY:
            case DRM_FORMAT_VYUY:
            case DRM_FORMAT_AYUV:
#ifdef DRM_FORMAT_XYUV8888
            case DRM_FORMAT_XYUV8888:
#endif
#ifdef DRM_FORMAT_YUV420_8BIT
            case DRM_FORMAT_YUV420_8BIT:
#endif
#ifdef DRM_FORMAT_Q401
            case DRM_FORMAT_Q401:
#endif
                return true;
            default: return false;
        }
    }

    std::optional<uint32_t> selectDRMPlaneColorEncoding(uint32_t drmFormat, uint32_t width, uint32_t height, bool wideColorGamut, const SDRMPlaneExtProps& ext) noexcept {
        if (!ext.colorEncodingProp || !isDRMFormatYUV(drmFormat))
            return std::nullopt;

        if (isDRMFormatHighBitDepthYUV(drmFormat) || wideColorGamut) {
            if (ext.bt2020.has_value())
                return ext.bt2020;
            if (ext.bt709.has_value())
                return ext.bt709;
            return ext.bt601;
        }

        const bool isSD = width > 0 && height > 0 && width < 1280 && height < 720;
        if (isSD) {
            if (ext.bt601.has_value())
                return ext.bt601;
            if (ext.bt709.has_value())
                return ext.bt709;
            return ext.bt2020;
        }

        if (ext.bt709.has_value())
            return ext.bt709;
        if (ext.bt601.has_value())
            return ext.bt601;
        return ext.bt2020;
    }

    bool getDRMProp(int fd, uint32_t obj, uint32_t prop, uint64_t* ret) {
        drmModeObjectProperties* props = drmModeObjectGetProperties(fd, obj, DRM_MODE_OBJECT_ANY);
        if (!props)
            return false;

        bool found = false;

        for (uint32_t i = 0; i < props->count_props; ++i) {
            if (props->props[i] == prop) {
                *ret  = props->prop_values[i];
                found = true;
                break;
            }
        }

        drmModeFreeObjectProperties(props);
        return found;
    }

    void* getDRMPropBlob(int fd, uint32_t obj, uint32_t prop, size_t* ret_len) {
        uint64_t blob_id;
        if (!getDRMProp(fd, obj, prop, &blob_id))
            return nullptr;

        drmModePropertyBlobRes* blob = drmModeGetPropertyBlob(fd, blob_id);
        if (!blob)
            return nullptr;

        void* ptr = malloc(blob->length);
        if (!ptr) {
            drmModeFreePropertyBlob(blob);
            return nullptr;
        }

        memcpy(ptr, blob->data, blob->length);
        *ret_len = blob->length;

        drmModeFreePropertyBlob(blob);
        return ptr;
    }

    char* getDRMPropEnum(int fd, uint32_t obj, uint32_t prop_id) {
        uint64_t value;
        if (!getDRMProp(fd, obj, prop_id, &value))
            return nullptr;

        drmModePropertyRes* prop = drmModeGetProperty(fd, prop_id);
        if (!prop)
            return nullptr;

        char* str = nullptr;
        for (int i = 0; i < prop->count_enums; i++) {
            if (prop->enums[i].value == value) {
                str = strdup(prop->enums[i].name);
                break;
            }
        }

        drmModeFreeProperty(prop);

        return str;
    }

    bool introspectDRMPropRange(int fd, uint32_t prop_id, uint64_t* min, uint64_t* max) {
        drmModePropertyRes* prop = drmModeGetProperty(fd, prop_id);
        if (!prop)
            return false;

        if (drmModeGetPropertyType(prop) != DRM_MODE_PROP_RANGE) {
            drmModeFreeProperty(prop);
            return false;
        }

        if (prop->count_values != 2)
            abort();

        if (min != nullptr)
            *min = prop->values[0];
        if (max != nullptr)
            *max = prop->values[1];

        drmModeFreeProperty(prop);
        return true;
    }

};

#include "Props.hpp"
#include <drm_fourcc.h>

extern "C" {
#include <libseat.h>
#include <libudev.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
}

#include <atomic>
#include <cstring>

using namespace Aquamarine;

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

// Must stay strictly sorted in ASCII (strcmp) order for bsearch.
static const struct prop_info plane_info[] = {
#define INDEX(name) (offsetof(SDRMPlane::UDRMPlaneProps, values.name) / sizeof(uint32_t))
    {.name = "COLOR_ENCODING", .index = INDEX(color_encoding)},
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
    {.name = "IN_FORMATS_ASYNC", .index = INDEX(in_formats_async)},
    {.name = "SIZE_HINTS", .index = INDEX(size_hints)},
    {.name = "SRC_H", .index = INDEX(src_h)},
    {.name = "SRC_W", .index = INDEX(src_w)},
    {.name = "SRC_X", .index = INDEX(src_x)},
    {.name = "SRC_Y", .index = INDEX(src_y)},
    {.name = "alpha", .index = INDEX(alpha)},
    {.name = "pixel_blend_mode", .index = INDEX(pixel_blend_mode)},
    {.name = "rotation", .index = INDEX(rotation)},
    {.name = "type", .index = INDEX(type)},
    {.name = "zpos", .index = INDEX(zpos)},
#undef INDEX
};

static const struct prop_info colorrange_info[] = {
#define INDEX(name) (offsetof(SDRMPlane::UDRMPlaneColorRange, values.name) / sizeof(uint32_t))
    {.name = "YCbCr full range", .index = INDEX(Full_YCbCr)},
    {.name = "YCbCr limited range", .index = INDEX(Limited_YCbCr)},
#undef INDEX
};

namespace {
    std::atomic<const SDRMAtomicAddObserver*> gAtomicObserver{nullptr};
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

    void setDRMAtomicAddObserver(const SDRMAtomicAddObserver* observer) noexcept {
        gAtomicObserver.store(observer, std::memory_order_release);
    }

    void notifyDRMAtomicAdd(uint32_t objId, uint32_t propId, uint64_t val) noexcept {
        const auto* observer = gAtomicObserver.load(std::memory_order_acquire);
        if (observer && observer->fn)
            observer->fn(objId, propId, val, observer->userData);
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

    bool getDRMPlaneColorEncoding(int fd, uint32_t propId, SDRMPlane* out) {
        if (!out || !propId)
            return false;

        drmModePropertyRes* prop = drmModeGetProperty(fd, propId);
        if (!prop)
            return false;

        for (int i = 0; i < prop->count_enums; ++i) {
            if (strcmp(prop->enums[i].name, "ITU-R BT.601 YCbCr") == 0)
                out->colorEncoding.bt601 = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "ITU-R BT.709 YCbCr") == 0)
                out->colorEncoding.bt709 = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "ITU-R BT.2020 YCbCr") == 0)
                out->colorEncoding.bt2020 = static_cast<uint32_t>(prop->enums[i].value);
        }

        drmModeFreeProperty(prop);
        return true;
    }

    bool getDRMPlaneZpos(int fd, uint32_t planeId, uint32_t propId, SDRMPlane* out) {
        if (!out || !propId)
            return false;

        drmModePropertyRes* prop = drmModeGetProperty(fd, propId);
        if (!prop)
            return false;

        out->zpos.immutable = (prop->flags & DRM_MODE_PROP_IMMUTABLE) != 0;
        if (drmModeGetPropertyType(prop) == DRM_MODE_PROP_RANGE && prop->count_values >= 2) {
            out->zpos.min = prop->values[0];
            out->zpos.max = prop->values[1];
        }
        drmModeFreeProperty(prop);

        uint64_t initial = out->zpos.min;
        if (getDRMProp(fd, planeId, propId, &initial))
            out->zpos.initial = initial;
        else
            out->zpos.initial = out->zpos.min;

        return true;
    }

    bool getDRMPlaneAlpha(int fd, uint32_t propId, SDRMPlane* out) {
        if (!out || !propId)
            return false;

        drmModePropertyRes* prop = drmModeGetProperty(fd, propId);
        if (!prop)
            return false;

        if (drmModeGetPropertyType(prop) == DRM_MODE_PROP_RANGE && prop->count_values >= 2) {
            out->alpha.min = prop->values[0];
            out->alpha.max = prop->values[1];
        }
        drmModeFreeProperty(prop);
        return true;
    }

    bool getDRMPlanePixelBlendMode(int fd, uint32_t propId, SDRMPlane* out) {
        if (!out || !propId)
            return false;

        drmModePropertyRes* prop = drmModeGetProperty(fd, propId);
        if (!prop)
            return false;

        for (int i = 0; i < prop->count_enums; ++i) {
            if (strcmp(prop->enums[i].name, "None") == 0)
                out->pixelBlendMode.none = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "Pre-multiplied") == 0)
                out->pixelBlendMode.preMultiplied = static_cast<uint32_t>(prop->enums[i].value);
            else if (strcmp(prop->enums[i].name, "Coverage") == 0)
                out->pixelBlendMode.coverage = static_cast<uint32_t>(prop->enums[i].value);
        }

        drmModeFreeProperty(prop);
        return true;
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

    std::optional<uint32_t> selectDRMPlaneColorEncoding(uint32_t drmFormat, uint32_t width, uint32_t height, bool wideColorGamut, const SDRMPlane& plane) noexcept {
        if (!plane.props.values.color_encoding || !isDRMFormatYUV(drmFormat))
            return std::nullopt;

        if (isDRMFormatHighBitDepthYUV(drmFormat) || wideColorGamut) {
            if (plane.colorEncoding.bt2020.has_value())
                return plane.colorEncoding.bt2020;
            if (plane.colorEncoding.bt709.has_value())
                return plane.colorEncoding.bt709;
            return plane.colorEncoding.bt601;
        }

        const bool isSD = width > 0 && height > 0 && width < 1280 && height < 720;
        if (isSD) {
            if (plane.colorEncoding.bt601.has_value())
                return plane.colorEncoding.bt601;
            if (plane.colorEncoding.bt709.has_value())
                return plane.colorEncoding.bt709;
            return plane.colorEncoding.bt2020;
        }

        if (plane.colorEncoding.bt709.has_value())
            return plane.colorEncoding.bt709;
        if (plane.colorEncoding.bt601.has_value())
            return plane.colorEncoding.bt601;
        return plane.colorEncoding.bt2020;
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

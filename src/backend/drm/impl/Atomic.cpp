#include <aquamarine/backend/drm/Atomic.hpp>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <sys/mman.h>
#include <optional>
#include <sstream>
#include <unordered_set>
#include "Shared.hpp"
#include "../Props.hpp"
#include "../SyncDeadline.hpp"
#include "aquamarine/output/Output.hpp"

using namespace Aquamarine;
using namespace Hyprutils::Memory;
using namespace Hyprutils::Math;
#define SP CSharedPointer

namespace {
    uint32_t bufferDrmFormat(IBuffer* buffer) {
        if (!buffer)
            return DRM_FORMAT_INVALID;
        if (const auto dmabuf = buffer->dmabuf(); dmabuf.success)
            return dmabuf.format;
        if (const auto shm = buffer->shm(); shm.success)
            return shm.format;
        return DRM_FORMAT_INVALID;
    }

    std::optional<SPlaneBox> normalizedPrimaryBox(const std::optional<SPlaneBox>& box) {
        if (!box.has_value() || box->srcBox.empty() || box->dstBox.empty())
            return std::nullopt;
        return box;
    }

    bool boxHasFiniteCoords(const CBox& box) {
        return std::isfinite(box.x) && std::isfinite(box.y) && std::isfinite(box.w) && std::isfinite(box.h);
    }

    uint64_t toFixed16_16(double value) {
        if (!std::isfinite(value))
            return 0;
        const double scaled = value * 65536.0;
        if (!std::isfinite(scaled) || scaled <= 0.0)
            return 0;
        constexpr double MAX_VAL = static_cast<double>(std::numeric_limits<uint32_t>::max());
        if (scaled >= MAX_VAL)
            return std::numeric_limits<uint32_t>::max();
        return static_cast<uint64_t>(std::llround(scaled));
    }

    uint64_t toCrtcSigned(double value) {
        if (!std::isfinite(value))
            return 0;
        constexpr double MIN_VAL = static_cast<double>(std::numeric_limits<int32_t>::min());
        constexpr double MAX_VAL = static_cast<double>(std::numeric_limits<int32_t>::max());
        const double     clamped = std::clamp(value, MIN_VAL, MAX_VAL);
        const int64_t    rounded = std::clamp<int64_t>(std::llround(clamped), std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max());
        return static_cast<uint64_t>(rounded);
    }

    uint64_t toCrtcUnsigned(double value) {
        if (!std::isfinite(value) || value <= 0.0)
            return 0;
        constexpr double MAX_VAL = static_cast<double>(std::numeric_limits<int32_t>::max());
        if (value >= MAX_VAL)
            return static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
        return static_cast<uint64_t>(std::llround(value));
    }

    uint64_t encodePlaneAlpha(float opacity, uint64_t alphaMin, uint64_t alphaMax) {
        if (alphaMax <= alphaMin)
            return alphaMin;
        const double clamped = std::isfinite(opacity) ? std::clamp(static_cast<double>(opacity), 0.0, 1.0) : 1.0;
        return alphaMin + static_cast<uint64_t>(std::llround(clamped * static_cast<double>(alphaMax - alphaMin)));
    }

    void updatePrimaryPlaneCache(SDRMConnector& conn, uint32_t planeID, uint32_t crtcID, const SDRMConnectorCommitData& data, bool hadFbDamage) {
        if (!data.modeset && isDRMCursorOnlyCommit(data.committed))
            return;

        if (data.enabled && data.mainFB) {
            if (const auto BUFFER = data.mainFB->buffer.lock()) {
                conn.atomic.planeCached      = true;
                conn.atomic.planeID          = planeID;
                conn.atomic.planeCrtcID      = crtcID;
                conn.atomic.planeWidth       = sc<uint32_t>(BUFFER->size.x);
                conn.atomic.planeHeight      = sc<uint32_t>(BUFFER->size.y);
                conn.atomic.planeColorRange  = data.outputState.colorRange;
                conn.atomic.planeHasFbDamage = hadFbDamage;
                conn.atomic.planeFormat      = bufferDrmFormat(BUFFER.get());
                conn.atomic.planePrimaryBox  = normalizedPrimaryBox(data.primaryBox);
                return;
            }
        }
        conn.atomic.planeCached = false;
        conn.atomic.planeFormat.reset();
        conn.atomic.planePrimaryBox.reset();
    }
}

Aquamarine::CDRMAtomicRequest::CDRMAtomicRequest(Hyprutils::Memory::CWeakPointer<CDRMBackend> backend_) : backend(backend_), req(drmModeAtomicAlloc()) {
    if (!req)
        failed = true;
}

Aquamarine::CDRMAtomicRequest::~CDRMAtomicRequest() {
    if (req)
        drmModeAtomicFree(req);
    for (const auto& blob : borrowedModeBlobs) {
        destroyBlob(blob);
    }
}

// Restates every other enabled head at its current mode, so the kernel re-runs
// its global modeset check across all of them instead of only ours.
//
// Drivers that allocate display bandwidth or head resources globally (nvidia,
// and i915 via intel_bw_atomic_check) can reject a modeset that touches a single
// connector while the other heads stay pinned in their existing configuration,
// even when the very same end state commits fine if every head is modeset at
// once. That is how a 4K@240 DSC mode ends up EINVAL next to two 1080p heads
// while weston, which configures all outputs in one go, gets it. (see #7912)
//
// A fresh blob is required: handing the kernel the same blob id it already holds
// leaves mode_changed clear, so the driver never redoes the allocation.
// Returns false if there was nothing to restate.
bool Aquamarine::CDRMAtomicRequest::restateConnectors(SP<SDRMConnector> self) {
    if (failed)
        return false;

    bool any = false;

    for (const auto& c : backend->connectors) {
        if (c == self || !c->crtc || !c->output)
            continue;

        if (!c->output->enabledState)
            continue;

        drmModeModeInfo* current = c->getCurrentMode();
        if (!current)
            continue;

        // getCurrentMode hands back a malloc'd copy. Take it by value and release
        // it right away, so the early exits below don't each need their own free.
        const drmModeModeInfo mode = *current;
        free(current); // I know this and other will fail lint

        uint32_t blob = 0;
        if (drmModeCreatePropertyBlob(backend->gpu->fd, &mode, sizeof(mode), &blob)) {
            backend->log(AQ_LOG_ERROR, std::format("atomic drm request: failed to blob mode for {} while restating heads", c->szName));
            continue;
        }

        borrowedModeBlobs.emplace_back(blob);

        TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic drm request: restating head {} with blob {}", c->szName, blob)));

        add(c->crtc->id, c->crtc->props.values.mode_id, blob);
        add(c->crtc->id, c->crtc->props.values.active, 1);
        add(c->id, c->props.values.crtc_id, c->crtc->id);

        // A head that has not scanned out yet, or whose buffer is gone, has nothing to restate;
        // its existing plane state carries over untouched, which is what we want.
        const auto FRONT = c->crtc->primary ? c->crtc->primary->front : nullptr;
        if (FRONT && !FRONT->dead && !FRONT->buffer.expired()) {
            // planePropsImpl / planePropsBox rely on `conn` for per-connector state, so point
            // it at the head we are restating rather than ours.
            const auto saved = conn;
            conn             = c;
            const bool restateWcg = c->output && c->output->state && c->output->state->state().wideColorGamut;
            if (c->atomic.planePrimaryBox.has_value())
                planePropsBox(c->crtc->primary, FRONT, c->crtc->id, c->atomic.planePrimaryBox->srcBox, c->atomic.planePrimaryBox->dstBox, c->atomic.colorRange, restateWcg);
            else
                planePropsImpl(c->crtc->primary, FRONT, c->crtc->id, {}, c->atomic.colorRange, true, restateWcg);
            conn = saved;
        }

        any = true;
    }

    return any && !failed;
}

void Aquamarine::CDRMAtomicRequest::add(uint32_t id, uint32_t prop, uint64_t val) {
    if (failed)
        return;

    TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic drm request: adding id {} prop {} with value {}", id, prop, val)));

    if (id == 0 || prop == 0) {
        backend->log(AQ_LOG_ERROR, "atomic drm request: failed to add prop: id / prop == 0");
        return;
    }

    if (drmModeAtomicAddProperty(req, id, prop, val) < 0) {
        backend->log(AQ_LOG_ERROR, "atomic drm request: failed to add prop");
        failed = true;
        return;
    }

    notifyDRMAtomicAdd(id, prop, val);
}

bool Aquamarine::CDRMAtomicRequest::addRaw(uint32_t id, uint32_t prop, uint64_t val) noexcept {
    if (!req || !id || !prop)
        return false;

    return drmModeAtomicAddProperty(req, id, prop, val) >= 0;
}

CDRMAtomicRequest::SAsyncResult Aquamarine::CDRMAtomicRequest::submitAsync(int drmFD, uint32_t flags, uint64_t commitID) noexcept {
    const bool wantsFlipEvent = (flags & DRM_MODE_PAGE_FLIP_EVENT) != 0;
    if (!req || failed || drmFD < 0 || (wantsFlipEvent && !commitID))
        return {.submitted = false, .error = EINVAL};

    const auto RET = drmModeAtomicCommit(drmFD, req, flags, wantsFlipEvent ? rc<void*>(commitID) : nullptr);
    if (RET)
        return {.submitted = false, .error = RET == -1 ? errno : -RET};

    return {.submitted = true, .error = 0};
}

void Aquamarine::CDRMAtomicRequest::planeProps(Hyprutils::Memory::CSharedPointer<SDRMPlane> plane, Hyprutils::Memory::CSharedPointer<CDRMFB> fb, uint32_t crtc,
                                               Hyprutils::Math::Vector2D pos, eOutputColorRange colorRange) {
    const bool wcg = conn && conn->output && conn->output->state && conn->output->state->state().wideColorGamut;
    planePropsImpl(plane, fb, crtc, pos, colorRange, true, wcg);
}

void Aquamarine::CDRMAtomicRequest::emitPlaneFBAndColor(const Hyprutils::Memory::CSharedPointer<SDRMPlane>& plane, const Hyprutils::Memory::CSharedPointer<CDRMFB>& fb,
                                                        IBuffer* buffer, uint32_t crtc, eOutputColorRange colorRange, bool wideColorGamut) {
    add(plane->id, plane->props.values.fb_id, fb->id);
    add(plane->id, plane->props.values.crtc_id, crtc);

    const uint32_t bufferFormat = bufferDrmFormat(buffer);
    const bool     isYUV        = isDRMFormatYUV(bufferFormat);

    if (plane->props.values.color_range) {
        std::optional<uint32_t> rangeVal;
        switch (colorRange) {
            case AQ_OUTPUT_COLOR_RANGE_FULL: rangeVal = plane->colorRange.values.Full_YCbCr; break;
            case AQ_OUTPUT_COLOR_RANGE_LIMITED: rangeVal = plane->colorRange.values.Limited_YCbCr; break;
            case AQ_OUTPUT_COLOR_RANGE_AUTO:
                if (isYUV)
                    rangeVal = plane->colorRange.values.Limited_YCbCr;
                // https://github.com/NVIDIA/open-gpu-kernel-modules/discussions/1105
                else if (backend->gpuDriver() == AQ_BACKEND_GPU_DRIVER_NVIDIA)
                    rangeVal = plane->colorRange.values.Full_YCbCr;
                break;
        }
        if (rangeVal)
            add(plane->id, plane->props.values.color_range, *rangeVal);
    }

    if (isYUV && plane->props.values.color_encoding) {
        if (const auto enc = selectDRMPlaneColorEncoding(bufferFormat, sc<uint32_t>(buffer->size.x), sc<uint32_t>(buffer->size.y), wideColorGamut, *plane))
            add(plane->id, plane->props.values.color_encoding, *enc);
    }
}

void Aquamarine::CDRMAtomicRequest::planePropsImpl(Hyprutils::Memory::CSharedPointer<SDRMPlane> plane, Hyprutils::Memory::CSharedPointer<CDRMFB> fb, uint32_t crtc,
                                                   Hyprutils::Math::Vector2D pos, eOutputColorRange colorRange, bool emitPos, bool wideColorGamut) {

    if (failed)
        return;

    if (!fb || !crtc) {
        // Disable the plane
        TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic planeProps: disabling plane {}", plane->id)));
        add(plane->id, plane->props.values.fb_id, 0);
        add(plane->id, plane->props.values.crtc_id, 0);
        add(plane->id, plane->props.values.crtc_x, (uint64_t)(int64_t)pos.x);
        add(plane->id, plane->props.values.crtc_y, (uint64_t)(int64_t)pos.y);
        return;
    }

    const auto BUFFER = fb->buffer.lock();
    if (!BUFFER) {
        backend->log(AQ_LOG_ERROR, std::format("atomic planeProps: buffer for plane {} is gone", plane->id));
        failed = true;
        return;
    }

    TRACE(backend->log(AQ_LOG_TRACE,
                       std::format("atomic planeProps: prop blobs: src_x {}, src_y {}, src_w {}, src_h {}, crtc_w {}, crtc_h {}, fb_id {}, crtc_id {}", plane->props.values.src_x,
                                   plane->props.values.src_y, plane->props.values.src_w, plane->props.values.src_h, plane->props.values.crtc_w, plane->props.values.crtc_h,
                                   plane->props.values.fb_id, plane->props.values.crtc_id)));

    // src_ are 16.16 fixed point (lol)
    add(plane->id, plane->props.values.src_x, 0);
    add(plane->id, plane->props.values.src_y, 0);
    add(plane->id, plane->props.values.src_w, sc<uint64_t>(BUFFER->size.x) << 16U);
    add(plane->id, plane->props.values.src_h, sc<uint64_t>(BUFFER->size.y) << 16U);
    add(plane->id, plane->props.values.crtc_w, sc<uint32_t>(BUFFER->size.x));
    add(plane->id, plane->props.values.crtc_h, sc<uint32_t>(BUFFER->size.y));
    emitPlaneFBAndColor(plane, fb, BUFFER.get(), crtc, colorRange, wideColorGamut);

    if (emitPos)
        planePropsPos(plane, pos);
}

void Aquamarine::CDRMAtomicRequest::planePropsBox(Hyprutils::Memory::CSharedPointer<SDRMPlane> plane, Hyprutils::Memory::CSharedPointer<CDRMFB> fb, uint32_t crtc,
                                                  const Hyprutils::Math::CBox& srcBox, const Hyprutils::Math::CBox& dstBox, eOutputColorRange colorRange,
                                                  bool wideColorGamut) {
    if (failed)
        return;

    if (!fb || !crtc) {
        TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic planePropsBox: disabling plane {}", plane->id)));
        add(plane->id, plane->props.values.fb_id, 0);
        add(plane->id, plane->props.values.crtc_id, 0);
        return;
    }

    const auto BUFFER = fb->buffer.lock();
    if (!BUFFER) {
        backend->log(AQ_LOG_ERROR, std::format("atomic planePropsBox: buffer for plane {} is gone", plane->id));
        failed = true;
        return;
    }

    if (!boxHasFiniteCoords(srcBox) || !boxHasFiniteCoords(dstBox)) {
        backend->log(AQ_LOG_ERROR, std::format("atomic planePropsBox: non-finite box for plane {}", plane->id));
        failed = true;
        return;
    }

    const uint64_t srcX  = toFixed16_16(srcBox.x);
    const uint64_t srcY  = toFixed16_16(srcBox.y);
    const uint64_t srcW  = toFixed16_16(srcBox.w);
    const uint64_t srcH  = toFixed16_16(srcBox.h);
    const uint64_t crtcX = toCrtcSigned(dstBox.x);
    const uint64_t crtcY = toCrtcSigned(dstBox.y);
    const uint64_t crtcW = toCrtcUnsigned(dstBox.w);
    const uint64_t crtcH = toCrtcUnsigned(dstBox.h);

    if (srcW == 0 || srcH == 0 || crtcW == 0 || crtcH == 0) {
        backend->log(AQ_LOG_ERROR, std::format("atomic planePropsBox: degenerate box for plane {} (src {}x{}, crtc {}x{})", plane->id, srcW, srcH, crtcW, crtcH));
        failed = true;
        return;
    }

    add(plane->id, plane->props.values.src_x, srcX);
    add(plane->id, plane->props.values.src_y, srcY);
    add(plane->id, plane->props.values.src_w, srcW);
    add(plane->id, plane->props.values.src_h, srcH);
    add(plane->id, plane->props.values.crtc_x, crtcX);
    add(plane->id, plane->props.values.crtc_y, crtcY);
    add(plane->id, plane->props.values.crtc_w, crtcW);
    add(plane->id, plane->props.values.crtc_h, crtcH);
    emitPlaneFBAndColor(plane, fb, BUFFER.get(), crtc, colorRange, wideColorGamut);
}

void Aquamarine::CDRMAtomicRequest::planePropsPos(Hyprutils::Memory::CSharedPointer<SDRMPlane> plane, Hyprutils::Math::Vector2D pos) {

    if (failed)
        return;

    TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic planeProps: pos blobs: crtc_x {}, crtc_y {}", plane->props.values.crtc_x, plane->props.values.crtc_y)));

    add(plane->id, plane->props.values.crtc_x, (uint64_t)(int64_t)pos.x);
    add(plane->id, plane->props.values.crtc_y, (uint64_t)(int64_t)pos.y);
}

void Aquamarine::CDRMAtomicRequest::setConnector(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector) {
    conn = connector;
}

void Aquamarine::CDRMAtomicRequest::addConnector(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector, SDRMConnectorCommitData& data) {
    const auto& STATE  = data.outputState;
    const bool  enable = data.enabled && data.mainFB;

    TRACE(backend->log(AQ_LOG_TRACE,
                       std::format("atomic addConnector blobs: mode_id {}, active {}, crtc_id {}, link_status {}, content_type {}", connector->crtc->props.values.mode_id,
                                   connector->crtc->props.values.active, connector->props.values.crtc_id, connector->props.values.link_status,
                                   connector->props.values.content_type)));

    TRACE(backend->log(AQ_LOG_TRACE, std::format("atomic addConnector values: CRTC {}, mode {}", enable ? connector->crtc->id : 0, data.atomic.modeBlob)));

    conn = connector;

    // page-flips that don't change connector state must avoid touching connector_state
    // entirely, otherwise the kernel runs drm_atomic_helper_check_modeset every frame and
    // some displays (samsung HDMI TVs in particular) renegotiate the avi infoframe,
    // causing per-frame blanking. cache the last-applied values and only emit on a
    // modeset, on the first commit, or when a value actually changes. (see #265)
    const bool     forceConnProps = data.modeset || !connector->atomic.propsCached;
    const uint32_t newCrtcID      = enable ? connector->crtc->id : 0;
    uint64_t       newMaxBpc = 0, newColorspace = 0;
    uint16_t       newContentType = 0;
    bool           maxBpcEmitted  = false;

    if (enable) {
        bool modeDiffers = false;
        if (forceConnProps) {
            drmModeModeInfo* currentMode = connector->getCurrentMode();
            modeDiffers                  = true;
            if (currentMode) {
                modeDiffers = memcmp(currentMode, &data.modeInfo, sizeof(drmModeModeInfo)) != 0;
                free(currentMode);
            }

            if (modeDiffers)
                addConnectorModeset(connector, data);
        }

        // Setup HDR
        if (connector->props.values.max_bpc && connector->maxBpcBounds.at(0) && connector->maxBpcBounds.at(1) && !connector->maxBpcFailed) {
            // max_bpc should not follow the scanout buffer format, and should instead always follow what we set in monitor specific configs.
            // even when in DS, we should not change the max_bpc to 8, as this will cause a modeset / flicker when going in / out of DS.
            const uint64_t WANTED = STATE.maxBpc ? STATE.maxBpc : connector->maxBpcBounds.at(1);
            newMaxBpc             = std::clamp<uint64_t>(WANTED, connector->maxBpcBounds.at(0), connector->maxBpcBounds.at(1));

            // max_bpc is only an upper bound, and lowering it forces a full modeset on some drivers (i915).
            // Without a mode change, keep a higher value already in place, e.g. the firmware's on takeover.
            if (!modeDiffers) {
                uint64_t current = connector->atomic.maxBpc;
                if (!connector->atomic.propsCached && !getDRMProp(connector->backend->gpu->fd, connector->id, connector->props.values.max_bpc, &current))
                    current = 0;

                if (current > newMaxBpc && current <= connector->maxBpcBounds.at(1))
                    newMaxBpc = current;
            }

            if (forceConnProps || connector->atomic.maxBpc != newMaxBpc) {
                add(connector->id, connector->props.values.max_bpc, newMaxBpc);
                maxBpcEmitted = true;
            }
        }

        if (connector->props.values.Colorspace && connector->colorspace.values.BT2020_RGB) {
            newColorspace = STATE.wideColorGamut ? connector->colorspace.values.BT2020_RGB : connector->colorspace.values.Default;
            if (forceConnProps || connector->atomic.colorspace != newColorspace)
                add(connector->id, connector->props.values.Colorspace, newColorspace);
        }

        if (connector->props.values.hdr_output_metadata && data.atomic.hdrd)
            add(connector->id, connector->props.values.hdr_output_metadata, data.atomic.hdrBlob);
    } else
        addConnectorModeset(connector, data);

    addConnectorCursor(connector, data);

    if (forceConnProps || connector->atomic.crtcID != newCrtcID)
        add(connector->id, connector->props.values.crtc_id, newCrtcID);

    if (enable && connector->props.values.content_type) {
        newContentType = STATE.contentType;
        if (forceConnProps || connector->atomic.contentType != newContentType)
            add(connector->id, connector->props.values.content_type, newContentType);
    }

    data.atomic.maxBpc        = newMaxBpc;
    data.atomic.maxBpcEmitted = maxBpcEmitted;
    data.atomic.colorspace    = newColorspace;
    data.atomic.contentType   = newContentType;
    data.atomic.crtcID        = newCrtcID;

    if (forceConnProps || (enable != (connector->atomic.crtcID != 0)))
        add(connector->crtc->id, connector->crtc->props.values.active, enable);

    if (enable) {
        if (connector->output && connector->output->supportsExplicit && data.committed & COutputState::AQ_OUTPUT_STATE_EXPLICIT_OUT_FENCE)
            add(connector->crtc->id, connector->crtc->props.values.out_fence_ptr, (uintptr_t)&data.outputState.explicitOutFence);

        if (connector->crtc->props.values.gamma_lut && data.atomic.gammad)
            add(connector->crtc->id, connector->crtc->props.values.gamma_lut, data.atomic.gammaLut);

        if (connector->crtc->props.values.degamma_lut && data.atomic.degammad)
            add(connector->crtc->id, connector->crtc->props.values.degamma_lut, data.atomic.degammaLut);

        if (connector->crtc->props.values.ctm && data.atomic.ctmd)
            add(connector->crtc->id, connector->crtc->props.values.ctm, data.atomic.ctmBlob);

        const bool CURSOR_ONLY_COMMIT = !forceConnProps && isDRMCursorOnlyCommit(data.committed);

        if (!CURSOR_ONLY_COMMIT) {
            if (connector->crtc->props.values.vrr_enabled && (forceConnProps || connector->atomic.vrrEnabled != STATE.adaptiveSync))
                add(connector->crtc->id, connector->crtc->props.values.vrr_enabled, (uint64_t)STATE.adaptiveSync);

            const auto primaryBox = normalizedPrimaryBox(data.primaryBox);

            bool       planeStaticCached = false;
            bool       prevHasFbDamage   = true;
            if (!forceConnProps && connector->atomic.planeCached && data.mainFB && connector->crtc->primary) {
                if (const auto BUFFER = data.mainFB->buffer.lock()) {
                    const uint32_t w             = sc<uint32_t>(BUFFER->size.x);
                    const uint32_t h             = sc<uint32_t>(BUFFER->size.y);
                    const uint32_t currentFormat = bufferDrmFormat(BUFFER.get());
                    if (connector->atomic.planeID == connector->crtc->primary->id && connector->atomic.planeCrtcID == connector->crtc->id && connector->atomic.planeWidth == w &&
                        connector->atomic.planeHeight == h && connector->atomic.planeColorRange == STATE.colorRange && connector->atomic.planeFormat.has_value() &&
                        *connector->atomic.planeFormat == currentFormat && connector->atomic.planePrimaryBox == primaryBox) {
                        planeStaticCached = true;
                        prevHasFbDamage   = connector->atomic.planeHasFbDamage;
                    }
                }
            }

            if (planeStaticCached)
                add(connector->crtc->primary->id, connector->crtc->primary->props.values.fb_id, data.mainFB->id);
            else if (primaryBox.has_value())
                planePropsBox(connector->crtc->primary, data.mainFB, connector->crtc->id, primaryBox->srcBox, primaryBox->dstBox, STATE.colorRange, STATE.wideColorGamut);
            else
                planePropsImpl(connector->crtc->primary, data.mainFB, connector->crtc->id, {}, STATE.colorRange, true, STATE.wideColorGamut);

            auto attachPlaneInFence = [&](const SP<SDRMPlane>& plane, const SP<CDRMFB>& fb, int32_t inFenceFd, bool allowExplicitFence) {
                if (allowExplicitFence && inFenceFd >= 0 && plane->props.values.in_fence_fd) {
                    add(plane->id, plane->props.values.in_fence_fd, inFenceFd);
                    if (!data.test && connector->output) {
                        const auto target = data.targetPresentation.has_value() ? data.targetPresentation : connector->output->nextVBlank();
                        if (target.has_value())
                            DRMUtil::setSyncDeadlineFd(inFenceFd, DRMUtil::syncDeadlineForTarget(*target, data.modeInfo));
                    }
                } else if (!data.test && fb && connector->output) {
                    if (const auto BUFFER = fb->buffer.lock()) {
                        const auto target = data.targetPresentation.has_value() ? data.targetPresentation : connector->output->nextVBlank();
                        if (target.has_value())
                            DRMUtil::setSyncDeadline(BUFFER.get(), DRMUtil::syncDeadlineForTarget(*target, data.modeInfo));
                    }
                }
            };

            const bool primaryExplicit =
                connector->output && connector->output->supportsExplicit && (data.committed & COutputState::AQ_OUTPUT_STATE_EXPLICIT_IN_FENCE);
            attachPlaneInFence(connector->crtc->primary, data.mainFB, STATE.explicitInFence, primaryExplicit);

            if (connector->crtc->primary->props.values.fb_damage_clips && (forceConnProps || data.atomic.fbDamage != 0 || prevHasFbDamage))
                add(connector->crtc->primary->id, connector->crtc->primary->props.values.fb_damage_clips, data.atomic.fbDamage);

            const uint64_t primaryZpos = drmPrimaryZpos(connector->crtc.get());

            std::unordered_set<uint32_t> usedOverlayPlaneIDs;
            for (size_t idx = 0; idx < data.overlays.size(); ++idx) {
                const auto& ov = data.overlays[idx];
                if (!ov.plane || !ov.fb)
                    continue;

                usedOverlayPlaneIDs.emplace(ov.plane->id);
                planePropsBox(ov.plane, ov.fb, connector->crtc->id, ov.srcBox, ov.dstBox, ov.colorRange, STATE.wideColorGamut);

                const bool overlayExplicit = !connector->output || connector->output->supportsExplicit;
                attachPlaneInFence(ov.plane, ov.fb, ov.explicitInFence, overlayExplicit);

                if (ov.plane->props.values.zpos && !ov.plane->zpos.immutable) {
                    const uint64_t desiredZpos = ov.zpos > 0 ? std::max<uint64_t>(static_cast<uint64_t>(ov.zpos), primaryZpos + 1) : (primaryZpos + 1 + idx);
                    const uint64_t clampedZpos =
                        (ov.plane->zpos.max >= ov.plane->zpos.min) ? std::clamp<uint64_t>(desiredZpos, ov.plane->zpos.min, ov.plane->zpos.max) : desiredZpos;
                    add(ov.plane->id, ov.plane->props.values.zpos, clampedZpos);
                }
                if (ov.plane->props.values.alpha && (ov.opacity < 1.F || ov.plane->alpha.dirty))
                    add(ov.plane->id, ov.plane->props.values.alpha, encodePlaneAlpha(ov.opacity, ov.plane->alpha.min, ov.plane->alpha.max));
            }

            if (!usedOverlayPlaneIDs.empty() && connector->crtc->primary && connector->crtc->primary->props.values.zpos && !connector->crtc->primary->zpos.immutable)
                add(connector->crtc->primary->id, connector->crtc->primary->props.values.zpos, primaryZpos);

            for (const auto& slot : connector->overlaySlots) {
                if (!slot.plane || usedOverlayPlaneIDs.contains(slot.plane->id))
                    continue;
                add(slot.plane->id, slot.plane->props.values.fb_id, 0);
                add(slot.plane->id, slot.plane->props.values.crtc_id, 0);
            }
        }
    } else {
        planeProps(connector->crtc->primary, nullptr, 0, {});
        for (const auto& slot : connector->overlaySlots) {
            if (!slot.plane)
                continue;
            add(slot.plane->id, slot.plane->props.values.fb_id, 0);
            add(slot.plane->id, slot.plane->props.values.crtc_id, 0);
        }
    }
}

void Aquamarine::CDRMAtomicRequest::addConnectorModeset(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector, SDRMConnectorCommitData& data) {
    if (!data.modeset)
        return;

    const bool enable = data.enabled && data.mainFB;

    data.atomic.blobbed = true;

    if (enable) {
        add(connector->crtc->id, connector->crtc->props.values.mode_id, data.atomic.modeBlob);
        if (connector->props.values.link_status)
            add(connector->id, connector->props.values.link_status, DRM_MODE_LINK_STATUS_GOOD);
    } else
        add(connector->crtc->id, connector->crtc->props.values.mode_id, data.atomic.modeBlob);
}

void Aquamarine::CDRMAtomicRequest::addConnectorCursor(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector, SDRMConnectorCommitData& data) {
    if (!connector->crtc->cursor)
        return;

    const bool enable = data.enabled && data.mainFB;

    if (enable) {
        if (data.committed & COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE || data.committed & COutputState::AQ_OUTPUT_STATE_CURSOR_POS) {
            const bool deferCursorPos = data.deferCursorPos;
            TRACE(backend->log(AQ_LOG_TRACE, data.committed & COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE ? "atomic addConnector cursor shape" : "atomic addConnector cursor pos"));
            if (data.committed & COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE) {
                if (!data.cursorVisible)
                    planeProps(connector->crtc->cursor, nullptr, 0, {});
                else
                    planePropsImpl(connector->crtc->cursor, data.cursorFB, connector->crtc->id, data.cursorPos - data.cursorHotspot, AQ_OUTPUT_COLOR_RANGE_AUTO,
                                   !deferCursorPos, data.outputState.wideColorGamut);
            } else if (data.cursorVisible && !deferCursorPos)
                planePropsPos(connector->crtc->cursor, data.cursorPos - data.cursorHotspot);
        }
    } else
        planeProps(connector->crtc->cursor, nullptr, 0, {});
}

bool Aquamarine::CDRMAtomicRequest::commit(uint32_t flagssss) {
    static auto flagsToStr = [](uint32_t flags) {
        std::ostringstream result;
        if (flags & DRM_MODE_ATOMIC_ALLOW_MODESET)
            result << "ATOMIC_ALLOW_MODESET ";
        if (flags & DRM_MODE_ATOMIC_NONBLOCK)
            result << "ATOMIC_NONBLOCK ";
        if (flags & DRM_MODE_ATOMIC_TEST_ONLY)
            result << "ATOMIC_TEST_ONLY ";
        if (flags & DRM_MODE_PAGE_FLIP_EVENT)
            result << "PAGE_FLIP_EVENT ";
        if (flags & DRM_MODE_PAGE_FLIP_ASYNC)
            result << "PAGE_FLIP_ASYNC ";
        if (flags & (~DRM_MODE_ATOMIC_FLAGS))
            result << " + invalid...";
        return result.str();
    };

    if (failed) {
        backend->log((flagssss & DRM_MODE_ATOMIC_TEST_ONLY) ? AQ_LOG_DEBUG : AQ_LOG_ERROR, std::format("atomic drm request: failed to commit, failed flag set to true"));
        return false;
    }

    // a test never flips.
    const bool WANTSFLIP = conn && conn->crtc && (flagssss & DRM_MODE_PAGE_FLIP_EVENT) && !(flagssss & DRM_MODE_ATOMIC_TEST_ONLY);
    const auto FLIPID    = WANTSFLIP ? conn->crtc->armPageFlip(conn, flagssss & DRM_MODE_PAGE_FLIP_ASYNC) : uintptr_t{0};

    if (auto ret = drmModeAtomicCommit(backend->gpu->fd, req, flagssss, rc<void*>(FLIPID)); ret) {
        const int  err            = ret == -1 ? errno : -ret;
        const bool isQuietFailure = (flagssss & DRM_MODE_ATOMIC_TEST_ONLY) || (err == EBUSY && (flagssss & DRM_MODE_ATOMIC_NONBLOCK) && !(flagssss & DRM_MODE_PAGE_FLIP_EVENT));
        backend->log(isQuietFailure ? AQ_LOG_DEBUG : AQ_LOG_ERROR,
                     std::format("atomic drm request: failed to commit: {}, flags: {}", strerror(err), flagsToStr(flagssss)));

        if (WANTSFLIP)
            conn->crtc->disarmPageFlip();

        return false;
    }

    if (WANTSFLIP)
        conn->sched.onFrameSubmitted();

    return true;
}

void Aquamarine::CDRMAtomicRequest::destroyBlob(uint32_t id) {
    if (!id)
        return;

    if (drmModeDestroyPropertyBlob(backend->gpu->fd, id))
        backend->log(AQ_LOG_ERROR, "atomic drm request: failed to destroy a blob");
}

void Aquamarine::CDRMAtomicRequest::commitBlob(uint32_t* current, uint32_t next) {
    if (*current == next)
        return;
    destroyBlob(*current);
    *current = next;
}

void Aquamarine::CDRMAtomicRequest::rollbackBlob(uint32_t* current, uint32_t next) {
    if (*current == next)
        return;
    destroyBlob(next);
}

void Aquamarine::CDRMAtomicRequest::rollback(SDRMConnectorCommitData& data) {
    if (!conn)
        return;

    conn->crtc->atomic.ownModeID = true;
    if (data.atomic.blobbed)
        rollbackBlob(&conn->crtc->atomic.modeID, data.atomic.modeBlob);
    rollbackBlob(&conn->crtc->atomic.gammaLut, data.atomic.gammaLut);
    rollbackBlob(&conn->crtc->atomic.ctm, data.atomic.ctmBlob);
    rollbackBlob(&conn->crtc->atomic.hdr, data.atomic.hdrBlob);
    destroyBlob(data.atomic.fbDamage);
    conn->atomic.planeCached = false;
    conn->atomic.planeFormat.reset();
    conn->atomic.planePrimaryBox.reset();
}

void Aquamarine::CDRMAtomicRequest::cleanupTest(SDRMConnectorCommitData& data) {
    destroyBlob(data.atomic.modeBlob);
    destroyBlob(data.atomic.gammaLut);
    destroyBlob(data.atomic.degammaLut);
    destroyBlob(data.atomic.ctmBlob);
    destroyBlob(data.atomic.hdrBlob);
    destroyBlob(data.atomic.fbDamage);
    data.atomic = {};
}

int Aquamarine::CDRMAtomicRequest::propertyCount() const noexcept {
    return req ? drmModeAtomicGetCursor(req) : 0;
}

void Aquamarine::CDRMAtomicRequest::apply(SDRMConnectorCommitData& data) {
    if (!conn)
        return;

    if (!conn->crtc->atomic.ownModeID)
        conn->crtc->atomic.modeID = 0;

    conn->crtc->atomic.ownModeID = true;
    if (data.atomic.blobbed)
        commitBlob(&conn->crtc->atomic.modeID, data.atomic.modeBlob);
    commitBlob(&conn->crtc->atomic.gammaLut, data.atomic.gammaLut);
    commitBlob(&conn->crtc->atomic.ctm, data.atomic.ctmBlob);
    commitBlob(&conn->crtc->atomic.hdr, data.atomic.hdrBlob);
    const bool hadFbDamage = data.atomic.fbDamage != 0;
    destroyBlob(data.atomic.fbDamage);

    if (data.test)
        return;

    conn->atomic.maxBpc      = data.atomic.maxBpc;
    conn->atomic.colorspace  = data.atomic.colorspace;
    conn->atomic.contentType = data.atomic.contentType;
    conn->atomic.crtcID      = data.atomic.crtcID;
    conn->atomic.propsCached = true;
    conn->atomic.colorRange  = data.outputState.colorRange;
    conn->atomic.vrrEnabled  = data.enabled && data.mainFB && data.outputState.adaptiveSync;
    if (conn->output)
        conn->output->vrrActive = conn->atomic.vrrEnabled;
    if (data.atomic.ctmd)
        conn->crtc->atomic.ctmStateKnown = true;
    if (conn->crtc && conn->crtc->primary)
        updatePrimaryPlaneCache(*conn, conn->crtc->primary->id, conn->crtc->id, data, hadFbDamage);
}

Aquamarine::CDRMAtomicImpl::CDRMAtomicImpl(Hyprutils::Memory::CSharedPointer<CDRMBackend> backend_) : backend(backend_) {
    ;
}

CUniquePointer<CDRMAtomicRequest> Aquamarine::CDRMAtomicImpl::prepareAsync(SP<SDRMConnector> connector, SDRMConnectorCommitData& data, uint32_t& flags) {
    if (!prepareConnector(connector, data))
        return nullptr;

    auto request = makeUnique<CDRMAtomicRequest>(backend);
    request->addConnector(connector, data);

    flags = data.flags | DRM_MODE_ATOMIC_NONBLOCK;
    if (request->failed) {
        request->rollback(data);
        return nullptr;
    }

    return request;
}

bool Aquamarine::CDRMAtomicImpl::prepareConnector(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector, SDRMConnectorCommitData& data) {
    const auto& STATE  = data.outputState;
    const bool  enable = data.enabled;
    const auto& MODE   = STATE.mode ? STATE.mode : STATE.customMode;

    if (data.modeset) {
        if (!enable)
            data.atomic.modeBlob = 0;
        else {
            if (drmModeCreatePropertyBlob(connector->backend->gpu->fd, &data.modeInfo, sizeof(drmModeModeInfo), &data.atomic.modeBlob)) {
                connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to create a modeset blob");
                return false;
            }

            TRACE(connector->backend->log(AQ_LOG_TRACE,
                                          std::format("Connector blob id {}: clock {}, {}x{}, vrefresh {}, name: {}", data.atomic.modeBlob, data.modeInfo.clock,
                                                      data.modeInfo.hdisplay, data.modeInfo.vdisplay, data.modeInfo.vrefresh, data.modeInfo.name)));
        }
    }

    auto prepareGammaBlob = [connector](uint32_t prop, const std::vector<uint16_t>& gammaLut, uint32_t* blobId) -> bool {
        if (!prop) // TODO: allow this with legacy gamma, perhaps.
            connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to commit gamma: no gamma_lut prop");
        else if (gammaLut.empty()) {
            *blobId = 0;
            return true;
        } else {
            std::vector<drm_color_lut> lut;
            lut.resize(gammaLut.size() / 3); // [r,g,b]+

            for (size_t i = 0; i < lut.size(); ++i) {
                lut.at(i).red      = gammaLut.at(i * 3 + 0);
                lut.at(i).green    = gammaLut.at(i * 3 + 1);
                lut.at(i).blue     = gammaLut.at(i * 3 + 2);
                lut.at(i).reserved = 0;
            }

            if (drmModeCreatePropertyBlob(connector->backend->gpu->fd, lut.data(), lut.size() * sizeof(drm_color_lut), blobId)) {
                connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to create a gamma blob");
                *blobId = 0;
            } else
                return true;
        }

        return false;
    };

    // re-send gamma/degamma on modeset so a previous compositor's lut does not
    // bleed into our session. an empty STATE.gammaLut produces a zero blob, which
    // clears the kernel state. only ride the modeset path when the prop actually
    // exists, otherwise we'd log a spurious "no gamma_lut prop" error per modeset.
    // (see #127)
    if ((data.modeset && connector->crtc->props.values.gamma_lut) || (data.committed & COutputState::AQ_OUTPUT_STATE_GAMMA_LUT))
        data.atomic.gammad = prepareGammaBlob(connector->crtc->props.values.gamma_lut, STATE.gammaLut, &data.atomic.gammaLut);

    if ((data.modeset && connector->crtc->props.values.degamma_lut) || (data.committed & COutputState::AQ_OUTPUT_STATE_DEGAMMA_LUT))
        data.atomic.degammad = prepareGammaBlob(connector->crtc->props.values.degamma_lut, STATE.degammaLut, &data.atomic.degammaLut);

    if (data.ctm.has_value()) {
        if (!connector->crtc->props.values.ctm)
            connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to commit ctm: no ctm prop support");
        else {
            static auto doubleToS3132Fixed = [](const double val) -> uint64_t {
                const uint64_t result = std::abs(val) * (1ULL << 32);
                if (val < 0)
                    return result | 1ULL << 63;
                return result;
            };

            drm_color_ctm ctm = {0};
            for (size_t i = 0; i < 9; ++i) {
                ctm.matrix[i] = doubleToS3132Fixed(data.ctm->getMatrix()[i]);
            }

            if (drmModeCreatePropertyBlob(connector->backend->gpu->fd, &ctm, sizeof(drm_color_ctm), &data.atomic.ctmBlob)) {
                connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to create a ctm blob");
                data.atomic.ctmBlob = 0;
            } else
                data.atomic.ctmd = true;
        }
    }

    if ((data.modeset || (data.committed & COutputState::AQ_OUTPUT_STATE_HDR)) && data.hdrMetadata.has_value()) {
        if (!connector->props.values.hdr_output_metadata)
            connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to commit hdr metadata: no HDR_OUTPUT_METADATA prop support");
        else {
            const bool validHDR = data.hdrMetadata->hdmi_metadata_type1.eotf != 0 || data.hdrMetadata->hdmi_metadata_type1.max_display_mastering_luminance != 0;
            if (!validHDR) {
                data.atomic.hdrBlob = 0;
                data.atomic.hdrd    = true;
            } else if (drmModeCreatePropertyBlob(connector->backend->gpu->fd, &data.hdrMetadata.value(), sizeof(hdr_output_metadata), &data.atomic.hdrBlob)) {
                connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to create a hdr metadata blob");
                data.atomic.hdrBlob = 0;
                data.atomic.hdrd    = false;
            } else {
                data.atomic.hdrd = true;
                TRACE(connector->backend->backend->log(
                    AQ_LOG_TRACE,
                    std::format("atomic drm: setting hdr min {}, max {}, avg {}, content {}, primaries {},{} {},{} {},{} {},{}",
                                data.hdrMetadata->hdmi_metadata_type1.min_display_mastering_luminance, data.hdrMetadata->hdmi_metadata_type1.max_display_mastering_luminance,
                                data.hdrMetadata->hdmi_metadata_type1.max_fall, data.hdrMetadata->hdmi_metadata_type1.max_cll,
                                data.hdrMetadata->hdmi_metadata_type1.display_primaries[0].x, data.hdrMetadata->hdmi_metadata_type1.display_primaries[0].y,
                                data.hdrMetadata->hdmi_metadata_type1.display_primaries[1].x, data.hdrMetadata->hdmi_metadata_type1.display_primaries[1].y,
                                data.hdrMetadata->hdmi_metadata_type1.display_primaries[2].x, data.hdrMetadata->hdmi_metadata_type1.display_primaries[2].y,
                                data.hdrMetadata->hdmi_metadata_type1.display_primaries[0].x, data.hdrMetadata->hdmi_metadata_type1.white_point.x,
                                data.hdrMetadata->hdmi_metadata_type1.white_point.y)));
            }
        }
    }

    if ((data.committed & COutputState::AQ_OUTPUT_STATE_DAMAGE) && connector->crtc->primary->props.values.fb_damage_clips && MODE) {
        if (data.damage.empty())
            data.atomic.fbDamage = 0;
        else {
            const auto CLIP_SIZE = (data.mainFB && data.mainFB->buffer) ? data.mainFB->buffer->size : MODE->pixelSize;
            TRACE(connector->backend->backend->log(AQ_LOG_TRACE, std::format("atomic drm: clipping damage to pixel size {}", CLIP_SIZE)));
            std::vector<pixman_box32_t> rects = data.damage.copy().intersect(CBox{{}, CLIP_SIZE}).getRects();
            const bool fullPlane = rects.size() == 1 && rects[0].x1 <= 0 && rects[0].y1 <= 0 && rects[0].x2 >= sc<int32_t>(CLIP_SIZE.x) && rects[0].y2 >= sc<int32_t>(CLIP_SIZE.y);
            if (rects.empty() || fullPlane)
                data.atomic.fbDamage = 0;
            else if (drmModeCreatePropertyBlob(connector->backend->gpu->fd, rects.data(), sizeof(pixman_box32_t) * rects.size(), &data.atomic.fbDamage)) {
                connector->backend->backend->log(AQ_LOG_ERROR, "atomic drm: failed to create a damage blob");
                return false;
            }
        }
    }

    return true;
}

bool Aquamarine::CDRMAtomicImpl::commit(Hyprutils::Memory::CSharedPointer<SDRMConnector> connector, SDRMConnectorCommitData& data) {
    if (!prepareConnector(connector, data))
        return false;

    CDRMAtomicRequest request(backend);

    request.addConnector(connector, data);

    uint32_t flags = data.flags;
    if (data.test)
        flags |= DRM_MODE_ATOMIC_TEST_ONLY;
    if (data.modeset)
        flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
    if ((!data.blocking || data.test) && !data.modeset)
        flags |= DRM_MODE_ATOMIC_NONBLOCK;

    bool                             ok = request.commit(flags);
    std::optional<CDRMAtomicRequest> retry;

    // If the commit failed and max_bpc was actually emitted in this request, retry
    // without it. Some drivers (notably amdgpu on eDP panels) reject atomic commits
    // that touch max_bpc. Gate on maxBpcEmitted rather than the staged maxBpc value:
    // on cached page-flips max_bpc is skipped when unchanged, so an unrelated atomic
    // failure must not be misattributed to max_bpc and permanently latch maxBpcFailed.
    if (!ok && data.atomic.maxBpcEmitted && !connector->maxBpcFailed) {
        connector->backend->backend->log(AQ_LOG_WARNING, "drm: atomic commit failed with max_bpc set, retrying without max_bpc");

        // Reuse the staged blobs; rolling back the original request here would
        // destroy them before the retry can submit them. Latch the workaround
        // only if dropping max_bpc actually helps.
        connector->maxBpcFailed = true;
        retry.emplace(backend);
        retry->addConnector(connector, data);
        ok = retry->commit(flags);
        if (!ok)
            connector->maxBpcFailed = false;
    } else if (!ok && data.modeset) {
        // Display resources are allocated globally, so retry with every head
        // restated before letting the caller fall back to a lesser mode.
        retry.emplace(backend);
        retry->addConnector(connector, data);
        if (retry->restateConnectors(connector)) {
            ok = retry->commit(flags);
            if (ok)
                backend->log(AQ_LOG_DEBUG,
                             std::format("atomic drm: {} modeset only passed with every head restated; the driver would not "
                                         "re-allocate for a single connector",
                                         connector->szName));
        }

        if (!ok)
            retry.reset();
    }

    auto& completed = retry ? *retry : request;
    if (data.test)
        completed.cleanupTest(data);
    else if (ok)
        completed.apply(data);
    else
        completed.rollback(data);

    return ok;
}

bool Aquamarine::CDRMAtomicImpl::reset() {
    CDRMAtomicRequest request(backend);

    for (auto const& crtc : backend->crtcs) {
        request.add(crtc->id, crtc->props.values.mode_id, 0);
        request.add(crtc->id, crtc->props.values.active, 0);
    }

    for (auto const& conn : backend->connectors) {
        request.add(conn->id, conn->props.values.crtc_id, 0);
    }

    for (auto const& plane : backend->planes) {
        request.planeProps(plane, nullptr, 0, {});
    }

    const bool ok = request.commit(DRM_MODE_ATOMIC_ALLOW_MODESET);
    if (ok) {
        for (auto const& crtc : backend->crtcs) {
            crtc->atomic.ctmStateKnown = false;
        }
        for (auto const& conn : backend->connectors) {
            conn->atomic.propsCached = false;
            conn->atomic.planeCached = false;
            conn->atomic.planeFormat.reset();
            conn->atomic.planePrimaryBox.reset();
        }
    }

    return ok;
}

bool Aquamarine::CDRMAtomicImpl::moveCursor(SP<SDRMConnector> connector, bool skipSchedule) {
    if (!connector->output->cursorVisible || !connector->output->state->state().enabled || !connector->crtc || !connector->crtc->cursor)
        return true;

    if (!skipSchedule) {
        TRACE(connector->backend->log(AQ_LOG_TRACE, "atomic moveCursor"));
        connector->output->scheduleFrame(IOutput::AQ_SCHEDULE_CURSOR_MOVE);
    }

    return true;
}

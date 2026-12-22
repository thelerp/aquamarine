#include <aquamarine/output/Output.hpp>
#include "Shared.hpp"

#include <bit>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

using namespace Aquamarine;

Aquamarine::IOutput::~IOutput() {
    events.destroy.emit();
}

Hyprutils::Memory::CSharedPointer<SOutputMode> Aquamarine::IOutput::preferredMode() {
    for (auto const& m : modes) {
        if (m->preferred)
            return m;
    }

    return nullptr;
}

uint32_t Aquamarine::IOutput::commitCapabilities() const {
    return 0;
}

Aquamarine::IOutput::SCommitSubmission Aquamarine::IOutput::commitAsync(const SCommitOptions& options) {
    return {
        .error = ENOTSUP,
    };
}

void Aquamarine::IOutput::moveCursor(const Hyprutils::Math::Vector2D& coord, bool skipSchedule) {
    ;
}

bool Aquamarine::IOutput::setCursor(Hyprutils::Memory::CSharedPointer<IBuffer> buffer, const Hyprutils::Math::Vector2D& hotspot) {
    return false;
}

void Aquamarine::IOutput::setCursorVisible(bool visible) {
    ;
}

bool Aquamarine::IOutput::hasCursorPlane() const {
    return false;
}

void Aquamarine::IOutput::scheduleFrame(const scheduleFrameReason reason) {
    ;
}

Hyprutils::Math::Vector2D Aquamarine::IOutput::cursorPlaneSize() {
    return {}; // error
}

const Aquamarine::SCursorPlaneSizeHints& Aquamarine::IOutput::cursorPlaneSizeHints() const {
    static const SCursorPlaneSizeHints EMPTY;
    return EMPTY;
}

std::optional<std::chrono::steady_clock::time_point> Aquamarine::IOutput::nextVBlank() const {
    return std::nullopt;
}

size_t Aquamarine::IOutput::getGammaSize() {
    return 0;
}

size_t Aquamarine::IOutput::getDeGammaSize() {
    return 0;
}

bool Aquamarine::IOutput::destroy() {
    return false;
}

bool Aquamarine::IOutput::hasOverlayPlanes() const {
    return false;
}

std::vector<SDRMFormat> Aquamarine::IOutput::getOverlayFormats() const {
    return {};
}

Aquamarine::COutputState::~COutputState() {
    if (internalState.explicitOutFence >= 0) {
        close(internalState.explicitOutFence);
        internalState.explicitOutFence = -1;
    }
}

Aquamarine::COutputState::CSnapshot::CSnapshot(const COutputState* owner, const SInternalState& state, const std::array<uint64_t, 17>& generations) :
    m_owner(owner), m_state(state), m_generations(generations), m_overlayGeneration(owner ? owner->overlayGeneration : 0) {
    m_state.explicitOutFence = -1;

    if ((m_state.committed & AQ_OUTPUT_STATE_EXPLICIT_IN_FENCE) && m_state.explicitInFence >= 0) {
        const int DUPLICATED_FD = fcntl(m_state.explicitInFence, F_DUPFD_CLOEXEC, 0);
        if (DUPLICATED_FD < 0) {
            m_error                 = errno;
            m_state.explicitInFence = -1;
        } else {
            m_explicitInFence       = Hyprutils::OS::CFileDescriptor{DUPLICATED_FD};
            m_state.explicitInFence = m_explicitInFence.get();
        }
    }

    const bool fencesFresh = owner ? owner->overlayFencesFresh : false;
    for (auto& overlay : m_state.overlayPlanes) {
        if (!fencesFresh || overlay.explicitInFence < 0) {
            overlay.explicitInFence = -1;
            continue;
        }

        const int DUPLICATED_FD = fcntl(overlay.explicitInFence, F_DUPFD_CLOEXEC, 0);
        if (DUPLICATED_FD < 0) {
            if (!m_error)
                m_error = errno;
            overlay.explicitInFence = -1;
            continue;
        }

        m_overlayInFences.emplace_back(DUPLICATED_FD);
        overlay.explicitInFence = m_overlayInFences.back().get();
    }
}

Aquamarine::COutputState::CSnapshot::CSnapshot(CSnapshot&& other) noexcept :
    m_owner(other.m_owner), m_state(std::move(other.m_state)), m_generations(other.m_generations), m_explicitInFence(std::move(other.m_explicitInFence)),
    m_overlayInFences(std::move(other.m_overlayInFences)), m_overlayGeneration(other.m_overlayGeneration), m_error(other.m_error) {
    other.m_owner = nullptr;
    other.m_state.explicitInFence = -1;
    other.m_state.primaryBox.reset();
    other.m_state.overlayPlanes.clear();
    other.m_overlayGeneration = 0;
    other.m_error             = 0;
}

Aquamarine::COutputState::CSnapshot::~CSnapshot() = default;

const Aquamarine::COutputState::SInternalState& Aquamarine::COutputState::CSnapshot::state() const {
    return m_state;
}

bool Aquamarine::COutputState::CSnapshot::needsReconfig() const {
    return m_state.committed & (AQ_OUTPUT_STATE_ENABLED | AQ_OUTPUT_STATE_FORMAT | AQ_OUTPUT_STATE_MODE | AQ_OUTPUT_STATE_HDR | AQ_OUTPUT_STATE_WCG | AQ_OUTPUT_STATE_MAX_BPC);
}

int Aquamarine::COutputState::CSnapshot::error() const {
    return m_error;
}

const Aquamarine::COutputState::SInternalState& Aquamarine::COutputState::state() {
    return internalState;
}

const Aquamarine::COutputState::SInternalState& Aquamarine::COutputState::state() const {
    return internalState;
}

Aquamarine::COutputState::CSnapshot Aquamarine::COutputState::snapshot() const {
    return CSnapshot{this, internalState, propertyGenerations};
}

Aquamarine::COutputState::SSavedState Aquamarine::COutputState::saveState() const {
    SSavedState saved{
        .state              = internalState,
        .generations        = propertyGenerations,
        .overlayGeneration  = overlayGeneration,
        .overlayFencesFresh = overlayFencesFresh,
    };
    saved.state.explicitOutFence = -1;
    return saved;
}

void Aquamarine::COutputState::restoreState(const SSavedState& saved) {
    const int32_t currentOutFence  = internalState.explicitOutFence;
    internalState                  = saved.state;
    internalState.explicitOutFence = currentOutFence;
    propertyGenerations            = saved.generations;
    overlayGeneration              = saved.overlayGeneration;
    overlayFencesFresh             = saved.overlayFencesFresh;
}

void Aquamarine::COutputState::consume(const CSnapshot& snapshot) {
    ASSERT(snapshot.m_owner == this);
    if (snapshot.m_owner != this)
        return;

    uint32_t properties = snapshot.m_state.committed;

    while (properties) {
        const uint32_t property = 1U << std::countr_zero(properties);
        const size_t   index    = std::countr_zero(property);
        properties &= ~property;

        if (!(internalState.committed & property) || propertyGenerations.at(index) != snapshot.m_generations.at(index))
            continue;

        internalState.committed &= ~property;
        if (property == AQ_OUTPUT_STATE_DAMAGE)
            internalState.damage.clear();
    }

    if (overlayGeneration == snapshot.m_overlayGeneration) {
        overlayFencesFresh = false;
        for (auto& overlay : internalState.overlayPlanes)
            overlay.explicitInFence = -1;
    }
}

void Aquamarine::COutputState::rearm(const CSnapshot& snapshot) {
    ASSERT(snapshot.m_owner == this);
    if (snapshot.m_owner != this)
        return;

    uint32_t properties = snapshot.m_state.committed & ~(AQ_OUTPUT_STATE_EXPLICIT_IN_FENCE | AQ_OUTPUT_STATE_EXPLICIT_OUT_FENCE);
    while (properties) {
        const uint32_t property = 1U << std::countr_zero(properties);
        const size_t   index    = std::countr_zero(property);
        properties &= ~property;

        if (propertyGenerations.at(index) != snapshot.m_generations.at(index))
            continue;

        internalState.committed |= property;
        if (property == AQ_OUTPUT_STATE_DAMAGE)
            internalState.damage.add(snapshot.m_state.damage);
    }
}

bool Aquamarine::COutputState::needsReconfig() const {
    return internalState.committed & (AQ_OUTPUT_STATE_ENABLED | AQ_OUTPUT_STATE_FORMAT | AQ_OUTPUT_STATE_MODE | AQ_OUTPUT_STATE_HDR | AQ_OUTPUT_STATE_WCG | AQ_OUTPUT_STATE_MAX_BPC);
}

void Aquamarine::COutputState::addDamage(const Hyprutils::Math::CRegion& region) {
    internalState.damage.add(region);
    markCommitted(AQ_OUTPUT_STATE_DAMAGE);
}

void Aquamarine::COutputState::clearDamage() {
    internalState.damage.clear();
    markCommitted(AQ_OUTPUT_STATE_DAMAGE);
}

void Aquamarine::COutputState::setEnabled(bool enabled) {
    internalState.enabled = enabled;
    markCommitted(AQ_OUTPUT_STATE_ENABLED);
}

void Aquamarine::COutputState::setAdaptiveSync(bool enabled) {
    internalState.adaptiveSync = enabled;
    markCommitted(AQ_OUTPUT_STATE_ADAPTIVE_SYNC);
}

void Aquamarine::COutputState::setPresentationMode(eOutputPresentationMode mode) {
    internalState.presentationMode = mode;
    markCommitted(AQ_OUTPUT_STATE_PRESENTATION_MODE);
}

void Aquamarine::COutputState::setGammaLut(const std::vector<uint16_t>& lut) {
    internalState.gammaLut = lut;
    markCommitted(AQ_OUTPUT_STATE_GAMMA_LUT);
}

void Aquamarine::COutputState::setDeGammaLut(const std::vector<uint16_t>& lut) {
    internalState.degammaLut = lut;
    markCommitted(AQ_OUTPUT_STATE_DEGAMMA_LUT);
}

void Aquamarine::COutputState::setMode(Hyprutils::Memory::CSharedPointer<SOutputMode> mode) {
    internalState.mode       = mode;
    internalState.customMode = nullptr;
    markCommitted(AQ_OUTPUT_STATE_MODE);
}

void Aquamarine::COutputState::setCustomMode(Hyprutils::Memory::CSharedPointer<SOutputMode> mode) {
    internalState.mode.reset();
    internalState.customMode = mode;
    markCommitted(AQ_OUTPUT_STATE_MODE);
}

void Aquamarine::COutputState::setFormat(uint32_t drmFormat) {
    internalState.drmFormat = drmFormat;
    markCommitted(AQ_OUTPUT_STATE_FORMAT);
}

void Aquamarine::COutputState::setBuffer(Hyprutils::Memory::CSharedPointer<IBuffer> buffer) {
    internalState.buffer = buffer;
    markCommitted(AQ_OUTPUT_STATE_BUFFER);
}

void Aquamarine::COutputState::setExplicitInFence(int32_t fenceFD) {
    internalState.explicitInFence = fenceFD;
    markCommitted(AQ_OUTPUT_STATE_EXPLICIT_IN_FENCE);
}

void Aquamarine::COutputState::enableExplicitOutFenceForNextCommit() {
    markCommitted(AQ_OUTPUT_STATE_EXPLICIT_OUT_FENCE);
}

Hyprutils::OS::CFileDescriptor Aquamarine::COutputState::takeExplicitOutFence() {
    return Hyprutils::OS::CFileDescriptor{std::exchange(internalState.explicitOutFence, -1)};
}

void Aquamarine::COutputState::resetExplicitFences() {
    internalState.explicitInFence = -1;
    if (internalState.explicitOutFence >= 0) {
        close(internalState.explicitOutFence);
        internalState.explicitOutFence = -1;
    }

    overlayFencesFresh = false;
    for (auto& overlay : internalState.overlayPlanes)
        overlay.explicitInFence = -1;
}

void Aquamarine::COutputState::setExplicitOutFence(int32_t fenceFD) {
    if (internalState.explicitOutFence >= 0 && internalState.explicitOutFence != fenceFD)
        close(internalState.explicitOutFence);
    internalState.explicitOutFence = fenceFD;
}

void Aquamarine::COutputState::setCTM(const Hyprutils::Math::Mat3x3& ctm) {
    internalState.ctm = ctm;
    markCommitted(AQ_OUTPUT_STATE_CTM);
}

void Aquamarine::COutputState::setWideColorGamut(bool wcg) {
    internalState.wideColorGamut = wcg;
    markCommitted(AQ_OUTPUT_STATE_WCG);
}

void Aquamarine::COutputState::setHDRMetadata(const hdr_output_metadata& metadata) {
    internalState.hdrMetadata = metadata;
    markCommitted(AQ_OUTPUT_STATE_HDR);
}

void Aquamarine::COutputState::setContentType(const uint16_t drmContentType) {
    internalState.contentType = drmContentType;
}

void Aquamarine::COutputState::setColorRange(eOutputColorRange range) {
    internalState.colorRange = range;
}

void Aquamarine::COutputState::setMaxBpc(uint8_t maxBpc) {
    internalState.maxBpc = maxBpc;
    markCommitted(AQ_OUTPUT_STATE_MAX_BPC);
}

void Aquamarine::COutputState::setPrimaryBox(const Hyprutils::Math::CBox& srcBox, const Hyprutils::Math::CBox& dstBox) {
    internalState.primaryBox = SPlaneBox{.srcBox = srcBox, .dstBox = dstBox};
}

void Aquamarine::COutputState::clearPrimaryBox() {
    internalState.primaryBox.reset();
}

std::optional<Hyprutils::Math::CBox> Aquamarine::COutputState::primarySrcBox() const {
    if (!internalState.primaryBox.has_value())
        return std::nullopt;
    return internalState.primaryBox->srcBox;
}

std::optional<Hyprutils::Math::CBox> Aquamarine::COutputState::primaryDstBox() const {
    if (!internalState.primaryBox.has_value())
        return std::nullopt;
    return internalState.primaryBox->dstBox;
}

void Aquamarine::COutputState::setOverlayPlanes(std::vector<SOverlayPlaneState> planes) {
    if (planes.empty()) {
        clearOverlayPlanes();
        return;
    }

    internalState.overlayPlanes = std::move(planes);
    ++overlayGeneration;
    overlayFencesFresh = true;
}

void Aquamarine::COutputState::clearOverlayPlanes() {
    if (internalState.overlayPlanes.empty() && !overlayFencesFresh)
        return;

    internalState.overlayPlanes.clear();
    ++overlayGeneration;
    overlayFencesFresh = false;
}

const std::vector<SOverlayPlaneState>& Aquamarine::COutputState::overlayPlanes() const {
    return internalState.overlayPlanes;
}

void Aquamarine::COutputState::markCommitted(uint32_t properties) {
    internalState.committed |= properties;

    while (properties) {
        const uint32_t property = 1U << std::countr_zero(properties);
        properties &= ~property;
        propertyGenerations.at(std::countr_zero(property)) = ++nextGeneration;
    }
}

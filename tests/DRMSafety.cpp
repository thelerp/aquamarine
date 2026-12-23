#include "AsyncCommit.hpp"
#include "Props.hpp"
#include "SyncDeadline.hpp"
#include "shared.hpp"
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/backend/drm/Atomic.hpp>
#include <aquamarine/output/Output.hpp>

#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <poll.h>
#include <unistd.h>
#include <vector>

using namespace Aquamarine;
using namespace Hyprutils::Memory;
#define SP CSharedPointer

namespace {
    class CTestCursorBuffer : public IBuffer {
      public:
        CTestCursorBuffer() {
            size = {64, 64};
        }

        virtual eBufferCapability caps() {
            return BUFFER_CAPABILITY_NONE;
        }

        virtual eBufferType type() {
            return BUFFER_TYPE_MISC;
        }

        virtual void update(const Hyprutils::Math::CRegion& damage) {
            ;
        }

        virtual bool isSynchronous() {
            return true;
        }

        virtual bool good() {
            return true;
        }
    };

    class CTestFormatBuffer : public IBuffer {
      public:
        CTestFormatBuffer(Hyprutils::Math::Vector2D size_, uint32_t drmFormat_) : m_format(drmFormat_) {
            size = size_;
        }

        virtual eBufferCapability caps() {
            return BUFFER_CAPABILITY_NONE;
        }

        virtual eBufferType type() {
            return BUFFER_TYPE_DMABUF;
        }

        virtual void update(const Hyprutils::Math::CRegion& damage) {
            ;
        }

        virtual bool isSynchronous() {
            return true;
        }

        virtual bool good() {
            return true;
        }

        virtual SDMABUFAttrs dmabuf() {
            SDMABUFAttrs attrs;
            attrs.success  = true;
            attrs.size     = size;
            attrs.format   = m_format;
            attrs.modifier = m_modifier;
            attrs.planes   = 1;
            attrs.fds[0]   = -1;
            return attrs;
        }

        void setModifier(uint64_t mod) {
            m_modifier = mod;
        }

      private:
        uint32_t m_format   = DRM_FORMAT_INVALID;
        uint64_t m_modifier = DRM_FORMAT_MOD_INVALID;
    };

    struct SRecordedAtomicProp {
        uint32_t objId  = 0;
        uint32_t propId = 0;
        uint64_t value  = 0;
    };

    class CScopedAtomicObserver {
      public:
        CScopedAtomicObserver() {
            m_observer.fn       = &CScopedAtomicObserver::onAdd;
            m_observer.userData = this;
            setDRMAtomicAddObserver(&m_observer);
        }
        ~CScopedAtomicObserver() {
            setDRMAtomicAddObserver(nullptr);
        }
        CScopedAtomicObserver(const CScopedAtomicObserver&)            = delete;
        CScopedAtomicObserver& operator=(const CScopedAtomicObserver&) = delete;

        std::optional<uint64_t> find(uint32_t objId, uint32_t propId) const {
            for (const auto& entry : entries) {
                if (entry.objId == objId && entry.propId == propId)
                    return entry.value;
            }
            return std::nullopt;
        }

        size_t countForObject(uint32_t objId) const {
            size_t n = 0;
            for (const auto& entry : entries) {
                if (entry.objId == objId)
                    ++n;
            }
            return n;
        }

        void clear() {
            entries.clear();
        }

        std::vector<SRecordedAtomicProp> entries;

      private:
        SDRMAtomicAddObserver m_observer;

        static void onAdd(uint32_t objId, uint32_t propId, uint64_t val, void* userData) {
            auto* self = static_cast<CScopedAtomicObserver*>(userData);
            self->entries.emplace_back(SRecordedAtomicProp{.objId = objId, .propId = propId, .value = val});
        }
    };

    class CBlockingMockSubmitter : public IDRMCommitSubmitter {
      public:
        virtual SResult submit(uint64_t commitID, const IDRMCommitThreadData& data) noexcept override {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_submittedCommitIDs.emplace_back(commitID);
            if (const auto* asyncData = dynamic_cast<const CDRMAsyncCommitData*>(&data))
                m_submittedFlipIDs.emplace_back(asyncData->flipID);
            m_cv.notify_all();
            return {.submitted = true, .error = 0};
        }

        bool waitForCount(size_t count, std::chrono::milliseconds timeout = std::chrono::milliseconds{2000}) {
            std::unique_lock<std::mutex> lock(m_mutex);
            return m_cv.wait_for(lock, timeout, [this, count] { return m_submittedCommitIDs.size() >= count; });
        }

        size_t count() {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_submittedCommitIDs.size();
        }

        uintptr_t flipIDAt(size_t idx) {
            std::lock_guard<std::mutex> lock(m_mutex);
            return idx < m_submittedFlipIDs.size() ? m_submittedFlipIDs[idx] : 0;
        }

      private:
        std::mutex              m_mutex;
        std::condition_variable m_cv;
        std::vector<uint64_t>   m_submittedCommitIDs;
        std::vector<uintptr_t>  m_submittedFlipIDs;
    };

    class CMockCommitSubmitter : public IDRMCommitSubmitter {
      public:
        explicit CMockCommitSubmitter(SResult nextResult_) : m_nextResult(nextResult_) {
            ;
        }

        virtual SResult submit(uint64_t commitID, const IDRMCommitThreadData& data) noexcept override {
            (void)commitID;
            if (const auto* asyncData = dynamic_cast<const CDRMAsyncCommitData*>(&data))
                m_lastFlags.store(asyncData->flags, std::memory_order_release);
            m_submissions.fetch_add(1, std::memory_order_acq_rel);
            return m_nextResult;
        }

        std::atomic<uint32_t> m_lastFlags{0};
        std::atomic<size_t>   m_submissions{0};
        SResult               m_nextResult;
    };

    bool isFDClosed(int fd) {
        errno = 0;
        return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
    }
}

namespace Aquamarine {
    class CDRMSafetyTestHelper {
      public:
        static int runAll() {
            int ret = 0;
            ret |= testExplicitOutFenceOwnership();
            ret |= testAsyncCommitHeapStabilityAndFDLeak();
            ret |= testDeferCursorPosSingleEmission();
            ret |= testCleanupTestPreservesLiveState();
            ret |= testGpuRemoveNoUAF();
            ret |= testDispatchEventsTerminalVsTransient();
            ret |= testCursorOnlyCommitAndAsyncGate();
            ret |= testModeVBlankDurationAndSyncDeadline();
            ret |= testYUVColorEncodingAndPlaneEmission();
            ret |= testPrimaryBoxScalingAndCacheInvalidation();
            ret |= testOverlayPlanesEmissionDisableAndRollback();
            ret |= testTwoDeepAsyncCommitQueuing();
            ret |= testStagedFlipTimeoutEarlyEventRecovery();
            ret |= testOverlayZposUnderlayAndAlphaResetAfterDisable();
            ret |= testPlaneBoxFiniteClampingAndDegenerateRejection();
            ret |= testWideColorGamutSnapshotConsistency();
            return ret;
        }

      private:
        static SP<CBackend> makeNullBackend() {
            SBackendImplementationOptions implOpt;
            implOpt.backendType        = AQ_BACKEND_NULL;
            implOpt.backendRequestMode = AQ_BACKEND_REQUEST_MANDATORY;
            SBackendOptions opts;
            return CBackend::create({implOpt}, opts);
        }

        static SP<CSessionDevice> makeMockDevice(int fd) {
            auto dev      = SP<CSessionDevice>(new CSessionDevice());
            dev->fd       = fd;
            dev->deviceID = -1;
            dev->path     = "/dev/dri/mock";
            return dev;
        }

        static SP<CDRMBackend> makeMockDRMBackend(SP<CBackend> backend, SP<CSessionDevice> dev) {
            auto drm  = SP<CDRMBackend>(new CDRMBackend(backend));
            drm->self = drm;
            drm->registerGPU(dev, nullptr);
            return drm;
        }

        static SP<CDRMFB> makeMockFB(uint32_t id, SP<IBuffer> buf = nullptr) {
            auto fb     = SP<CDRMFB>(new CDRMFB());
            fb->id      = id;
            fb->buffer  = buf;
            fb->dropped = true;
            return fb;
        }

        static int testExplicitOutFenceOwnership() {
            int ret = 0;

            // resetExplicitFences closes valid unconsumed out-fence
            {
                int pipeFDs[2] = {-1, -1};
                EXPECT(pipe(pipeFDs), 0);
                close(pipeFDs[1]);

                COutputState state;
                state.setExplicitOutFence(pipeFDs[0]);
                EXPECT(state.state().explicitOutFence, pipeFDs[0]);

                // snapshot must not inherit explicitOutFence
                const auto SNAP = state.snapshot();
                EXPECT(SNAP.state().explicitOutFence, -1);

                state.resetExplicitFences();
                EXPECT(state.state().explicitOutFence, -1);
                EXPECT(isFDClosed(pipeFDs[0]), true);
            }

            // Destructor closes valid unconsumed out-fence
            {
                int pipeFDs[2] = {-1, -1};
                EXPECT(pipe(pipeFDs), 0);
                close(pipeFDs[1]);

                {
                    COutputState state;
                    state.setExplicitOutFence(pipeFDs[0]);
                    EXPECT(fcntl(pipeFDs[0], F_GETFD) >= 0, true);
                }

                EXPECT(isFDClosed(pipeFDs[0]), true);
            }

            // takeExplicitOutFence transfers ownership without double-closing
            {
                int pipeFDs[2] = {-1, -1};
                EXPECT(pipe(pipeFDs), 0);
                close(pipeFDs[1]);

                Hyprutils::OS::CFileDescriptor taken;
                {
                    COutputState state;
                    state.setExplicitOutFence(pipeFDs[0]);
                    taken = state.takeExplicitOutFence();
                    EXPECT(taken.get(), pipeFDs[0]);
                    EXPECT(state.state().explicitOutFence, -1);
                    state.resetExplicitFences();
                    EXPECT(fcntl(taken.get(), F_GETFD) >= 0, true);
                }

                EXPECT(fcntl(taken.get(), F_GETFD) >= 0, true);
                taken.reset();
                EXPECT(isFDClosed(pipeFDs[0]), true);
            }

            // Replacing explicitOutFence closes previous unconsumed FD
            {
                int p1[2] = {-1, -1};
                int p2[2] = {-1, -1};
                EXPECT(pipe(p1), 0);
                EXPECT(pipe(p2), 0);
                close(p1[1]);
                close(p2[1]);

                COutputState state;
                state.setExplicitOutFence(p1[0]);
                state.setExplicitOutFence(p2[0]);
                EXPECT(isFDClosed(p1[0]), true);
                EXPECT(fcntl(p2[0], F_GETFD) >= 0, true);
                state.resetExplicitFences();
                EXPECT(isFDClosed(p2[0]), true);
            }

            return ret;
        }

        static int testAsyncCommitHeapStabilityAndFDLeak() {
            int          ret = 0;
            COutputState state;
            int          pipeFDs[2] = {-1, -1};
            EXPECT(pipe(pipeFDs), 0);
            close(pipeFDs[1]);

            const int32_t* beforeMove = nullptr;
            {
                auto asyncData                               = makeUnique<CDRMAsyncCommitData>(state.snapshot());
                asyncData->commitData.outputState.explicitOutFence = pipeFDs[0];
                beforeMove                                   = &asyncData->commitData.outputState.explicitOutFence;

                auto request  = makeUnique<SDRMCommitThreadRequest>();
                request->data = std::move(asyncData);

                auto* moved = dynamic_cast<CDRMAsyncCommitData*>(request->data.get());
                EXPECT(moved != nullptr, true);
                EXPECT(&moved->commitData.outputState.explicitOutFence == beforeMove, true);
                EXPECT(fcntl(pipeFDs[0], F_GETFD) >= 0, true);
            }

            EXPECT(isFDClosed(pipeFDs[0]), true);
            return ret;
        }

        static int testDeferCursorPosSingleEmission() {
            int  ret     = 0;
            auto backend = makeNullBackend();
            EXPECT(!!backend, true);
            auto dev = makeMockDevice(-1);
            auto drm = makeMockDRMBackend(backend, dev);

            auto connector                        = makeShared<SDRMConnector>();
            connector->backend                    = drm;
            connector->crtc                       = makeShared<SDRMCRTC>();
            connector->crtc->id                   = 40;
            connector->crtc->cursor               = makeShared<SDRMPlane>();
            connector->crtc->cursor->id           = 55;
            connector->crtc->cursor->props.values.src_x   = 201;
            connector->crtc->cursor->props.values.src_y   = 202;
            connector->crtc->cursor->props.values.src_w   = 203;
            connector->crtc->cursor->props.values.src_h   = 204;
            connector->crtc->cursor->props.values.crtc_w  = 205;
            connector->crtc->cursor->props.values.crtc_h  = 206;
            connector->crtc->cursor->props.values.fb_id   = 207;
            connector->crtc->cursor->props.values.crtc_id = 208;
            connector->crtc->cursor->props.values.crtc_x  = 101;
            connector->crtc->cursor->props.values.crtc_y  = 102;

            auto mainFB    = makeMockFB(70);
            auto cursorBuf = makeShared<CTestCursorBuffer>();
            auto cursorFB  = makeMockFB(71, cursorBuf);

            // Non-deferred CURSOR_POS emits crtc_x + crtc_y (2 entries)
            {
                SDRMConnectorCommitData data;
                data.enabled        = true;
                data.mainFB         = mainFB;
                data.cursorVisible  = true;
                data.committed      = COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
                data.cursorPos      = {100, 200};
                data.cursorHotspot  = {10, 20};
                data.deferCursorPos = false;

                CDRMAtomicRequest req(drm);
                EXPECT(req.propertyCount(), 0);
                req.addConnectorCursor(connector, data);
                EXPECT(req.failed, false);
                EXPECT(req.propertyCount(), 2);
            }

            // Deferred CURSOR_POS emits 0 entries in addConnectorCursor, then patchLateCursor adds exactly 2
            {
                COutputState state;
                auto         asyncData = makeUnique<CDRMAsyncCommitData>(state.snapshot());
                auto&        data      = asyncData->commitData;
                data.enabled           = true;
                data.mainFB            = mainFB;
                data.cursorVisible     = true;
                data.committed         = COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
                data.cursorPos         = {100, 200};
                data.cursorHotspot     = {10, 20};
                data.deferCursorPos    = true;

                auto req = makeUnique<CDRMAtomicRequest>(drm);
                req->addConnectorCursor(connector, data);
                EXPECT(req->failed, false);
                EXPECT(req->propertyCount(), 0);

                auto mailbox = makeAtomicShared<CDRMCursorPositionMailbox>();
                mailbox->store({300, 400});

                asyncData->request       = std::move(req);
                asyncData->lateCursor    = true;
                asyncData->cursorMailbox = mailbox;
                asyncData->cursorPlaneID = connector->crtc->cursor->id;
                asyncData->cursorXProp   = connector->crtc->cursor->props.values.crtc_x;
                asyncData->cursorYProp   = connector->crtc->cursor->props.values.crtc_y;
                asyncData->cursorHotspot = {10, 20};

                EXPECT(asyncData->patchLateCursor(), true);
                EXPECT(asyncData->request->propertyCount(), 2);
            }

            // Deferred CURSOR_SHAPE + CURSOR_POS emits shape without pos, then patchLateCursor adds 2
            {
                SDRMConnectorCommitData directData;
                directData.enabled        = true;
                directData.mainFB         = mainFB;
                directData.cursorFB       = cursorFB;
                directData.cursorVisible  = true;
                directData.committed      = COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE | COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
                directData.deferCursorPos = false;

                CDRMAtomicRequest directReq(drm);
                directReq.addConnectorCursor(connector, directData);
                const int DIRECT_COUNT = directReq.propertyCount();
                EXPECT(DIRECT_COUNT, 10);

                COutputState state;
                auto         asyncData = makeUnique<CDRMAsyncCommitData>(state.snapshot());
                auto&        data      = asyncData->commitData;
                data.enabled           = true;
                data.mainFB            = mainFB;
                data.cursorFB          = cursorFB;
                data.cursorVisible     = true;
                data.committed         = COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE | COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
                data.deferCursorPos    = true;

                auto req = makeUnique<CDRMAtomicRequest>(drm);
                req->addConnectorCursor(connector, data);
                EXPECT(req->failed, false);
                EXPECT(req->propertyCount(), DIRECT_COUNT - 2);

                auto mailbox = makeAtomicShared<CDRMCursorPositionMailbox>();
                mailbox->store({150, 250});

                asyncData->request       = std::move(req);
                asyncData->lateCursor    = true;
                asyncData->cursorMailbox = mailbox;
                asyncData->cursorPlaneID = connector->crtc->cursor->id;
                asyncData->cursorXProp   = connector->crtc->cursor->props.values.crtc_x;
                asyncData->cursorYProp   = connector->crtc->cursor->props.values.crtc_y;

                EXPECT(asyncData->patchLateCursor(), true);
                EXPECT(asyncData->request->propertyCount(), DIRECT_COUNT);
            }

            return ret;
        }

        static int testCleanupTestPreservesLiveState() {
            int  ret     = 0;
            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);

            auto connector                 = makeShared<SDRMConnector>();
            connector->backend             = drm;
            connector->crtc                = makeShared<SDRMCRTC>();
            connector->crtc->atomic.modeID = 1234;
            connector->crtc->atomic.ctm    = 5678;
            connector->atomic.planeCached  = true;

            SDRMConnectorCommitData data;
            data.test           = true;
            data.atomic.blobbed = true;
            data.atomic.maxBpc  = 10;

            CDRMAtomicRequest req(drm);
            req.setConnector(connector);
            req.cleanupTest(data);

            EXPECT(connector->crtc->atomic.modeID, 1234U);
            EXPECT(connector->crtc->atomic.ctm, 5678U);
            EXPECT(connector->atomic.planeCached, true);
            EXPECT(data.atomic.blobbed, false);
            EXPECT(data.atomic.maxBpc, 0U);
            return ret;
        }

        static int testGpuRemoveNoUAF() {
            int  ret     = 0;
            auto backend = makeNullBackend();
            EXPECT(!!backend, true);

            int pipeFDs[2] = {-1, -1};
            EXPECT(pipe(pipeFDs), 0);
            close(pipeFDs[1]);

            auto dev = makeMockDevice(pipeFDs[0]);
            auto drm = makeMockDRMBackend(backend, dev);
            backend->implementations.emplace_back(drm);

            CWeakPointer<CDRMBackend> weakDrm = drm;
            // Release local strong ref so backend->implementations is the sole owner
            drm.reset();
            EXPECT(weakDrm.expired(), false);

            int  pollFDsChangedCount = 0;
            auto listener            = backend->events.pollFDsChanged.listen([&] {
                ++pollFDsChangedCount;
                // Implementation must already be removed before pollFDsChanged emits
                EXPECT(backend->getImplementations().size(), 1U);
            });

            dev->events.remove.emit();

            EXPECT(pollFDsChangedCount, 1);
            EXPECT(backend->getImplementations().size(), 1U);
            EXPECT(weakDrm.expired(), true);
            return ret;
        }

        static int testDispatchEventsTerminalVsTransient() {
            int  ret     = 0;
            auto backend = makeNullBackend();
            EXPECT(!!backend, true);

            int  pollFDsChangedCount = 0;
            auto listener            = backend->events.pollFDsChanged.listen([&] { ++pollFDsChangedCount; });

            // Transient EAGAIN on non-blocking pipe keeps backend alive
            int pipeFDs[2] = {-1, -1};
            EXPECT(pipe2(pipeFDs, O_NONBLOCK | O_CLOEXEC), 0);

            auto dev = makeMockDevice(pipeFDs[0]);
            auto drm = makeMockDRMBackend(backend, dev);

            EXPECT(drm->pollFDs().size(), 1U);
            EXPECT(drm->dispatchEvents(), true);
            EXPECT(drm->pollFDs().size(), 1U);
            EXPECT(pollFDsChangedCount, 0);

            // Terminal EOF (write end closed) marks backend dead and detaches pollFDs
            close(pipeFDs[1]);
            EXPECT(drm->dispatchEvents(), false);
            EXPECT(drm->pollFDs().empty(), true);
            // Repeated dispatch returns false immediately
            EXPECT(drm->dispatchEvents(), false);

            backend->dispatchIdle();
            EXPECT(pollFDsChangedCount, 1);

            // Terminal EBADF on closed fd marks backend dead
            int badPipe[2] = {-1, -1};
            EXPECT(pipe(badPipe), 0);
            const int CLOSED_FD = badPipe[0];
            close(badPipe[0]);
            close(badPipe[1]);

            auto badDev = makeMockDevice(CLOSED_FD);
            auto badDrm = makeMockDRMBackend(backend, badDev);
            EXPECT(badDrm->dispatchEvents(), false);
            EXPECT(badDrm->pollFDs().empty(), true);
            // Clear fd before badDev destructor so it does not close an already-closed fd
            badDev->fd = -1;

            backend->dispatchIdle();
            EXPECT(pollFDsChangedCount, 2);

            return ret;
        }

        static int testCursorOnlyCommitAndAsyncGate() {
            int ret = 0;

            // Cursor-only bitmask classification
            EXPECT(isDRMCursorOnlyCommit(0), false);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_CURSOR_POS), true);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE), true);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_CURSOR_POS | COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE), true);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_BUFFER), false);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_BUFFER | COutputState::AQ_OUTPUT_STATE_CURSOR_POS), false);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_CURSOR_POS | COutputState::AQ_OUTPUT_STATE_MODE), false);
            EXPECT(isDRMCursorOnlyCommit(COutputState::AQ_OUTPUT_STATE_CURSOR_SHAPE | COutputState::AQ_OUTPUT_STATE_ENABLED), false);

            // Cursor-only prepareAsync emits only cursor plane props and NONBLOCK without PAGE_FLIP_EVENT
            auto backend = makeNullBackend();
            EXPECT(!!backend, true);

            auto dev    = makeMockDevice(-1);
            auto drm    = makeMockDRMBackend(backend, dev);
            drm->atomic = true;
            auto atomic = makeShared<CDRMAtomicImpl>(drm);
            drm->impl   = atomic;

            auto connector                        = makeShared<SDRMConnector>();
            connector->self                       = connector;
            connector->backend                    = drm;
            connector->id                         = 10;
            connector->status                     = DRM_MODE_CONNECTED;
            connector->atomic.propsCached         = true;
            connector->atomic.crtcID              = 40;
            connector->crtc                       = makeShared<SDRMCRTC>();
            connector->crtc->id                   = 40;
            connector->crtc->backend              = drm;
            connector->crtc->props.values.active  = 110;
            connector->crtc->props.values.vrr_enabled = 111;
            connector->crtc->primary              = makeShared<SDRMPlane>();
            connector->crtc->primary->id          = 50;
            connector->crtc->primary->backend     = drm;
            connector->crtc->primary->props.values.fb_id = 120;
            connector->crtc->cursor               = makeShared<SDRMPlane>();
            connector->crtc->cursor->id           = 55;
            connector->crtc->cursor->backend      = drm;
            connector->crtc->cursor->props.values.crtc_x = 101;
            connector->crtc->cursor->props.values.crtc_y = 102;
            drm->crtcs.emplace_back(connector->crtc);

            auto mainBuf                    = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto mainFB                     = makeMockFB(70, mainBuf);
            connector->crtc->primary->front = mainFB;

            SDRMConnectorCommitData data;
            data.enabled        = true;
            data.mainFB         = mainFB;
            data.cursorVisible  = true;
            data.cursorPos      = {320, 240};
            data.cursorHotspot  = {0, 0};
            data.committed      = COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
            data.modeset        = false;
            data.blocking       = false;
            data.flags          = 0;

            uint32_t atomicFlags = 0;
            auto     atomicReq   = atomic->prepareAsync(connector, data, atomicFlags);
            EXPECT(!!atomicReq, true);
            EXPECT(atomicReq->failed, false);
            EXPECT((atomicFlags & DRM_MODE_ATOMIC_NONBLOCK) != 0, true);
            EXPECT((atomicFlags & DRM_MODE_PAGE_FLIP_EVENT) == 0, true);
            EXPECT((atomicFlags & DRM_MODE_PAGE_FLIP_ASYNC) == 0, true);
            // Only crtc_x and crtc_y on cursor plane (no primary plane fb_id or connector props)
            EXPECT(atomicReq->propertyCount(), 2);

            // Submit via CDRMCommitThread with a mock EBUSY submitter and blocksQueue=false
            auto mockSub    = makeUnique<CMockCommitSubmitter>(IDRMCommitSubmitter::SResult{.submitted = false, .error = EBUSY});
            auto mockSubPtr = mockSub.get();
            auto thread     = CDRMCommitThread::create(std::move(mockSub));
            EXPECT(!!thread, true);

            COutputState state;
            auto         asyncData = makeUnique<CDRMAsyncCommitData>(state.snapshot());
            asyncData->connector   = connector;
            asyncData->request     = std::move(atomicReq);
            asyncData->flags       = atomicFlags;
            asyncData->flipID      = 0;

            auto req         = makeUnique<SDRMCommitThreadRequest>();
            req->ownerID     = 1;
            req->queueKey    = connector->crtc->id;
            req->blocksQueue = false;
            req->data        = std::move(asyncData);

            const auto COMMIT_ID = thread->enqueue(std::move(req));
            EXPECT(COMMIT_ID.has_value(), true);

            pollfd pfd{.fd = thread->completionFD(), .events = POLLIN};
            EXPECT(poll(&pfd, 1, 2000), 1);
            auto results = thread->drainResults();
            EXPECT(results.size(), 1U);
            EXPECT(results.at(0).status, CDRMCommitThread::AQ_DRM_COMMIT_THREAD_FAILED);
            EXPECT(results.at(0).error, EBUSY);
            EXPECT(mockSubPtr->m_submissions.load(), 1U);
            EXPECT((mockSubPtr->m_lastFlags.load() & DRM_MODE_ATOMIC_NONBLOCK) != 0, true);
            EXPECT((mockSubPtr->m_lastFlags.load() & DRM_MODE_PAGE_FLIP_EVENT) == 0, true);
            EXPECT(connector->sched.frameInFlight(), false);
            EXPECT(thread->blockedQueuesCount(), 0U);

            // flipID==0 with PAGE_FLIP_EVENT must be rejected cleanly by CDRMAsyncCommitData::submit
            {
                COutputState flipState;
                auto         flipData = makeUnique<CDRMAsyncCommitData>(flipState.snapshot());
                flipData->request     = makeUnique<CDRMAtomicRequest>(drm);
                flipData->flags       = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
                flipData->flipID      = 0;
                const auto res        = flipData->submit(0, 1);
                EXPECT(res.submitted, false);
                EXPECT(res.error, EINVAL);
            }

            thread->stopAndDrain();
            return ret;
        }

        static int testModeVBlankDurationAndSyncDeadline() {
            int ret = 0;

            const auto BASE = std::chrono::steady_clock::time_point{std::chrono::seconds{1000}};

            // 1920x1080@60Hz: (1125 - 1080) * 2200 * 1000 / 148500 = 666us
            drmModeModeInfo mode1080p60{};
            mode1080p60.clock    = 148500;
            mode1080p60.hdisplay = 1920;
            mode1080p60.htotal   = 2200;
            mode1080p60.vdisplay = 1080;
            mode1080p60.vtotal   = 1125;
            EXPECT(DRMUtil::modeVBlankDuration(mode1080p60).count(), 666LL);
            EXPECT(std::chrono::duration_cast<std::chrono::microseconds>(BASE - DRMUtil::syncDeadlineForTarget(BASE, mode1080p60)).count(), 1666LL);

            // 2560x1440@165Hz: (1481 - 1440) * 2720 * 1000 / 664700 = 167us
            drmModeModeInfo mode1440p165{};
            mode1440p165.clock    = 664700;
            mode1440p165.hdisplay = 2560;
            mode1440p165.htotal   = 2720;
            mode1440p165.vdisplay = 1440;
            mode1440p165.vtotal   = 1481;
            EXPECT(DRMUtil::modeVBlankDuration(mode1440p165).count(), 167LL);
            EXPECT(std::chrono::duration_cast<std::chrono::microseconds>(BASE - DRMUtil::syncDeadlineForTarget(BASE, mode1440p165)).count(), 1167LL);

            // Clamp low to 100us
            drmModeModeInfo tinyVblank{};
            tinyVblank.clock    = 1000000;
            tinyVblank.htotal   = 1000;
            tinyVblank.vdisplay = 1000;
            tinyVblank.vtotal   = 1010;
            EXPECT(DRMUtil::modeVBlankDuration(tinyVblank).count(), DRMUtil::MIN_VBLANK_DURATION.count());
            EXPECT(std::chrono::duration_cast<std::chrono::microseconds>(BASE - DRMUtil::syncDeadlineForTarget(BASE, tinyVblank)).count(), 1100LL);

            // Clamp high to 5000us
            drmModeModeInfo hugeVblank{};
            hugeVblank.clock    = 10000;
            hugeVblank.htotal   = 1000;
            hugeVblank.vdisplay = 1000;
            hugeVblank.vtotal   = 1100;
            EXPECT(DRMUtil::modeVBlankDuration(hugeVblank).count(), DRMUtil::MAX_VBLANK_DURATION.count());
            EXPECT(std::chrono::duration_cast<std::chrono::microseconds>(BASE - DRMUtil::syncDeadlineForTarget(BASE, hugeVblank)).count(), 6000LL);

            // Fallback to 1000us on invalid mode timing
            drmModeModeInfo invalidMode{};
            EXPECT(DRMUtil::modeVBlankDuration(invalidMode).count(), DRMUtil::DEFAULT_VBLANK_DURATION.count());
            EXPECT(std::chrono::duration_cast<std::chrono::microseconds>(BASE - DRMUtil::syncDeadlineForTarget(BASE, invalidMode)).count(), 2000LL);

            return ret;
        }

        static int testYUVColorEncodingAndPlaneEmission() {
            int ret = 0;

            EXPECT(isDRMFormatYUV(DRM_FORMAT_NV12), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_NV21), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_YUYV), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_YUV420), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_P010), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_P016), true);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_XRGB8888), false);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_ARGB8888), false);
            EXPECT(isDRMFormatYUV(DRM_FORMAT_XRGB2101010), false);

            EXPECT(isDRMFormatHighBitDepthYUV(DRM_FORMAT_P010), true);
            EXPECT(isDRMFormatHighBitDepthYUV(DRM_FORMAT_P016), true);
            EXPECT(isDRMFormatHighBitDepthYUV(DRM_FORMAT_NV12), false);

            SDRMPlane planeModel;
            planeModel.props.values.color_encoding = 301;
            planeModel.colorEncoding.bt601         = 0;
            planeModel.colorEncoding.bt709         = 1;
            planeModel.colorEncoding.bt2020        = 2;

            // HD 8-bit YUV defaults to BT.709
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 1920, 1080, false, planeModel).value_or(99), 1U);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_YUYV, 1280, 720, false, planeModel).value_or(99), 1U);
            // SD 8-bit YUV selects BT.601 (enum value 0 must be preserved)
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 640, 480, false, planeModel).has_value(), true);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 640, 480, false, planeModel).value_or(99), 0U);
            // 10-bit P010 and WCG prefer BT.2020
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_P010, 3840, 2160, false, planeModel).value_or(99), 2U);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 1920, 1080, true, planeModel).value_or(99), 2U);
            // RGB never sets COLOR_ENCODING
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_XRGB8888, 1920, 1080, false, planeModel).has_value(), false);

            // Fallback when BT.2020 is unavailable on hardware
            SDRMPlane noBt2020 = planeModel;
            noBt2020.colorEncoding.bt2020.reset();
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_P010, 3840, 2160, false, noBt2020).value_or(99), 1U);

            // Verify CDRMAtomicRequest::planeProps emits COLOR_RANGE + COLOR_ENCODING on YUV and skips on RGB
            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);

            auto plane                             = makeShared<SDRMPlane>();
            plane->id                              = 60;
            plane->props.values.src_x              = 201;
            plane->props.values.src_y              = 202;
            plane->props.values.src_w              = 203;
            plane->props.values.src_h              = 204;
            plane->props.values.crtc_w             = 205;
            plane->props.values.crtc_h             = 206;
            plane->props.values.fb_id              = 207;
            plane->props.values.crtc_id            = 208;
            plane->props.values.crtc_x             = 209;
            plane->props.values.crtc_y             = 210;
            plane->props.values.color_range        = 211;
            plane->props.values.color_encoding     = 301;
            plane->colorRange.values.Limited_YCbCr = 0;
            plane->colorRange.values.Full_YCbCr    = 1;
            plane->colorEncoding.bt601             = 0;
            plane->colorEncoding.bt709             = 1;
            plane->colorEncoding.bt2020            = 2;

            auto rgbBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto nv12Buf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_NV12);
            auto p010Buf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{3840, 2160}, DRM_FORMAT_P010);

            auto rgbFB  = makeMockFB(80, rgbBuf);
            auto nv12FB = makeMockFB(81, nv12Buf);
            auto p010FB = makeMockFB(82, p010Buf);

            CDRMAtomicRequest rgbReq(drm);
            rgbReq.planeProps(plane, rgbFB, 40, {}, AQ_OUTPUT_COLOR_RANGE_AUTO);
            EXPECT(rgbReq.failed, false);
            EXPECT(rgbReq.propertyCount(), 10);

            CDRMAtomicRequest nv12Req(drm);
            nv12Req.planeProps(plane, nv12FB, 40, {}, AQ_OUTPUT_COLOR_RANGE_AUTO);
            EXPECT(nv12Req.failed, false);
            EXPECT(nv12Req.propertyCount(), 12);

            CDRMAtomicRequest p010Req(drm);
            p010Req.planeProps(plane, p010FB, 40, {}, AQ_OUTPUT_COLOR_RANGE_AUTO);
            EXPECT(p010Req.failed, false);
            EXPECT(p010Req.propertyCount(), 12);

            return ret;
        }

        static SP<SDRMPlane> makeMockPlane(uint32_t id, uint64_t type, SP<CDRMBackend> drm) {
            auto plane                     = makeShared<SDRMPlane>();
            plane->id                      = id;
            plane->type                    = type;
            plane->backend                 = drm;
            plane->self                    = plane;
            plane->props.values.src_x      = 201;
            plane->props.values.src_y      = 202;
            plane->props.values.src_w      = 203;
            plane->props.values.src_h      = 204;
            plane->props.values.crtc_w     = 205;
            plane->props.values.crtc_h     = 206;
            plane->props.values.fb_id      = 207;
            plane->props.values.crtc_id    = 208;
            plane->props.values.crtc_x     = 209;
            plane->props.values.crtc_y     = 210;
            plane->props.values.color_range = 211;
            plane->props.values.in_fence_fd = 212;
            plane->colorRange.values.Limited_YCbCr = 0;
            plane->colorRange.values.Full_YCbCr    = 1;
            return plane;
        }

        static int testPrimaryBoxScalingAndCacheInvalidation() {
            int ret = 0;

            // COutputState + CSnapshot box lifecycle and move semantics
            {
                COutputState state;
                EXPECT(state.primarySrcBox().has_value(), false);
                EXPECT(state.primaryDstBox().has_value(), false);

                const Hyprutils::Math::CBox src{10.5, 20.25, 1280.5, 720.75};
                const Hyprutils::Math::CBox dst{-12.0, 180.0, 1920.0, 810.0};
                state.setPrimaryBox(src, dst);
                EXPECT(state.primarySrcBox().has_value(), true);
                EXPECT(state.primaryDstBox().has_value(), true);
                EXPECT(*state.primarySrcBox() == src, true);
                EXPECT(*state.primaryDstBox() == dst, true);

                auto snap    = state.snapshot();
                auto snapBox = snap.state().primaryBox;
                EXPECT(snapBox.has_value(), true);
                EXPECT(snapBox->srcBox == src, true);
                EXPECT(snapBox->dstBox == dst, true);

                auto movedSnap = std::move(snap);
                EXPECT(snap.state().primaryBox.has_value(), false);
                auto movedBox = movedSnap.state().primaryBox;
                EXPECT(movedBox.has_value(), true);
                EXPECT(movedBox->srcBox == src, true);
                EXPECT(movedBox->dstBox == dst, true);

                state.clearPrimaryBox();
                EXPECT(state.primarySrcBox().has_value(), false);
                EXPECT(state.primaryDstBox().has_value(), false);
            }

            // Atomic 16.16 FP emission, cache hit, cache invalidation on change, and return to default scanout
            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);
            drm->atomic  = true;

            auto connector                 = makeShared<SDRMConnector>();
            connector->self                = connector;
            connector->backend             = drm;
            connector->id                  = 10;
            connector->status              = DRM_MODE_CONNECTED;
            connector->atomic.propsCached  = true;
            connector->atomic.crtcID       = 40;
            connector->crtc                = makeShared<SDRMCRTC>();
            connector->crtc->id            = 40;
            connector->crtc->backend       = drm;
            connector->crtc->primary       = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);

            auto mainBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto fb1     = makeMockFB(70, mainBuf);
            auto fb2     = makeMockFB(71, mainBuf);

            const Hyprutils::Math::CBox src1{10.5, 20.25, 1280.5, 720.75};
            const Hyprutils::Math::CBox dst1{-12.0, 180.0, 1920.0, 810.0};
            const Hyprutils::Math::CBox src2{0.0, 0.0, 1920.0, 1080.0};
            const Hyprutils::Math::CBox dst2{0.0, 140.0, 1920.0, 800.0};

            CScopedAtomicObserver observer;

            // 1. Commit with primary box emits 16.16 FP SRC_* and integer CRTC_*
            {
                SDRMConnectorCommitData data;
                data.enabled    = true;
                data.mainFB     = fb1;
                data.committed  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.primaryBox = SPlaneBox{.srcBox = src1, .dstBox = dst1};

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 201).value_or(0), static_cast<uint64_t>(std::llround(10.5 * 65536.0)));
                EXPECT(observer.find(50, 202).value_or(0), static_cast<uint64_t>(std::llround(20.25 * 65536.0)));
                EXPECT(observer.find(50, 203).value_or(0), static_cast<uint64_t>(std::llround(1280.5 * 65536.0)));
                EXPECT(observer.find(50, 204).value_or(0), static_cast<uint64_t>(std::llround(720.75 * 65536.0)));
                EXPECT(observer.find(50, 209).value_or(0), static_cast<uint64_t>(static_cast<int64_t>(-12)));
                EXPECT(observer.find(50, 210).value_or(0), 180ULL);
                EXPECT(observer.find(50, 205).value_or(0), 1920ULL);
                EXPECT(observer.find(50, 206).value_or(0), 810ULL);
                EXPECT(observer.find(50, 207).value_or(0), 70ULL);
                EXPECT(observer.find(50, 208).value_or(0), 40ULL);

                req.apply(data);
                EXPECT(connector->atomic.planeCached, true);
                EXPECT(connector->atomic.planePrimaryBox.has_value(), true);
            }

            // 2. Same box hits planeStaticCached and emits only FB_ID on primary plane
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled    = true;
                data.mainFB     = fb2;
                data.committed  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.primaryBox = SPlaneBox{.srcBox = src1, .dstBox = dst1};

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.countForObject(50), 1U);
                EXPECT(observer.find(50, 207).value_or(0), 71ULL);
                req.apply(data);
            }

            // 3. Changing primary box invalidates cache and emits updated coordinates
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled    = true;
                data.mainFB     = fb1;
                data.committed  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.primaryBox = SPlaneBox{.srcBox = src2, .dstBox = dst2};

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.countForObject(50), 10U);
                EXPECT(observer.find(50, 210).value_or(0), 140ULL);
                EXPECT(observer.find(50, 206).value_or(0), 800ULL);
                req.apply(data);
            }

            // 4. Clearing primary box (returning to default full-buffer scanout) invalidates cache
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = fb2;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.countForObject(50), 10U);
                EXPECT(observer.find(50, 201).value_or(99), 0ULL);
                EXPECT(observer.find(50, 202).value_or(99), 0ULL);
                EXPECT(observer.find(50, 203).value_or(0), (1920ULL << 16U));
                EXPECT(observer.find(50, 204).value_or(0), (1080ULL << 16U));
                EXPECT(observer.find(50, 209).value_or(99), 0ULL);
                EXPECT(observer.find(50, 210).value_or(99), 0ULL);
                EXPECT(observer.find(50, 205).value_or(0), 1920ULL);
                EXPECT(observer.find(50, 206).value_or(0), 1080ULL);
                req.apply(data);
                EXPECT(connector->atomic.planePrimaryBox.has_value(), false);
            }

            return ret;
        }

        static int testOverlayPlanesEmissionDisableAndRollback() {
            int ret = 0;

            // COutputState::setOverlayPlanes + CSnapshot fence duplication & cleanup
            {
                int pipeFDs[2] = {-1, -1};
                EXPECT(pipe(pipeFDs), 0);
                close(pipeFDs[1]);

                auto buf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{640, 360}, DRM_FORMAT_NV12);

                COutputState state;
                SOverlayPlaneState ov;
                ov.buffer          = buf;
                ov.srcBox          = {0, 0, 640, 360};
                ov.dstBox          = {100, 50, 1280, 720};
                ov.explicitInFence = pipeFDs[0];
                ov.opacity         = 0.5F;
                ov.zpos            = 2;
                state.setOverlayPlanes({ov});
                EXPECT(state.overlayPlanes().size(), 1U);

                int dupFd = -1;
                {
                    auto snap     = state.snapshot();
                    EXPECT(snap.error(), 0);
                    auto        moved   = std::move(snap);
                    const auto& snapOvs = moved.state().overlayPlanes;
                    EXPECT(snapOvs.size(), 1U);
                    dupFd = snapOvs[0].explicitInFence;
                    EXPECT(dupFd >= 0 && dupFd != pipeFDs[0], true);
                    EXPECT(fcntl(dupFd, F_GETFD) >= 0, true);
                    state.consume(moved);
                    EXPECT(state.overlayPlanes()[0].explicitInFence, -1);
                }
                EXPECT(isFDClosed(dupFd), true);
                close(pipeFDs[0]);

                state.clearOverlayPlanes();
                EXPECT(state.overlayPlanes().empty(), true);
            }

            // Setup mock DRM output + CRTC with 2 overlay planes
            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);
            drm->atomic  = true;

            auto connector                 = makeShared<SDRMConnector>();
            connector->self                = connector;
            connector->backend             = drm;
            connector->id                  = 10;
            connector->status              = DRM_MODE_CONNECTED;
            connector->atomic.propsCached  = true;
            connector->atomic.crtcID       = 40;
            connector->crtc                = makeShared<SDRMCRTC>();
            connector->crtc->id            = 40;
            connector->crtc->backend       = drm;
            connector->crtc->primary       = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);

            auto output          = SP<CDRMOutput>(new CDRMOutput("DP-1", drm, connector));
            output->self         = output;
            output->supportsExplicit = true;
            connector->output    = output;

            EXPECT(output->hasOverlayPlanes(), false);
            EXPECT(output->getOverlayFormats().empty(), true);

            auto ovPlane1 = makeMockPlane(61, DRM_PLANE_TYPE_OVERLAY, drm);
            ovPlane1->formats.emplace_back(SDRMFormat{.drmFormat = DRM_FORMAT_NV12, .modifiers = {DRM_FORMAT_MOD_LINEAR}});
            ovPlane1->props.values.color_encoding   = 301;
            ovPlane1->colorEncoding.bt601           = 0;
            ovPlane1->colorEncoding.bt709           = 1;
            ovPlane1->colorEncoding.bt2020          = 2;
            ovPlane1->props.values.zpos             = 302;
            ovPlane1->zpos.immutable                = false;
            ovPlane1->zpos.min                      = 0;
            ovPlane1->zpos.max                      = 4;
            ovPlane1->props.values.alpha            = 303;
            ovPlane1->alpha.min                     = 0;
            ovPlane1->alpha.max                     = 0xFFFF;
            ovPlane1->props.values.pixel_blend_mode = 304;
            ovPlane1->pixelBlendMode.none           = 0;
            ovPlane1->pixelBlendMode.preMultiplied  = 1;
            ovPlane1->pixelBlendMode.coverage       = 2;

            auto ovPlane2 = makeMockPlane(62, DRM_PLANE_TYPE_OVERLAY, drm);
            ovPlane2->formats.emplace_back(SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}});
            ovPlane2->props.values.zpos  = 312;
            ovPlane2->zpos.immutable     = true;
            ovPlane2->zpos.initial       = 2;
            ovPlane2->zpos.min           = 2;
            ovPlane2->zpos.max           = 2;
            ovPlane2->props.values.alpha = 313;
            ovPlane2->alpha.min          = 0;
            ovPlane2->alpha.max          = 0xFFFF;

            connector->crtc->overlays.emplace_back(ovPlane1);
            connector->crtc->overlays.emplace_back(ovPlane2);
            drm->planes.emplace_back(ovPlane1);
            drm->planes.emplace_back(ovPlane2);

            EXPECT(output->hasOverlayPlanes(), true);
            EXPECT(output->getOverlayFormats().size(), 2U);

            auto mainBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto nv12Buf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1280, 720}, DRM_FORMAT_NV12);
            auto rgbOvBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{400, 300}, DRM_FORMAT_XRGB8888);
            auto mainFB  = makeMockFB(70, mainBuf);
            auto ovFB1   = makeMockFB(81, nv12Buf);
            auto ovFB2   = makeMockFB(82, rgbOvBuf);

            CScopedAtomicObserver observer;

            // TEST_ONLY commit emits all overlay props without mutating live overlay slots
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.test      = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane           = ovPlane1,
                        .fb              = ovFB1,
                        .srcBox          = {0.5, 1.0, 1280.0, 720.0},
                        .dstBox          = {100.0, 50.0, 1280.0, 720.0},
                        .explicitInFence = 42,
                        .opacity         = 0.5F,
                        .colorRange      = AQ_OUTPUT_COLOR_RANGE_LIMITED,
                        .zpos            = 3,
                    },
                    SDRMCommittedOverlay{
                        .plane      = ovPlane2,
                        .fb         = ovFB2,
                        .srcBox     = {0.0, 0.0, 400.0, 300.0},
                        .dstBox     = {1500.0, 700.0, 400.0, 300.0},
                        .opacity    = 1.0F,
                        .colorRange = AQ_OUTPUT_COLOR_RANGE_AUTO,
                        .zpos       = 2,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);

                // Overlay 1: YUV + in_fence + mutable zpos + translucent alpha
                EXPECT(observer.find(61, 201).value_or(0), static_cast<uint64_t>(std::llround(0.5 * 65536.0)));
                EXPECT(observer.find(61, 207).value_or(0), 81ULL);
                EXPECT(observer.find(61, 208).value_or(0), 40ULL);
                EXPECT(observer.find(61, 211).value_or(99), 0ULL);
                EXPECT(observer.find(61, 212).value_or(0), 42ULL);
                EXPECT(observer.find(61, 301).value_or(99), 1ULL);
                EXPECT(observer.find(61, 302).value_or(0), 3ULL);
                EXPECT(observer.find(61, 303).value_or(0), static_cast<uint64_t>(std::llround(0.5 * 65535.0)));

                // Overlay 2: immutable zpos not emitted, opaque alpha not emitted
                EXPECT(observer.find(62, 207).value_or(0), 82ULL);
                EXPECT(observer.find(62, 208).value_or(0), 40ULL);
                EXPECT(observer.find(62, 312).has_value(), false);
                EXPECT(observer.find(62, 313).has_value(), false);

                req.cleanupTest(data);
                EXPECT(connector->overlaySlots.empty(), true);
                EXPECT(nv12Buf->backendPinCount(), 0U);
                EXPECT(rgbOvBuf->backendPinCount(), 0U);
            }

            // Apply real commit with both overlays -> slots pinned, onPresent promotes back -> front
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane   = ovPlane1,
                        .fb      = ovFB1,
                        .srcBox  = {0.0, 0.0, 1280.0, 720.0},
                        .dstBox  = {100.0, 50.0, 1280.0, 720.0},
                        .opacity = 0.5F,
                        .zpos    = 1,
                    },
                    SDRMCommittedOverlay{
                        .plane   = ovPlane2,
                        .fb      = ovFB2,
                        .srcBox  = {0.0, 0.0, 400.0, 300.0},
                        .dstBox  = {1500.0, 700.0, 400.0, 300.0},
                        .opacity = 1.0F,
                        .zpos    = 2,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                req.apply(data);
                connector->applyCommit(data);
                EXPECT(nv12Buf->backendPinCount(), 1U);
                EXPECT(rgbOvBuf->backendPinCount(), 1U);
                EXPECT(connector->overlaySlots.size(), 2U);

                connector->onPresent();
                EXPECT(nv12Buf->backendPinCount(), 1U);
                EXPECT(rgbOvBuf->backendPinCount(), 1U);
            }

            // Next commit drops overlay 2 and restores overlay 1 opacity to 1.0 -> overlay 2 disabled (FB_ID=0, CRTC_ID=0) and overlay 1 resets alpha=0xFFFF
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane   = ovPlane1,
                        .fb      = ovFB1,
                        .srcBox  = {0.0, 0.0, 1280.0, 720.0},
                        .dstBox  = {100.0, 50.0, 1280.0, 720.0},
                        .opacity = 1.0F,
                        .zpos    = 1,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(62, 207).value_or(99), 0ULL);
                EXPECT(observer.find(62, 208).value_or(99), 0ULL);
                EXPECT(observer.find(61, 303).value_or(0), 0xFFFFULL);

                req.apply(data);
                connector->applyCommit(data);
                connector->onPresent();
                EXPECT(rgbOvBuf->backendPinCount(), 0U);
                EXPECT(nv12Buf->backendPinCount(), 1U);
                EXPECT(connector->overlaySlots.size(), 1U);
            }

            // Rollback on failed commit preserves live overlay slots and pin counts
            {
                auto                    ovFB3 = makeMockFB(83, rgbOvBuf);
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane  = ovPlane2,
                        .fb     = ovFB3,
                        .srcBox = {0.0, 0.0, 400.0, 300.0},
                        .dstBox = {0.0, 0.0, 400.0, 300.0},
                    },
                };
                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                req.rollback(data);
                EXPECT(connector->overlaySlots.size(), 1U);
                EXPECT(nv12Buf->backendPinCount(), 1U);
                EXPECT(rgbOvBuf->backendPinCount(), 0U);
            }

            connector->releaseFBReferences();
            EXPECT(nv12Buf->backendPinCount(), 0U);
            EXPECT(connector->overlaySlots.empty(), true);
            connector->output.reset();
            return ret;
        }

        static int testTwoDeepAsyncCommitQueuing() {
            int ret = 0;

            auto backend = makeNullBackend();
            EXPECT(!!backend, true);
            backend->session         = makeShared<CSession>();
            backend->session->active = true;

            auto dev                     = makeMockDevice(-1);
            auto drm                     = makeMockDRMBackend(backend, dev);
            drm->atomic                  = true;
            drm->drmProps.supportsAsyncCommit = true;
            drm->impl                    = makeShared<CDRMAtomicImpl>(drm);

            auto mockSub    = makeUnique<CBlockingMockSubmitter>();
            auto mockSubPtr = mockSub.get();
            drm->commitThread = CDRMCommitThread::create(std::move(mockSub));
            EXPECT(!!drm->commitThread, true);

            auto connector                       = makeShared<SDRMConnector>();
            connector->self                      = connector;
            connector->backend                   = drm;
            connector->id                        = 10;
            connector->status                    = DRM_MODE_CONNECTED;
            connector->refresh                   = 60000;
            connector->atomic.propsCached        = true;
            connector->atomic.crtcID             = 40;
            connector->crtc                      = makeShared<SDRMCRTC>();
            connector->crtc->id                  = 40;
            connector->crtc->backend             = drm;
            connector->crtc->props.values.active = 110;
            connector->crtc->primary             = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            connector->crtc->cursor              = makeMockPlane(55, DRM_PLANE_TYPE_CURSOR, drm);
            drm->crtcs.emplace_back(connector->crtc);
            drm->connectors.emplace_back(connector);

            auto output                = SP<CDRMOutput>(new CDRMOutput("DP-1", drm, connector));
            output->self               = output;
            output->enabledState       = true;
            output->lastCommitNoBuffer = false;
            connector->output          = output;

            auto mode        = makeShared<SOutputMode>();
            mode->pixelSize  = {1920, 1080};
            mode->refreshRate = 60000;
            drmModeModeInfo modeInfo{};
            modeInfo.clock    = 148500;
            modeInfo.hdisplay = 1920;
            modeInfo.htotal   = 2200;
            modeInfo.vdisplay = 1080;
            modeInfo.vtotal   = 1125;
            mode->modeInfo    = modeInfo;

            auto buf1 = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto buf2 = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto buf3 = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto fb1  = makeMockFB(701, buf1);
            auto fb2  = makeMockFB(702, buf2);
            auto fb3  = makeMockFB(703, buf3);
            buf1->attachments.add(makeShared<CDRMBufferAttachment>(fb1));
            buf2->attachments.add(makeShared<CDRMBufferAttachment>(fb2));
            buf3->attachments.add(makeShared<CDRMBufferAttachment>(fb3));

            output->state->setEnabled(true);
            output->state->setMode(mode);
            output->state->setFormat(DRM_FORMAT_XRGB8888);
            output->state->consume(output->state->snapshot());

            std::vector<IOutput::SCommitResult> commitResults;
            std::vector<uint64_t>               presentedIDs;
            auto                                resListener = output->events.commitResult.listen([&](const IOutput::SCommitResult& ev) { commitResults.emplace_back(ev); });
            auto                                presListener = output->events.present.listen([&](const IOutput::SPresentEvent& ev) { presentedIDs.emplace_back(ev.commitID); });

            // 1. Submit Frame 1 via commitAsync
            output->state->setBuffer(buf1);
            const auto SUB1 = output->commitAsync({});
            EXPECT(SUB1.error, 0);
            EXPECT(SUB1.id != 0, true);
            EXPECT(connector->sched.frameInFlight(), true);

            EXPECT(mockSubPtr->waitForCount(1), true);
            pollfd pfd{.fd = drm->commitThread->completionFD(), .events = POLLIN};
            EXPECT(poll(&pfd, 1, 2000), 1);
            backend->dispatchIdle();
            drm->dispatchCommitResults();

            EXPECT(commitResults.size(), 1U);
            EXPECT(commitResults[0].id, SUB1.id);
            EXPECT(commitResults[0].status, IOutput::AQ_OUTPUT_COMMIT_SUBMITTED);
            EXPECT(output->pendingAsyncCommit, 0ULL);
            EXPECT(connector->sched.frameInFlight(), true);
            EXPECT(connector->crtc->pendingFlip.commitID, SUB1.id);

            // 2. While Frame 1 is in flight, tearing and cursor-only async commits are rejected with EBUSY
            output->state->setPresentationMode(AQ_OUTPUT_PRESENTATION_IMMEDIATE);
            output->state->setBuffer(buf2);
            EXPECT(output->commitAsync({}).error, ENOTSUP); // presentationMode bit is not in ASYNC_PROPERTIES
            output->state->consume(output->state->snapshot());
            output->state->setBuffer(buf2);
            EXPECT(output->commitAsync({}).error, EBUSY);
            output->state->setPresentationMode(AQ_OUTPUT_PRESENTATION_VSYNC);
            output->state->consume(output->state->snapshot());

            output->state->markCommitted(COutputState::AQ_OUTPUT_STATE_CURSOR_POS);
            EXPECT(output->commitAsync({}).error, EBUSY);
            output->state->consume(output->state->snapshot());

            // 3. Normal pageflip Frame 2 is staged cleanly while Frame 1 is in flight
            output->state->setBuffer(buf2);
            const auto SUB2 = output->commitAsync({});
            EXPECT(SUB2.error, 0);
            EXPECT(SUB2.id > SUB1.id, true);
            EXPECT(connector->crtc->stagedFlip.has_value(), true);
            EXPECT(connector->crtc->pendingFlip.commitID, SUB1.id);
            // Frame 2 must NOT be submitted yet because queue is blocked on Frame 1
            EXPECT(mockSubPtr->count(), 1U);

            // 4. Attempting a 3rd commit while Frame 2 is staged fails with EBUSY
            output->state->setBuffer(buf3);
            EXPECT(output->commitAsync({}).error, EBUSY);
            output->state->consume(output->state->snapshot());

            backend->dispatchIdle();

            // 5. Complete Frame 1 pageflip -> Frame 1 presents, Frame 2 promotes and submits immediately
            const uintptr_t FLIP1 = mockSubPtr->flipIDAt(0);
            EXPECT(FLIP1 != 0, true);
            drm->handlePageFlip(FLIP1, 1, 100, 0, connector->crtc->id);

            EXPECT(presentedIDs.size(), 1U);
            EXPECT(presentedIDs[0], SUB1.id);
            EXPECT(connector->crtc->stagedFlip.has_value(), false);
            EXPECT(connector->crtc->pendingFlip.commitID, SUB2.id);
            EXPECT(connector->sched.frameInFlight(), true);

            EXPECT(mockSubPtr->waitForCount(2), true);
            EXPECT(poll(&pfd, 1, 2000), 1);
            drm->dispatchCommitResults();

            EXPECT(commitResults.size(), 2U);
            EXPECT(commitResults[1].id, SUB2.id);
            EXPECT(commitResults[1].status, IOutput::AQ_OUTPUT_COMMIT_SUBMITTED);
            EXPECT(output->pendingAsyncCommit, 0ULL);

            // 6. Stage Frame 3 behind Frame 2, then cancel via cancelAsyncOutput -> Frame 3 cancelled, Frame 2 stays in flight
            output->state->setBuffer(buf3);
            const auto SUB3 = output->commitAsync({});
            EXPECT(SUB3.error, 0);
            EXPECT(connector->crtc->stagedFlip.has_value(), true);
            backend->dispatchIdle();

            drm->cancelAsyncOutput(output.get(), true);
            EXPECT(commitResults.size(), 3U);
            EXPECT(commitResults[2].id, SUB3.id);
            EXPECT(commitResults[2].status, IOutput::AQ_OUTPUT_COMMIT_CANCELLED);
            EXPECT(connector->crtc->stagedFlip.has_value(), false);
            EXPECT(connector->crtc->pendingFlip.commitID, SUB2.id);
            EXPECT(connector->sched.frameInFlight(), true);
            EXPECT(buf3->backendPinCount(), 0U);

            // 7. Complete Frame 2 pageflip -> Frame 2 presents, frameInFlight clears
            const uintptr_t FLIP2 = mockSubPtr->flipIDAt(1);
            EXPECT(FLIP2 != 0, true);
            drm->handlePageFlip(FLIP2, 2, 100, 16666, connector->crtc->id);

            EXPECT(presentedIDs.size(), 2U);
            EXPECT(presentedIDs[1], SUB2.id);
            EXPECT(connector->sched.frameInFlight(), false);
            EXPECT(buf1->backendPinCount(), 0U);
            EXPECT(buf2->backendPinCount(), 1U); // currently front

            drm->stopCommitThread();
            connector->releaseFBReferences();
            EXPECT(buf2->backendPinCount(), 0U);
            connector->output.reset();
            drm->connectors.clear();
            return ret;
        }

        static int testStagedFlipTimeoutEarlyEventRecovery() {
            int ret = 0;

            auto backend             = makeNullBackend();
            backend->session         = makeShared<CSession>();
            backend->session->active = true;

            auto dev                          = makeMockDevice(-1);
            auto drm                          = makeMockDRMBackend(backend, dev);
            drm->atomic                       = true;
            drm->drmProps.supportsAsyncCommit = true;
            drm->impl                         = makeShared<CDRMAtomicImpl>(drm);

            auto mockSub      = makeUnique<CBlockingMockSubmitter>();
            auto mockSubPtr   = mockSub.get();
            drm->commitThread = CDRMCommitThread::create(std::move(mockSub), std::chrono::milliseconds{40});
            EXPECT(!!drm->commitThread, true);

            auto connector                       = makeShared<SDRMConnector>();
            connector->self                      = connector;
            connector->backend                   = drm;
            connector->id                        = 10;
            connector->status                    = DRM_MODE_CONNECTED;
            connector->refresh                   = 60000;
            connector->atomic.propsCached        = true;
            connector->atomic.crtcID             = 40;
            connector->crtc                      = makeShared<SDRMCRTC>();
            connector->crtc->id                  = 40;
            connector->crtc->backend             = drm;
            connector->crtc->props.values.active = 110;
            connector->crtc->primary             = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);
            drm->connectors.emplace_back(connector);

            auto output                = SP<CDRMOutput>(new CDRMOutput("DP-1", drm, connector));
            output->self               = output;
            output->enabledState       = true;
            output->lastCommitNoBuffer = false;
            connector->output          = output;

            auto            mode = makeShared<SOutputMode>();
            mode->pixelSize      = {1920, 1080};
            mode->refreshRate    = 60000;
            drmModeModeInfo modeInfo{};
            modeInfo.clock    = 148500;
            modeInfo.hdisplay = 1920;
            modeInfo.htotal   = 2200;
            modeInfo.vdisplay = 1080;
            modeInfo.vtotal   = 1125;
            mode->modeInfo    = modeInfo;

            auto buf1 = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto buf2 = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto fb1  = makeMockFB(711, buf1);
            auto fb2  = makeMockFB(712, buf2);
            buf1->attachments.add(makeShared<CDRMBufferAttachment>(fb1));
            buf2->attachments.add(makeShared<CDRMBufferAttachment>(fb2));

            output->state->setEnabled(true);
            output->state->setMode(mode);
            output->state->setFormat(DRM_FORMAT_XRGB8888);
            output->state->consume(output->state->snapshot());

            struct SPresentRecord {
                uint64_t commitID  = 0;
                bool     presented = false;
            };
            std::vector<IOutput::SCommitResult> commitResults;
            std::vector<SPresentRecord>         presentRecords;
            auto resListener  = output->events.commitResult.listen([&](const IOutput::SCommitResult& ev) { commitResults.emplace_back(ev); });
            auto presListener = output->events.present.listen([&](const IOutput::SPresentEvent& ev) {
                presentRecords.emplace_back(SPresentRecord{.commitID = ev.commitID, .presented = ev.presented});
            });

            // Submit Frame 1 and let its commit result complete while keeping its pageflip pending
            output->state->setBuffer(buf1);
            const auto SUB1 = output->commitAsync({});
            EXPECT(SUB1.error, 0);
            EXPECT(mockSubPtr->waitForCount(1), true);
            pollfd pfd{.fd = drm->commitThread->completionFD(), .events = POLLIN};
            EXPECT(poll(&pfd, 1, 2000), 1);
            backend->dispatchIdle();
            drm->dispatchCommitResults();
            EXPECT(connector->crtc->pendingFlip.commitID, SUB1.id);

            // Stage Frame 2 behind Frame 1
            output->state->setBuffer(buf2);
            const auto SUB2 = output->commitAsync({});
            EXPECT(SUB2.error, 0);
            EXPECT(connector->crtc->stagedFlip.has_value(), true);
            backend->dispatchIdle();

            // Do not complete Frame 1: watchdog expires Frame 1 and submits Frame 2 on the commit thread
            EXPECT(mockSubPtr->waitForCount(2), true);
            EXPECT(poll(&pfd, 1, 2000), 1);
            const uintptr_t FLIP2 = mockSubPtr->flipIDAt(1);
            EXPECT(FLIP2 != 0, true);

            // Frame 2 pageflip event arrives BEFORE dispatchCommitResults() updates CRTC->pendingFlip
            drm->handlePageFlip(FLIP2, 2, 100, 16666, connector->crtc->id);

            // Now dispatch timeout + commit result: Frame 1 invalidates and Frame 2 replays its early pageflip
            drm->dispatchCommitResults();

            EXPECT(commitResults.size(), 2U);
            EXPECT(commitResults[1].id, SUB2.id);
            EXPECT(commitResults[1].status, IOutput::AQ_OUTPUT_COMMIT_SUBMITTED);
            EXPECT(presentRecords.size(), 2U);
            if (presentRecords.size() == 2U) {
                EXPECT(presentRecords[0].commitID, SUB1.id);
                EXPECT(presentRecords[0].presented, false);
                EXPECT(presentRecords[1].commitID, SUB2.id);
                EXPECT(presentRecords[1].presented, true);
            }
            EXPECT(connector->sched.frameInFlight(), false);
            EXPECT(connector->crtc->stagedFlip.has_value(), false);
            EXPECT(buf1->backendPinCount(), 0U);
            EXPECT(buf2->backendPinCount(), 1U);

            drm->stopCommitThread();
            connector->releaseFBReferences();
            EXPECT(buf2->backendPinCount(), 0U);
            connector->output.reset();
            drm->connectors.clear();
            return ret;
        }

        static int testOverlayZposUnderlayAndAlphaResetAfterDisable() {
            int ret = 0;

            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);
            drm->atomic  = true;

            auto connector                = makeShared<SDRMConnector>();
            connector->self               = connector;
            connector->backend            = drm;
            connector->id                 = 10;
            connector->status             = DRM_MODE_CONNECTED;
            connector->atomic.propsCached = true;
            connector->atomic.crtcID      = 40;
            connector->crtc               = makeShared<SDRMCRTC>();
            connector->crtc->id           = 40;
            connector->crtc->backend      = drm;
            connector->crtc->primary      = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);

            connector->crtc->primary->props.values.zpos = 300;
            connector->crtc->primary->zpos.immutable    = false;
            connector->crtc->primary->zpos.min          = 1;
            connector->crtc->primary->zpos.max          = 4;

            auto output              = SP<CDRMOutput>(new CDRMOutput("DP-1", drm, connector));
            output->self             = output;
            output->supportsExplicit = true;
            connector->output        = output;

            // Underlay planes (immutable zpos <= primaryZpos) must be ignored
            auto underlay0 = makeMockPlane(61, DRM_PLANE_TYPE_OVERLAY, drm);
            underlay0->formats.emplace_back(SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}});
            underlay0->props.values.zpos = 311;
            underlay0->zpos.immutable    = true;
            underlay0->zpos.initial      = 0;
            underlay0->zpos.min          = 0;
            underlay0->zpos.max          = 0;

            auto underlayEq = makeMockPlane(62, DRM_PLANE_TYPE_OVERLAY, drm);
            underlayEq->formats.emplace_back(SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}});
            underlayEq->props.values.zpos = 312;
            underlayEq->zpos.immutable    = true;
            underlayEq->zpos.initial      = 1;
            underlayEq->zpos.min          = 1;
            underlayEq->zpos.max          = 1;

            connector->crtc->overlays.emplace_back(underlay0);
            connector->crtc->overlays.emplace_back(underlayEq);
            EXPECT(output->hasOverlayPlanes(), false);
            EXPECT(output->getOverlayFormats().empty(), true);

            auto mainBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto ovBuf   = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{640, 360}, DRM_FORMAT_XRGB8888);
            mainBuf->setModifier(DRM_FORMAT_MOD_LINEAR);
            ovBuf->setModifier(DRM_FORMAT_MOD_LINEAR);
            auto mainFB = makeMockFB(70, mainBuf);
            auto ovFB   = makeMockFB(81, ovBuf);
            mainBuf->attachments.add(makeShared<CDRMBufferAttachment>(mainFB));
            ovBuf->attachments.add(makeShared<CDRMBufferAttachment>(ovFB));

            auto            mode = makeShared<SOutputMode>();
            mode->pixelSize      = {1920, 1080};
            mode->refreshRate    = 60000;
            output->state->setEnabled(true);
            output->state->setMode(mode);
            output->state->setFormat(DRM_FORMAT_XRGB8888);
            output->state->consume(output->state->snapshot());

            // resolveOverlayPlanes via prepareAsyncCommitData rejects underlay-only CRTC
            {
                output->state->setBuffer(mainBuf);
                output->state->setOverlayPlanes({SOverlayPlaneState{
                    .buffer = ovBuf,
                    .srcBox = {0.0, 0.0, 640.0, 360.0},
                    .dstBox = {100.0, 50.0, 640.0, 360.0},
                }});
                auto                           snap = output->state->snapshot();
                SDRMConnectorCommitData        prepData;
                Hyprutils::OS::CFileDescriptor mgpuFence;
                bool                           mgpuAcquired = false, requiresSync = false;
                EXPECT(output->prepareAsyncCommitData(snap, prepData, mgpuFence, mgpuAcquired, requiresSync), false);
                output->state->consume(snap);
            }

            // Adding a plane with mutable zpos above primary makes overlay support available
            auto ovPlane = makeMockPlane(63, DRM_PLANE_TYPE_OVERLAY, drm);
            ovPlane->formats.emplace_back(SDRMFormat{.drmFormat = DRM_FORMAT_XRGB8888, .modifiers = {DRM_FORMAT_MOD_LINEAR}});
            ovPlane->props.values.zpos  = 313;
            ovPlane->zpos.immutable     = false;
            ovPlane->zpos.min           = 0;
            ovPlane->zpos.max           = 4;
            ovPlane->props.values.alpha = 314;
            ovPlane->alpha.min          = 0;
            ovPlane->alpha.max          = 0xFFFF;
            connector->crtc->overlays.emplace_back(ovPlane);

            EXPECT(output->hasOverlayPlanes(), true);

            // resolveOverlayPlanes selects ovPlane (63), never underlays (61/62), and rejects sub-pixel degenerate boxes
            {
                output->state->setBuffer(mainBuf);
                output->state->setOverlayPlanes({SOverlayPlaneState{
                    .buffer = ovBuf,
                    .srcBox = {0.0, 0.0, 640.0, 360.0},
                    .dstBox = {100.0, 50.0, 640.0, 360.0},
                }});
                auto                           snap = output->state->snapshot();
                SDRMConnectorCommitData        prepData;
                Hyprutils::OS::CFileDescriptor mgpuFence;
                bool                           mgpuAcquired = false, requiresSync = false;
                EXPECT(output->prepareAsyncCommitData(snap, prepData, mgpuFence, mgpuAcquired, requiresSync), true);
                const auto& resolved = prepData.overlays;
                EXPECT(resolved.size(), 1U);
                if (resolved.size() == 1U && resolved[0].plane) {
                    EXPECT(resolved[0].plane->id, 63U);
                }
                output->state->consume(snap);
            }
            {
                output->state->setBuffer(mainBuf);
                output->state->setOverlayPlanes({SOverlayPlaneState{
                    .buffer = ovBuf,
                    .srcBox = {0.0, 0.0, 640.0, 360.0},
                    .dstBox = {100.0, 50.0, 0.25, 360.0},
                }});
                auto                           snap = output->state->snapshot();
                SDRMConnectorCommitData        prepData;
                Hyprutils::OS::CFileDescriptor mgpuFence;
                bool                           mgpuAcquired = false, requiresSync = false;
                EXPECT(output->prepareAsyncCommitData(snap, prepData, mgpuFence, mgpuAcquired, requiresSync), false);
                output->state->consume(snap);
            }

            CScopedAtomicObserver observer;

            // 1. Active overlay emits primary mutable zpos = primaryZpos (1) and translucent overlay alpha
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane   = ovPlane,
                        .fb      = ovFB,
                        .srcBox  = {0.0, 0.0, 640.0, 360.0},
                        .dstBox  = {100.0, 50.0, 640.0, 360.0},
                        .opacity = 0.5F,
                        .zpos    = 0,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 300).value_or(99), 1ULL);
                EXPECT(observer.find(63, 313).value_or(0), 2ULL);
                EXPECT(observer.find(63, 314).value_or(0), static_cast<uint64_t>(std::llround(0.5 * 65535.0)));

                req.apply(data);
                connector->applyCommit(data);
                connector->onPresent();
            }

            // 2. Disable overlay completely so its active overlay slot is erased
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 300).has_value(), false);
                EXPECT(observer.find(63, 207).value_or(99), 0ULL);
                EXPECT(observer.find(63, 208).value_or(99), 0ULL);

                req.apply(data);
                connector->applyCommit(data);
                connector->onPresent();
                EXPECT(connector->overlaySlots.empty(), true);
            }

            // 3. Re-enable overlay with opacity == 1.0F: persistent alpha.dirty restores full 0xFFFF opacity
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane   = ovPlane,
                        .fb      = ovFB,
                        .srcBox  = {0.0, 0.0, 640.0, 360.0},
                        .dstBox  = {100.0, 50.0, 640.0, 360.0},
                        .opacity = 1.0F,
                        .zpos    = 0,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 300).value_or(99), 1ULL);
                EXPECT(observer.find(63, 314).value_or(0), 0xFFFFULL);

                req.apply(data);
                connector->applyCommit(data);
                connector->onPresent();
            }

            // 4. Subsequent opaque commit does not redundantly re-emit alpha
            observer.clear();
            {
                SDRMConnectorCommitData data;
                data.enabled   = true;
                data.mainFB    = mainFB;
                data.committed = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.overlays  = {
                    SDRMCommittedOverlay{
                        .plane   = ovPlane,
                        .fb      = ovFB,
                        .srcBox  = {0.0, 0.0, 640.0, 360.0},
                        .dstBox  = {100.0, 50.0, 640.0, 360.0},
                        .opacity = 1.0F,
                        .zpos    = 0,
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(63, 314).has_value(), false);
            }

            connector->releaseFBReferences();
            connector->output.reset();
            return ret;
        }

        static int testPlaneBoxFiniteClampingAndDegenerateRejection() {
            int ret = 0;

            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);
            drm->atomic  = true;

            auto connector                = makeShared<SDRMConnector>();
            connector->self               = connector;
            connector->backend            = drm;
            connector->id                 = 10;
            connector->status             = DRM_MODE_CONNECTED;
            connector->atomic.propsCached = true;
            connector->atomic.crtcID      = 40;
            connector->crtc               = makeShared<SDRMCRTC>();
            connector->crtc->id           = 40;
            connector->crtc->backend      = drm;
            connector->crtc->primary      = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);

            auto mainBuf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1920, 1080}, DRM_FORMAT_XRGB8888);
            auto mainFB  = makeMockFB(70, mainBuf);

            CScopedAtomicObserver observer;

            auto tryBox = [&](const Hyprutils::Math::CBox& srcBox, const Hyprutils::Math::CBox& dstBox) {
                observer.clear();
                SDRMConnectorCommitData data;
                data.enabled    = true;
                data.mainFB     = mainFB;
                data.committed  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.primaryBox = SPlaneBox{.srcBox = srcBox, .dstBox = dstBox};

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                return req.failed;
            };

            const double NAN_VAL = std::numeric_limits<double>::quiet_NaN();
            const double INF_VAL = std::numeric_limits<double>::infinity();

            // Non-finite coordinates must fail cleanly without emitting plane properties
            EXPECT(tryBox({NAN_VAL, 0.0, 100.0, 100.0}, {0.0, 0.0, 100.0, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);
            EXPECT(tryBox({0.0, 0.0, 100.0, 100.0}, {INF_VAL, 0.0, 100.0, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);
            EXPECT(tryBox({0.0, 0.0, INF_VAL, 100.0}, {0.0, 0.0, 100.0, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);

            // Sub-pixel boxes that round to 0 for CRTC_W, CRTC_H, SRC_W, or SRC_H must fail
            EXPECT(tryBox({0.0, 0.0, 100.0, 100.0}, {0.0, 0.0, 0.25, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);
            EXPECT(tryBox({0.0, 0.0, 100.0, 100.0}, {0.0, 0.0, 100.0, 0.25}), true);
            EXPECT(observer.countForObject(50), 0U);
            EXPECT(tryBox({0.0, 0.0, 1e-6, 100.0}, {0.0, 0.0, 100.0, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);
            EXPECT(tryBox({0.0, 0.0, 100.0, 1e-6}, {0.0, 0.0, 100.0, 100.0}), true);
            EXPECT(observer.countForObject(50), 0U);

            // Out-of-range finite coordinates clamp to DRM property bounds
            EXPECT(tryBox({-50.0, 1e9, 1e9, 100.0}, {-1e12, 1e12, 1e12, 100.0}), false);
            EXPECT(observer.find(50, 201).value_or(99), 0ULL);
            EXPECT(observer.find(50, 202).value_or(0), static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()));
            EXPECT(observer.find(50, 203).value_or(0), static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()));
            EXPECT(observer.find(50, 209).value_or(0), static_cast<uint64_t>(static_cast<int64_t>(std::numeric_limits<int32_t>::min())));
            EXPECT(observer.find(50, 210).value_or(0), static_cast<uint64_t>(std::numeric_limits<int32_t>::max()));
            EXPECT(observer.find(50, 205).value_or(0), static_cast<uint64_t>(std::numeric_limits<int32_t>::max()));
            EXPECT(observer.find(50, 206).value_or(0), 100ULL);

            return ret;
        }

        static int testWideColorGamutSnapshotConsistency() {
            int ret = 0;

            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);
            drm->atomic  = true;

            auto connector                = makeShared<SDRMConnector>();
            connector->self               = connector;
            connector->backend            = drm;
            connector->id                 = 10;
            connector->status             = DRM_MODE_CONNECTED;
            connector->atomic.propsCached = true;
            connector->atomic.crtcID      = 40;
            connector->crtc               = makeShared<SDRMCRTC>();
            connector->crtc->id           = 40;
            connector->crtc->backend      = drm;
            connector->crtc->primary      = makeMockPlane(50, DRM_PLANE_TYPE_PRIMARY, drm);
            drm->crtcs.emplace_back(connector->crtc);

            auto output       = SP<CDRMOutput>(new CDRMOutput("DP-1", drm, connector));
            output->self      = output;
            connector->output = output;

            auto ovPlane                                      = makeMockPlane(61, DRM_PLANE_TYPE_OVERLAY, drm);
            connector->crtc->primary->props.values.color_encoding = 301;
            connector->crtc->primary->colorEncoding.bt601         = 0;
            connector->crtc->primary->colorEncoding.bt709         = 1;
            connector->crtc->primary->colorEncoding.bt2020        = 2;
            ovPlane->props.values.color_encoding                  = 301;
            ovPlane->colorEncoding.bt601                          = 0;
            ovPlane->colorEncoding.bt709                          = 1;
            ovPlane->colorEncoding.bt2020                         = 2;

            auto nv12Buf = makeShared<CTestFormatBuffer>(Hyprutils::Math::Vector2D{1280, 720}, DRM_FORMAT_NV12);
            auto mainFB  = makeMockFB(70, nv12Buf);
            auto ovFB    = makeMockFB(81, nv12Buf);

            CScopedAtomicObserver observer;

            // Live output state has WCG=false, snapshot has WCG=true -> must emit BT.2020 (2) on both planes
            output->state->setWideColorGamut(false);
            {
                SDRMConnectorCommitData data;
                data.enabled                    = true;
                data.mainFB                     = mainFB;
                data.committed                  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.outputState.wideColorGamut = true;
                data.overlays                   = {
                    SDRMCommittedOverlay{
                        .plane  = ovPlane,
                        .fb     = ovFB,
                        .srcBox = {0.0, 0.0, 1280.0, 720.0},
                        .dstBox = {0.0, 0.0, 1280.0, 720.0},
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 301).value_or(99), 2ULL);
                EXPECT(observer.find(61, 301).value_or(99), 2ULL);
            }

            // Live output state has WCG=true, snapshot has WCG=false -> must emit BT.709 (1) on both planes
            observer.clear();
            output->state->setWideColorGamut(true);
            {
                SDRMConnectorCommitData data;
                data.enabled                    = true;
                data.mainFB                     = mainFB;
                data.committed                  = COutputState::AQ_OUTPUT_STATE_BUFFER;
                data.outputState.wideColorGamut = false;
                data.overlays                   = {
                    SDRMCommittedOverlay{
                        .plane  = ovPlane,
                        .fb     = ovFB,
                        .srcBox = {0.0, 0.0, 1280.0, 720.0},
                        .dstBox = {0.0, 0.0, 1280.0, 720.0},
                    },
                };

                CDRMAtomicRequest req(drm);
                req.addConnector(connector, data);
                EXPECT(req.failed, false);
                EXPECT(observer.find(50, 301).value_or(99), 1ULL);
                EXPECT(observer.find(61, 301).value_or(99), 1ULL);
            }

            connector->output.reset();
            return ret;
        }
    };
}

int main() {
    return Aquamarine::CDRMSafetyTestHelper::runAll();
}

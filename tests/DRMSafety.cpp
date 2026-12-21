#include "AsyncCommit.hpp"
#include "Props.hpp"
#include "SyncDeadline.hpp"
#include "shared.hpp"
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/backend/drm/Atomic.hpp>
#include <aquamarine/output/Output.hpp>

#include <cerrno>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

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
            attrs.success = true;
            attrs.size    = size;
            attrs.format  = m_format;
            attrs.planes  = 1;
            attrs.fds[0]  = -1;
            return attrs;
        }

      private:
        uint32_t m_format = DRM_FORMAT_INVALID;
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
                auto         asyncData            = makeUnique<CDRMAsyncCommitData>(state.snapshot());
                auto&        data                 = asyncData->commitData;
                data.enabled                      = true;
                data.mainFB                       = mainFB;
                data.cursorVisible                = true;
                data.committed                    = COutputState::AQ_OUTPUT_STATE_CURSOR_POS;
                data.cursorPos                    = {100, 200};
                data.cursorHotspot                = {10, 20};
                data.deferCursorPos               = true;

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

            SDRMPlaneExtProps ext;
            ext.colorEncodingProp = 301;
            ext.bt601             = 0;
            ext.bt709             = 1;
            ext.bt2020            = 2;

            // HD 8-bit YUV defaults to BT.709
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 1920, 1080, false, ext).value_or(99), 1U);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_YUYV, 1280, 720, false, ext).value_or(99), 1U);
            // SD 8-bit YUV selects BT.601 (enum value 0 must be preserved)
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 640, 480, false, ext).has_value(), true);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 640, 480, false, ext).value_or(99), 0U);
            // 10-bit P010 and WCG prefer BT.2020
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_P010, 3840, 2160, false, ext).value_or(99), 2U);
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_NV12, 1920, 1080, true, ext).value_or(99), 2U);
            // RGB never sets COLOR_ENCODING
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_XRGB8888, 1920, 1080, false, ext).has_value(), false);

            // Fallback when BT.2020 is unavailable on hardware
            SDRMPlaneExtProps noBt2020 = ext;
            noBt2020.bt2020.reset();
            EXPECT(selectDRMPlaneColorEncoding(DRM_FORMAT_P010, 3840, 2160, false, noBt2020).value_or(99), 1U);

            // Verify CDRMAtomicRequest::planeProps emits COLOR_RANGE + COLOR_ENCODING on YUV and skips on RGB
            auto backend = makeNullBackend();
            auto dev     = makeMockDevice(-1);
            auto drm     = makeMockDRMBackend(backend, dev);

            auto plane                         = makeShared<SDRMPlane>();
            plane->id                          = 60;
            plane->props.values.src_x          = 201;
            plane->props.values.src_y          = 202;
            plane->props.values.src_w          = 203;
            plane->props.values.src_h          = 204;
            plane->props.values.crtc_w         = 205;
            plane->props.values.crtc_h         = 206;
            plane->props.values.fb_id          = 207;
            plane->props.values.crtc_id        = 208;
            plane->props.values.crtc_x         = 209;
            plane->props.values.crtc_y         = 210;
            plane->props.values.color_range    = 211;
            plane->colorRange.values.Limited_YCbCr = 0;
            plane->colorRange.values.Full_YCbCr    = 1;
            setDRMPlaneExt(plane.get(), ext);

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

            eraseDRMPlaneExt(plane.get());
            EXPECT(getDRMPlaneExt(plane.get()).has_value(), false);

            return ret;
        }
    };
}

int main() {
    return Aquamarine::CDRMSafetyTestHelper::runAll();
}

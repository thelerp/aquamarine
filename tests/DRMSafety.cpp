#include "AsyncCommit.hpp"
#include "shared.hpp"
#include <aquamarine/backend/Backend.hpp>
#include <aquamarine/backend/DRM.hpp>
#include <aquamarine/backend/drm/Atomic.hpp>
#include <aquamarine/output/Output.hpp>

#include <cerrno>
#include <fcntl.h>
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
    };
}

int main() {
    return Aquamarine::CDRMSafetyTestHelper::runAll();
}

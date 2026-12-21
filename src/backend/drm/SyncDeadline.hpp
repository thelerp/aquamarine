#pragma once

#include <aquamarine/buffer/Buffer.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <xf86drmMode.h>

#if defined(__linux__)
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Aquamarine::DRMUtil {
    constexpr std::chrono::microseconds DEFAULT_VBLANK_DURATION{1000};
    constexpr std::chrono::microseconds MIN_VBLANK_DURATION{100};
    constexpr std::chrono::microseconds MAX_VBLANK_DURATION{5000};
    constexpr std::chrono::microseconds DEADLINE_SLACK{1000};

    inline std::chrono::microseconds modeVBlankDuration(const drmModeModeInfo& modeInfo) noexcept {
        if (modeInfo.clock == 0 || modeInfo.htotal == 0 || modeInfo.vtotal <= modeInfo.vdisplay)
            return DEFAULT_VBLANK_DURATION;

        const int64_t vblankUs =
            (static_cast<int64_t>(modeInfo.vtotal - modeInfo.vdisplay) * static_cast<int64_t>(modeInfo.htotal) * 1000LL) / static_cast<int64_t>(modeInfo.clock);
        return std::chrono::microseconds{std::clamp<int64_t>(vblankUs, MIN_VBLANK_DURATION.count(), MAX_VBLANK_DURATION.count())};
    }

    inline std::chrono::steady_clock::time_point syncDeadlineForTarget(std::chrono::steady_clock::time_point targetPresentation,
                                                                       const drmModeModeInfo&                modeInfo) noexcept {
        return targetPresentation - (modeVBlankDuration(modeInfo) + DEADLINE_SLACK);
    }

    inline void setSyncDeadlineFd(int syncFd, std::chrono::steady_clock::time_point target) noexcept {
#if defined(__linux__) && defined(SYNC_IOC_SET_DEADLINE)
        if (syncFd < 0)
            return;

        const auto deadlineNs = std::chrono::duration_cast<std::chrono::nanoseconds>(target.time_since_epoch()).count();
        if (deadlineNs <= 0)
            return;

        sync_set_deadline deadlineArgs{
            .deadline_ns = static_cast<uint64_t>(deadlineNs),
            .pad         = 0,
        };
        ioctl(syncFd, SYNC_IOC_SET_DEADLINE, &deadlineArgs);
#else
        (void)syncFd;
        (void)target;
#endif
    }

    // Hint the GPU scheduler about the target vblank so low-power clocks boost in time.
    inline void setSyncDeadline(IBuffer* dmabufBuffer, std::chrono::steady_clock::time_point target) noexcept {
#if defined(__linux__) && defined(SYNC_IOC_SET_DEADLINE) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
        if (!dmabufBuffer)
            return;

        const auto attrs = dmabufBuffer->dmabuf();
        if (!attrs.success || attrs.fds[0] < 0)
            return;

        dma_buf_export_sync_file exportArgs{
            .flags = DMA_BUF_SYNC_READ,
            .fd    = -1,
        };
        if (ioctl(attrs.fds[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exportArgs) == 0 && exportArgs.fd >= 0) {
            setSyncDeadlineFd(exportArgs.fd, target);
            close(exportArgs.fd);
        }
#else
        (void)dmabufBuffer;
        (void)target;
#endif
    }
}

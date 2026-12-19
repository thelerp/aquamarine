#pragma once

#include <aquamarine/buffer/Buffer.hpp>

#include <chrono>
#include <cstdint>

#if defined(__linux__)
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Aquamarine::DRMUtil {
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
            sync_set_deadline deadlineArgs{
                .deadline_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(target.time_since_epoch()).count()),
                .pad         = 0,
            };
            ioctl(exportArgs.fd, SYNC_IOC_SET_DEADLINE, &deadlineArgs);
            close(exportArgs.fd);
        }
#else
        (void)dmabufBuffer;
        (void)target;
#endif
    }
}

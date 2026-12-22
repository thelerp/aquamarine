#include "CommitThread.hpp"

#include <algorithm>
#include <cerrno>
#include <exception>
#include <limits>
#include <sys/eventfd.h>
#include <unistd.h>
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#if defined(AQUAMARINE_HAS_SYSTEMD)
#include <systemd/sd-bus.h>
#endif
#endif

using namespace Aquamarine;
using namespace Hyprutils::Memory;
using namespace Hyprutils::OS;

Aquamarine::IDRMCommitThreadData::~IDRMCommitThreadData() {
    ;
}

Aquamarine::SDRMCommitThreadRequest::SDRMCommitThreadRequest()                                                 = default;
Aquamarine::SDRMCommitThreadRequest::SDRMCommitThreadRequest(SDRMCommitThreadRequest&&)                        = default;
Aquamarine::SDRMCommitThreadRequest& Aquamarine::SDRMCommitThreadRequest::operator=(SDRMCommitThreadRequest&&) = default;
Aquamarine::SDRMCommitThreadRequest::~SDRMCommitThreadRequest()                                                = default;

Aquamarine::IDRMCommitSubmitter::~IDRMCommitSubmitter() {
    ;
}

Aquamarine::CDRMCommitThread::SResult::SResult()                                                   = default;
Aquamarine::CDRMCommitThread::SResult::SResult(SResult&&)                                          = default;
Aquamarine::CDRMCommitThread::SResult& Aquamarine::CDRMCommitThread::SResult::operator=(SResult&&) = default;
Aquamarine::CDRMCommitThread::SResult::~SResult()                                                  = default;

CUniquePointer<CDRMCommitThread> Aquamarine::CDRMCommitThread::create(CUniquePointer<IDRMCommitSubmitter> submitter, std::chrono::milliseconds pageflipTimeout) {
    if (!submitter)
        return nullptr;

    auto thread = CUniquePointer<CDRMCommitThread>{new CDRMCommitThread(std::move(submitter), pageflipTimeout)};
    if (!thread->m_completionFD.isValid())
        return nullptr;

    thread->m_thread = std::thread([threadPtr = thread.get()] { threadPtr->run(); });
    return thread;
}

Aquamarine::CDRMCommitThread::CDRMCommitThread(CUniquePointer<IDRMCommitSubmitter> submitter, std::chrono::milliseconds pageflipTimeout) :
    m_submitter(std::move(submitter)), m_pageflipTimeout(pageflipTimeout), m_completionFD(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    ;
}

Aquamarine::CDRMCommitThread::~CDRMCommitThread() {
    stop();
}

std::optional<uint64_t> Aquamarine::CDRMCommitThread::enqueue(CUniquePointer<SDRMCommitThreadRequest>&& request) {
    if (!request || !request->data || request->id != 0 || request->ownerID == 0 || request->queueKey == 0)
        return std::nullopt;

    uint64_t commitID = 0;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        constexpr size_t            MAX_QUEUED_REQUESTS = 64;
        if (m_stopping || m_cancelledOwners.contains(request->ownerID) || m_queue.size() >= MAX_QUEUED_REQUESTS)
            return std::nullopt;

        ++m_lastCommitID;
        if (m_lastCommitID == 0)
            ++m_lastCommitID;

        commitID    = m_lastCommitID;
        request->id = commitID;

        m_queue.emplace_back(SQueuedRequest{
            .sequence = ++m_lastSequence,
            .request  = std::move(request),
        });
    }

    m_queueCondition.notify_one();
    return commitID;
}

size_t Aquamarine::CDRMCommitThread::cancelOwner(uint64_t ownerID) {
    if (ownerID == 0)
        return 0;

    std::vector<CUniquePointer<SDRMCommitThreadRequest>> requests;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        ++m_cancelledOwners[ownerID];
    }

    requests = takeOwnerRequests(ownerID);

    std::unordered_set<uint64_t> cancelledQueues;
    for (const auto& request : requests)
        cancelledQueues.emplace(request->queueKey);

    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        m_queueCondition.wait(
            lock, [this, ownerID, &cancelledQueues] { return !m_activeRequest || (m_activeRequest->ownerID != ownerID && !cancelledQueues.contains(m_activeRequest->queueKey)); });
    }

    for (auto& request : requests) {
        SResult result;
        result.request     = std::move(request);
        result.status      = AQ_DRM_COMMIT_THREAD_CANCELLED;
        result.error       = ECANCELED;
        result.completedAt = std::chrono::steady_clock::now();
        appendResult(std::move(result));
    }

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        std::erase_if(m_blockedQueues, [ownerID](const auto& entry) { return entry.second.ownerID == ownerID; });
        for (const auto QUEUE : cancelledQueues)
            m_cancellingQueues.erase(QUEUE);
        if (const auto IT = m_cancelledOwners.find(ownerID); IT != m_cancelledOwners.end()) {
            if (--IT->second == 0)
                m_cancelledOwners.erase(IT);
        }
    }

    m_queueCondition.notify_one();

    return requests.size();
}

bool Aquamarine::CDRMCommitThread::pauseQueue(uint64_t queueKey) {
    if (queueKey == 0)
        return false;

    std::unique_lock<std::mutex> lock(m_queueMutex);
    ++m_pausedQueues[queueKey];
    m_queueCondition.wait(lock, [this, queueKey] { return !m_activeRequest || m_activeRequest->queueKey != queueKey; });
    return true;
}

bool Aquamarine::CDRMCommitThread::resumeQueue(uint64_t queueKey) {
    if (queueKey == 0)
        return false;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        const auto                  PAUSE = m_pausedQueues.find(queueKey);
        if (PAUSE == m_pausedQueues.end())
            return false;
        if (--PAUSE->second == 0)
            m_pausedQueues.erase(PAUSE);
    }

    m_queueCondition.notify_one();
    return true;
}

void Aquamarine::CDRMCommitThread::ensureQueueBlocked(uint64_t queueKey, uint64_t commitID, uint64_t ownerID) {
    if (queueKey == 0 || commitID == 0)
        return;

    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (m_blockedQueues.contains(queueKey))
        return;

    auto deadline = std::chrono::steady_clock::time_point::max();
    if (m_pageflipTimeout.count() > 0)
        deadline = std::chrono::steady_clock::now() + m_pageflipTimeout;

    m_blockedQueues[queueKey] = SBlocker{
        .commitID = commitID,
        .ownerID  = ownerID,
        .deadline = deadline,
    };
}

bool Aquamarine::CDRMCommitThread::releaseQueue(uint64_t queueKey, uint64_t commitID) {
    if (queueKey == 0 || commitID == 0)
        return false;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        const auto                  BLOCKER = m_blockedQueues.find(queueKey);
        if (BLOCKER == m_blockedQueues.end() || BLOCKER->second.commitID != commitID)
            return false;

        m_blockedQueues.erase(BLOCKER);
    }

    m_queueCondition.notify_one();
    return true;
}

void Aquamarine::CDRMCommitThread::stop() {
    std::lock_guard<std::mutex>                          stopLock(m_stopMutex);

    std::vector<CUniquePointer<SDRMCommitThreadRequest>> cancelled;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        if (!m_stopping) {
            m_stopping = true;
            cancelled.reserve(m_queue.size());
            for (auto& queued : m_queue)
                cancelled.emplace_back(std::move(queued.request));
            m_queue.clear();
        }
    }

    m_queueCondition.notify_one();
    if (m_thread.joinable() && m_thread.get_id() == std::this_thread::get_id())
        std::terminate();

    if (m_thread.joinable())
        m_thread.join();

    for (auto& request : cancelled) {
        SResult result;
        result.request     = std::move(request);
        result.status      = AQ_DRM_COMMIT_THREAD_CANCELLED;
        result.error       = ECANCELED;
        result.completedAt = std::chrono::steady_clock::now();
        appendResult(std::move(result));
    }

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_activeRequest.reset();
        m_blockedQueues.clear();
    }
}

std::vector<CDRMCommitThread::SResult> Aquamarine::CDRMCommitThread::stopAndDrain() {
    stop();
    return drainResults();
}

int Aquamarine::CDRMCommitThread::completionFD() const {
    return m_completionFD.get();
}

std::vector<CDRMCommitThread::SResult> Aquamarine::CDRMCommitThread::drainResults() {
    std::vector<SResult> results;
    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        results = std::move(m_results);
        m_results.clear();
        drainCompletionFDLocked();
    }

    return results;
}

std::vector<CDRMCommitThread::STimeoutEvent> Aquamarine::CDRMCommitThread::drainTimeouts() {
    std::vector<STimeoutEvent> timeouts;
    {
        std::lock_guard<std::mutex> lock(m_resultMutex);
        timeouts = std::move(m_timeouts);
        m_timeouts.clear();
        drainCompletionFDLocked();
    }

    return timeouts;
}

bool Aquamarine::CDRMCommitThread::accepting() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return !m_stopping;
}

size_t Aquamarine::CDRMCommitThread::queued() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_queue.size();
}

bool Aquamarine::CDRMCommitThread::submitting() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_activeRequest.has_value();
}

size_t Aquamarine::CDRMCommitThread::cancelledOwnersCount() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_cancelledOwners.size();
}

size_t Aquamarine::CDRMCommitThread::blockedQueuesCount() const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_blockedQueues.size();
}

std::chrono::microseconds Aquamarine::CDRMCommitThread::additionalSafetyMargin(uint64_t queueKey) const {
    std::lock_guard<std::mutex> lock(m_queueMutex);
    const auto                  it = m_additionalSafetyMargins.find(queueKey);
    return it == m_additionalSafetyMargins.end() ? std::chrono::microseconds{0} : it->second;
}

std::chrono::microseconds Aquamarine::CDRMCommitThread::computeNextSafetyMargin(std::chrono::microseconds current, std::chrono::microseconds lateness) noexcept {
    if (current < std::chrono::microseconds{0})
        current = std::chrono::microseconds{0};

    if (lateness > std::chrono::microseconds{0}) {
        const auto bump = std::max(lateness, MIN_LATE_SAFETY_BUMP);
        return std::min(MAX_ADDITIONAL_SAFETY_MARGIN, current + bump);
    }

    if (current <= std::chrono::microseconds{0})
        return std::chrono::microseconds{0};

    const auto decay = std::max(current / 10, EARLY_SAFETY_DECAY_STEP);
    return current > decay ? current - decay : std::chrono::microseconds{0};
}

namespace {
#if defined(__linux__)
    void promoteCommitThreadPriority() {
        pthread_setname_np(pthread_self(), "aq-drm-commit");
        prctl(PR_SET_TIMERSLACK, 10'000, 0, 0, 0);

        const int minPrio = sched_get_priority_min(SCHED_RR);
        if (minPrio < 0)
            return;

        sched_param sp{};
        sp.sched_priority = minPrio;
        if (sched_setscheduler(0, SCHED_RR | SCHED_RESET_ON_FORK, &sp) == 0)
            return;

#if defined(AQUAMARINE_HAS_SYSTEMD)
        sd_bus* bus = nullptr;
        if (sd_bus_open_system(&bus) < 0 || !bus)
            return;
        sd_bus_set_method_call_timeout(bus, 250'000);

        constexpr const char* RTKIT_SVC   = "org.freedesktop.RealtimeKit1";
        constexpr const char* RTKIT_PATH  = "/org/freedesktop/RealtimeKit1";
        constexpr const char* RTKIT_IFACE = "org.freedesktop.RealtimeKit1";

        int32_t               maxPrio    = 0;
        int64_t               maxRtTime  = 0;
        const bool            haveLimits = sd_bus_get_property_trivial(bus, RTKIT_SVC, RTKIT_PATH, RTKIT_IFACE, "MaxRealtimePriority", nullptr, 'i', &maxPrio) >= 0 &&
            sd_bus_get_property_trivial(bus, RTKIT_SVC, RTKIT_PATH, RTKIT_IFACE, "RTTimeUSecMax", nullptr, 'x', &maxRtTime) >= 0 && maxPrio >= 1 && maxRtTime > 0;

        if (haveLimits) {
            rlimit rl{};
            if (getrlimit(RLIMIT_RTTIME, &rl) == 0) {
                const auto cap = static_cast<rlim_t>(maxRtTime);
                if (rl.rlim_cur > cap || rl.rlim_max > cap) {
                    rl.rlim_max = std::min(rl.rlim_max, cap);
                    rl.rlim_cur = std::min(rl.rlim_cur, rl.rlim_max);
                    setrlimit(RLIMIT_RTTIME, &rl);
                }
            }

            const auto tid  = static_cast<uint64_t>(syscall(SYS_gettid));
            const auto prio = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(minPrio), 1, maxPrio));
            sd_bus_call_method(bus, RTKIT_SVC, RTKIT_PATH, RTKIT_IFACE, "MakeThreadRealtime", nullptr, nullptr, "tu", tid, prio);
        }

        sd_bus_flush_close_unref(bus);
#endif
    }
#endif
}

void Aquamarine::CDRMCommitThread::run() {
#if defined(__linux__)
    promoteCommitThreadPriority();
#endif
    while (true) {
        CUniquePointer<SDRMCommitThreadRequest> request;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            request = takeNextRequest(lock);
        }

        if (!request)
            return;

        const auto SUBMIT_RESULT = m_submitter->submit(request->id, *request->data);
        const auto COMPLETED_AT  = std::chrono::steady_clock::now();

        const bool HAS_TARGET      = request->targetPresentation.has_value();
        const auto TARGET_DEADLINE = HAS_TARGET ? (*request->targetPresentation - request->vblankDuration) : std::chrono::steady_clock::time_point::max();
        const auto LATENESS_NS     = HAS_TARGET ? std::chrono::duration_cast<std::chrono::nanoseconds>(COMPLETED_AT - TARGET_DEADLINE) : std::chrono::nanoseconds{0};
        const auto LATENESS        = LATENESS_NS > std::chrono::nanoseconds{0} ?
            std::chrono::microseconds{std::max<int64_t>(1, (LATENESS_NS.count() + 999) / 1000)} :
            std::chrono::duration_cast<std::chrono::microseconds>(LATENESS_NS);

        SResult    result;
        result.status       = SUBMIT_RESULT.submitted ? AQ_DRM_COMMIT_THREAD_SUBMITTED : AQ_DRM_COMMIT_THREAD_FAILED;
        result.error        = SUBMIT_RESULT.submitted ? 0 : (SUBMIT_RESULT.error > 0 ? SUBMIT_RESULT.error : EIO);
        result.missedTarget = SUBMIT_RESULT.submitted && HAS_TARGET && COMPLETED_AT > TARGET_DEADLINE;
        result.completedAt  = COMPLETED_AT;
        result.request      = std::move(request);
        appendResult(std::move(result));

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            const auto&                 REQUEST = *m_activeRequest;
            if (SUBMIT_RESULT.submitted && HAS_TARGET) {
                const auto marginIt      = m_additionalSafetyMargins.find(REQUEST.queueKey);
                const auto currentMargin = marginIt != m_additionalSafetyMargins.end() ? marginIt->second : std::chrono::microseconds{0};
                const auto nextMargin    = computeNextSafetyMargin(currentMargin, LATENESS);
                if (nextMargin > std::chrono::microseconds{0})
                    m_additionalSafetyMargins[REQUEST.queueKey] = nextMargin;
                else
                    m_additionalSafetyMargins.erase(REQUEST.queueKey);
            }

            const auto BLOCKER = m_blockedQueues.find(REQUEST.queueKey);
            if (BLOCKER != m_blockedQueues.end() && BLOCKER->second.commitID == REQUEST.commitID) {
                if (!SUBMIT_RESULT.submitted)
                    m_blockedQueues.erase(BLOCKER);
                else if (m_pageflipTimeout.count() > 0)
                    BLOCKER->second.deadline = COMPLETED_AT + m_pageflipTimeout;
            }

            m_activeRequest.reset();
        }

        m_queueCondition.notify_all();
    }
}

CUniquePointer<SDRMCommitThreadRequest> Aquamarine::CDRMCommitThread::takeNextRequest(std::unique_lock<std::mutex>& lock) {
    while (true) {
        if (m_stopping)
            return nullptr;

        const auto                                           NOW = std::chrono::steady_clock::now();
        std::optional<std::chrono::steady_clock::time_point> earliestWake;

        std::vector<STimeoutEvent>                           expired;
        for (auto it = m_blockedQueues.begin(); it != m_blockedQueues.end();) {
            if (it->second.deadline <= NOW) {
                expired.emplace_back(STimeoutEvent{
                    .queueKey = it->first,
                    .commitID = it->second.commitID,
                    .ownerID  = it->second.ownerID,
                });
                it = m_blockedQueues.erase(it);
                continue;
            }

            if (it->second.deadline < std::chrono::steady_clock::time_point::max()) {
                if (!earliestWake || it->second.deadline < *earliestWake)
                    earliestWake = it->second.deadline;
            }
            ++it;
        }

        if (!expired.empty()) {
            lock.unlock();
            appendTimeouts(std::move(expired));
            lock.lock();
            continue;
        }

        std::unordered_set<uint64_t>                         seenQueues;
        std::optional<size_t>                                candidate;
        std::chrono::steady_clock::time_point                candidateDeadline = std::chrono::steady_clock::time_point::max();
        uint64_t                                             candidateSequence = std::numeric_limits<uint64_t>::max();

        for (size_t i = 0; i < m_queue.size(); ++i) {
            const auto& QUEUED = m_queue.at(i);
            const auto  KEY    = QUEUED.request->queueKey;

            if (!seenQueues.emplace(KEY).second || m_blockedQueues.contains(KEY) || m_pausedQueues.contains(KEY) || m_cancellingQueues.contains(KEY) ||
                m_cancelledOwners.contains(QUEUED.request->ownerID))
                continue;

            auto submitAt = QUEUED.request->submitAt.value_or(std::chrono::steady_clock::time_point::min());
            if (QUEUED.request->submitAt.has_value() && QUEUED.request->targetPresentation.has_value()) {
                if (const auto marginIt = m_additionalSafetyMargins.find(KEY); marginIt != m_additionalSafetyMargins.end())
                    submitAt -= marginIt->second;
            }
            if (submitAt > NOW) {
                if (!earliestWake || submitAt < *earliestWake)
                    earliestWake = submitAt;
                continue;
            }

            const auto DEADLINE = QUEUED.request->targetPresentation.value_or(std::chrono::steady_clock::time_point::max());
            if (!candidate || DEADLINE < candidateDeadline || (DEADLINE == candidateDeadline && QUEUED.sequence < candidateSequence)) {
                candidate         = i;
                candidateDeadline = DEADLINE;
                candidateSequence = QUEUED.sequence;
            }
        }

        if (!candidate) {
            if (earliestWake)
                m_queueCondition.wait_until(lock, *earliestWake);
            else
                m_queueCondition.wait(lock);
            continue;
        }

        auto request = std::move(m_queue.at(*candidate).request);
        m_queue.erase(m_queue.begin() + *candidate);
        m_activeRequest = SActiveRequest{
            .commitID = request->id,
            .ownerID  = request->ownerID,
            .queueKey = request->queueKey,
        };
        if (request->blocksQueue) {
            m_blockedQueues[request->queueKey] = SBlocker{
                .commitID = request->id,
                .ownerID  = request->ownerID,
            };
        }
        return request;
    }
}

void Aquamarine::CDRMCommitThread::appendResult(SResult&& result) {
    std::lock_guard<std::mutex> lock(m_resultMutex);
    m_results.emplace_back(std::move(result));
    signalResults();
}

void Aquamarine::CDRMCommitThread::appendTimeouts(std::vector<STimeoutEvent>&& timeouts) {
    std::lock_guard<std::mutex> lock(m_resultMutex);
    for (auto& timeout : timeouts)
        m_timeouts.emplace_back(timeout);
    signalResults();
}

void Aquamarine::CDRMCommitThread::drainCompletionFDLocked() {
    if (!m_results.empty() || !m_timeouts.empty())
        return;

    uint64_t signals = 0;
    while (true) {
        const auto READ = read(m_completionFD.get(), &signals, sizeof(signals));
        if (READ == sizeof(signals))
            continue;
        if (READ < 0 && errno == EINTR)
            continue;
        break;
    }
}

void Aquamarine::CDRMCommitThread::signalResults() {
    const uint64_t SIGNAL = 1;
    while (write(m_completionFD.get(), &SIGNAL, sizeof(SIGNAL)) < 0 && errno == EINTR) {
        ;
    }
}

std::vector<CUniquePointer<SDRMCommitThreadRequest>> Aquamarine::CDRMCommitThread::takeOwnerRequests(uint64_t ownerID) {
    std::vector<CUniquePointer<SDRMCommitThreadRequest>> requests;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        for (auto it = m_queue.begin(); it != m_queue.end();) {
            if (it->request->ownerID != ownerID) {
                ++it;
                continue;
            }

            m_cancellingQueues.emplace(it->request->queueKey);
            requests.emplace_back(std::move(it->request));
            it = m_queue.erase(it);
        }
    }

    return requests;
}

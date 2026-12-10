#include "EventLoopManager.hpp"
#include "../../debug/log/Logger.hpp"
#include "../../Compositor.hpp"
#include "../../config/shared/inotify/ConfigWatcher.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <ranges>
#include <utility>

#include <sys/timerfd.h>
#include <ctime>

#include <aquamarine/backend/Backend.hpp>
using namespace Hyprutils::OS;

#define TIMESPEC_NSEC_PER_SEC 1000000000L

static uint64_t LAST_DO_LATER_SEQ = 1;

SScopedDeferred::SScopedDeferred(WP<SIdleQueue> queue_, uint64_t seq_) : queue(std::move(queue_)), seq(seq_) {
    ;
}

SScopedDeferred::~SScopedDeferred() {
    if (queue)
        queue->remove(seq);
}

CScopedReadableWait::CScopedReadableWait(WP<SReadableWaiter> waiter) : m_waiter(std::move(waiter)) {
    ;
}

CScopedReadableWait::~CScopedReadableWait() {
    if (m_waiter && m_waiter->source)
        m_waiter->manager.removeReadableWaiter(m_waiter);
}

bool CScopedReadableWait::isReadable() const {
    return !m_waiter || m_waiter->fd.isReadable();
}

CEventLoopManager::CEventLoopManager(wl_display* display, wl_event_loop* wlEventLoop) {
    m_timers.timerfd  = CFileDescriptor{timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC)};
    m_wayland.loop    = wlEventLoop;
    m_wayland.display = display;
}

CEventLoopManager::~CEventLoopManager() {
    for (auto const& [_, eventSourceData] : m_aqEventSources) {
        wl_event_source_remove(eventSourceData.eventSource);
    }

    // A callback can own another scoped wait; detach the queue before destroying callbacks.
    std::exchange(m_readableWaiters, {}).clear();

    if (m_wayland.eventSource)
        wl_event_source_remove(m_wayland.eventSource);
    if (m_idle->eventSource)
        wl_event_source_remove(m_idle->eventSource);
    m_idle->eventSource = nullptr;
    std::exchange(m_idle->fns, {}).clear();
    if (m_configWatcherInotifySource)
        wl_event_source_remove(m_configWatcherInotifySource);
}

static int timerWrite(int fd, uint32_t mask, void* data) {
    if (!CFileDescriptor::isReadable(fd))
        LOG(Log::ERR, "timerWrite: triggered a non readable event on fd : {}", fd);
    else {
        uint64_t expirations;
        if (read(fd, &expirations, sizeof(expirations)) < 0)
            LOG(Log::ERR, "timerWrite: read failed on fd {}: {}", fd, strerror(errno));
    }

    g_pEventLoopManager->onTimerFire();
    return 0;
}

static int aquamarineFDWrite(int fd, uint32_t mask, void* data) {
    auto POLLFD = sc<Aquamarine::SPollFD*>(data);
    POLLFD->onSignal();
    return 0;
}

static int configWatcherWrite(int fd, uint32_t mask, void* data) {
    Config::watcher()->onInotifyEvent();
    return 0;
}

static int handleWaiterFD(int fd, uint32_t mask, void* data) {
    auto waiter = sc<SReadableWaiter*>(data);

    if (!waiter) {
        LOG(Log::ERR, "handleWaiterFD: failed casting waiter");
        return 0;
    }

    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        LOG(Log::ERR, "handleWaiterFD: readable waiter error");
        waiter->manager.onFdReadableFail(waiter);
        return 0;
    }

    if (mask & WL_EVENT_READABLE)
        waiter->manager.onFdReadable(waiter);

    return 0;
}

void CEventLoopManager::onFdReadable(SReadableWaiter* waiter) {
    auto it = std::ranges::find_if(m_readableWaiters, [waiter](const UP<SReadableWaiter>& w) { return waiter == w.get() && w->fd == waiter->fd && w->source == waiter->source; });

    if (it == m_readableWaiters.end())
        return;

    // Detach before invoking a callback that can reenter the event loop.
    if (waiter->source) {
        wl_event_source_remove(waiter->source);
        waiter->source = nullptr;
    }

    UP<SReadableWaiter> taken = std::move(*it);
    m_readableWaiters.erase(it);

    if (taken->fn)
        taken->fn();
}

void CEventLoopManager::onFdReadableFail(SReadableWaiter* waiter) {
    auto it = std::ranges::find_if(m_readableWaiters, [waiter](const UP<SReadableWaiter>& w) { return waiter == w.get() && w->fd == waiter->fd && w->source == waiter->source; });

    if (it == m_readableWaiters.end())
        return;

    removeReadableWaiter(*it);
}

void CEventLoopManager::enterLoop() {
    m_wayland.eventSource = wl_event_loop_add_fd(m_wayland.loop, m_timers.timerfd.get(), WL_EVENT_READABLE, timerWrite, nullptr);

    if (const auto& FD = Config::watcher()->getInotifyFD(); FD.isValid())
        m_configWatcherInotifySource = wl_event_loop_add_fd(m_wayland.loop, FD.get(), WL_EVENT_READABLE, configWatcherWrite, nullptr);

    syncPollFDs();
    m_listeners.pollFDsChanged = g_pCompositor->m_aqBackend->events.pollFDsChanged.listen([this] { syncPollFDs(); });

    // if we have a session, dispatch it to get the pending input devices
    if (g_pCompositor->m_aqBackend->hasSession())
        g_pCompositor->m_aqBackend->session->dispatchPendingEventsAsync();

    wl_display_run(m_wayland.display);

    LOG(Log::DEBUG, "Kicked off the event loop! :(");
}

void CEventLoopManager::onTimerFire() {
    const auto CPY = m_timers.timers;
    for (auto const& t : CPY) {
        if (t.strongRef() > 2 /* if it's 2, it was lost. Don't call it. */ && t->passed() && !t->cancelled())
            t->call(t);
    }

    scheduleRecalc();
}

void CEventLoopManager::addTimer(SP<CEventLoopTimer> timer) {
    if (std::ranges::contains(m_timers.timers, timer))
        return;
    m_timers.timers.emplace_back(timer);
    scheduleRecalc();
}

void CEventLoopManager::removeTimer(SP<CEventLoopTimer> timer) {
    if (!std::ranges::contains(m_timers.timers, timer))
        return;
    std::erase_if(m_timers.timers, [timer](const auto& t) { return timer == t; });
    scheduleRecalc();
}

static void timespecAddNs(timespec* pTimespec, int64_t delta) {
    auto delta_ns_low = delta % TIMESPEC_NSEC_PER_SEC;
    auto delta_s_high = delta / TIMESPEC_NSEC_PER_SEC;

    pTimespec->tv_sec += delta_s_high;

    pTimespec->tv_nsec += delta_ns_low;
    if (pTimespec->tv_nsec >= TIMESPEC_NSEC_PER_SEC) {
        pTimespec->tv_nsec -= TIMESPEC_NSEC_PER_SEC;
        ++pTimespec->tv_sec;
    }
}

void CEventLoopManager::scheduleRecalc() {
    // do not do it instantly, do it later. Avoid recursive access to the timer
    // vector, it could be catastrophic if we modify it while iterating

    if (m_timers.recalcScheduled)
        return;

    m_timers.recalcScheduled = true;

    doLater([this] { nudgeTimers(); });
}

void CEventLoopManager::nudgeTimers() {
    m_timers.recalcScheduled = false;

    // remove timers that have gone missing
    std::erase_if(m_timers.timers, [](const auto& t) { return t.strongRef() <= 1; });

    long nextTimerUs = 10L * 1000 * 1000; // 10s

    for (auto const& t : m_timers.timers) {
        if (auto const& µs = t->leftUs(); µs < nextTimerUs)
            nextTimerUs = µs;
    }

    nextTimerUs = std::clamp(nextTimerUs + 1, 1L, std::numeric_limits<long>::max());

    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    timespecAddNs(&now, nextTimerUs * 1000L);

    itimerspec ts = {.it_value = now};

    timerfd_settime(m_timers.timerfd.get(), TFD_TIMER_ABSTIME, &ts, nullptr);
}

uint64_t CEventLoopManager::doLater(const std::function<void()>& fn) {
    const uint64_t NEW_SEQ = ++LAST_DO_LATER_SEQ;

    m_idle->fns.emplace_back(NEW_SEQ, fn);

    if (m_idle->eventSource)
        return NEW_SEQ;

    m_idle->eventSource = wl_event_loop_add_idle(
        m_wayland.loop,
        [](void* data) {
            auto IDLE         = sc<SIdleQueue*>(data);
            IDLE->eventSource = nullptr;

            const uint64_t LAST_SEQ = LAST_DO_LATER_SEQ;

            while (!IDLE->fns.empty() && IDLE->fns.front().first <= LAST_SEQ) {
                auto fn = std::move(IDLE->fns.front().second);
                IDLE->fns.pop_front();

                if (fn)
                    fn();
            }
        },
        m_idle.get());

    return NEW_SEQ;
}

void CEventLoopManager::removeDoLater(uint64_t seq) {
    m_idle->remove(seq);
}

void SIdleQueue::remove(uint64_t seq) {
    const auto it = std::ranges::find_if(fns, [seq](const auto& entry) { return entry.first == seq; });
    if (it == fns.end())
        return;

    // Destroy captures only after erasing: they may cancel another callback on this queue.
    auto removed = std::move(it->second);
    fns.erase(it);
    if (fns.empty() && eventSource) {
        wl_event_source_remove(eventSource);
        eventSource = nullptr;
    }
}

UP<SScopedDeferred> CEventLoopManager::deferScoped(const std::function<void()>& fn) {
    return makeUnique<SScopedDeferred>(m_idle, doLater(fn));
}

WP<SReadableWaiter> CEventLoopManager::doOnReadable(CFileDescriptor fd, std::function<void()>&& fn) {
    if (!fd.isValid() || fd.isReadable()) {
        fn();
        return nullptr;
    }

    return registerReadableWaiter(std::move(fd), std::move(fn));
}

SP<CScopedReadableWait> CEventLoopManager::waitReadableScoped(CFileDescriptor fd, std::function<void()>&& fn) {
    if (auto waiter = registerReadableWaiter(std::move(fd), std::move(fn)))
        return makeShared<CScopedReadableWait>(std::move(waiter));
    return nullptr;
}

WP<SReadableWaiter> CEventLoopManager::registerReadableWaiter(CFileDescriptor fd, std::function<void()>&& fn) {
    if (!fd.isValid())
        return nullptr;

    auto waiter    = makeUnique<SReadableWaiter>(*this, std::move(fd), std::move(fn));
    waiter->source = wl_event_loop_add_fd(m_wayland.loop, waiter->fd.get(), WL_EVENT_READABLE, ::handleWaiterFD, waiter.get());
    if (!waiter->source) {
        LOG(Log::ERR, "CEventLoopManager: failed to register readable FD");
        return nullptr;
    }

    return m_readableWaiters.emplace_back(std::move(waiter));
}

void CEventLoopManager::removeReadableWaiter(const WP<SReadableWaiter>& waiter) {
    const auto it = std::ranges::find_if(m_readableWaiters, [&waiter](const auto& other) { return waiter == other; });
    if (it == m_readableWaiters.end())
        return;

    auto removed = std::move(*it);
    m_readableWaiters.erase(it);
}

void CEventLoopManager::syncPollFDs() {
    auto aqPollFDs = g_pCompositor->m_aqBackend->getPollFDs();

    std::erase_if(m_aqEventSources, [&](const auto& item) {
        auto const& [fd, eventSourceData] = item;

        // If no pollFD has the same fd, remove this event source
        const bool shouldRemove = std::ranges::none_of(aqPollFDs, [&](const auto& pollFD) { return pollFD->fd == fd; });

        if (shouldRemove)
            wl_event_source_remove(eventSourceData.eventSource);

        return shouldRemove;
    });

    for (auto& fd : aqPollFDs | std::views::filter([&](SP<Aquamarine::SPollFD> fd) { return !m_aqEventSources.contains(fd->fd); })) {
        auto eventSource         = wl_event_loop_add_fd(m_wayland.loop, fd->fd, WL_EVENT_READABLE, aquamarineFDWrite, fd.get());
        m_aqEventSources[fd->fd] = {.pollFD = fd, .eventSource = eventSource};
    }
}

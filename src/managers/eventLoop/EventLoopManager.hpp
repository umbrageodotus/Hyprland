#pragma once

#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <deque>
#include <wayland-server.h>
#include "../../helpers/signal/Signal.hpp"
#include <hyprutils/os/FileDescriptor.hpp>

#include "EventLoopTimer.hpp"

namespace Aquamarine {
    struct SPollFD;
};

struct SIdleQueue {
    wl_event_source*                                       eventSource = nullptr;
    std::deque<std::pair<uint64_t, std::function<void()>>> fns;

    void                                                   remove(uint64_t seq);
};

struct SScopedDeferred {
    SScopedDeferred(WP<SIdleQueue> queue, uint64_t seq);
    ~SScopedDeferred();

    SScopedDeferred(const SScopedDeferred&)            = delete;
    SScopedDeferred& operator=(const SScopedDeferred&) = delete;

    WP<SIdleQueue>   queue;
    uint64_t         seq = 0;
};

class CEventLoopManager;
struct SReadableWaiter;

class CScopedReadableWait {
  public:
    explicit CScopedReadableWait(WP<SReadableWaiter> waiter);
    ~CScopedReadableWait();

    CScopedReadableWait(const CScopedReadableWait&)            = delete;
    CScopedReadableWait& operator=(const CScopedReadableWait&) = delete;

    bool                 isReadable() const;

  private:
    WP<SReadableWaiter> m_waiter;
};

struct SReadableWaiter {
    CEventLoopManager&             manager;
    wl_event_source*               source = nullptr;
    Hyprutils::OS::CFileDescriptor fd;
    std::function<void()>          fn;

    SReadableWaiter(CEventLoopManager& manager_, Hyprutils::OS::CFileDescriptor f, std::function<void()> func) : manager(manager_), fd(std::move(f)), fn(std::move(func)) {}

    ~SReadableWaiter() {
        if (source) {
            wl_event_source_remove(source);
            source = nullptr;
        }
    }

    SReadableWaiter(const SReadableWaiter&)            = delete;
    SReadableWaiter& operator=(const SReadableWaiter&) = delete;
};

class CEventLoopManager {
  public:
    CEventLoopManager(wl_display* display, wl_event_loop* wlEventLoop);
    ~CEventLoopManager();

    void enterLoop();

    // Note: will remove the timer if the ptr is lost.
    void addTimer(SP<CEventLoopTimer> timer);
    void removeTimer(SP<CEventLoopTimer> timer);

    void onTimerFire();

    // schedules a recalc of the timers
    void scheduleRecalc();

    // schedules a function to run later, aka in a wayland idle event. Returns a sequence which can be used to remove it.
    uint64_t                          doLater(const std::function<void()>& fn);
    void                              removeDoLater(uint64_t seq);

    [[nodiscard]] UP<SScopedDeferred> deferScoped(const std::function<void()>& fn);

    WP<SReadableWaiter>               doOnReadable(Hyprutils::OS::CFileDescriptor fd, std::function<void()>&& fn);

    // Returns null on registration failure.
    [[nodiscard]] SP<CScopedReadableWait> waitReadableScoped(Hyprutils::OS::CFileDescriptor fd, std::function<void()>&& fn);

    void                                  onFdReadable(SReadableWaiter* waiter);
    void                                  onFdReadableFail(SReadableWaiter* waiter);

  private:
    // Manages the event sources after AQ pollFDs change.
    void                syncPollFDs();
    void                nudgeTimers();

    WP<SReadableWaiter> registerReadableWaiter(Hyprutils::OS::CFileDescriptor fd, std::function<void()>&& fn);
    void                removeReadableWaiter(const WP<SReadableWaiter>& waiter);

    struct SEventSourceData {
        SP<Aquamarine::SPollFD> pollFD;
        wl_event_source*        eventSource = nullptr;
    };

    struct {
        wl_event_loop*   loop        = nullptr;
        wl_display*      display     = nullptr;
        wl_event_source* eventSource = nullptr;
    } m_wayland;

    struct {
        std::vector<SP<CEventLoopTimer>> timers;
        Hyprutils::OS::CFileDescriptor   timerfd;
        bool                             recalcScheduled = false;
    } m_timers;

    UP<SIdleQueue>                   m_idle = makeUnique<SIdleQueue>();
    std::map<int, SEventSourceData>  m_aqEventSources;
    std::vector<UP<SReadableWaiter>> m_readableWaiters;

    struct {
        CHyprSignalListener pollFDsChanged;
    } m_listeners;

    wl_event_source* m_configWatcherInotifySource = nullptr;

    friend class CScopedReadableWait;
    friend class CAsyncDialogBox;
    friend class CMainLoopExecutor;
};

inline UP<CEventLoopManager> g_pEventLoopManager;

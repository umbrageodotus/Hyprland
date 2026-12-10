#pragma once

#include "Monitor.hpp"

#include <chrono>

struct SEventLoopDoLaterLock;
struct SReadableWaiter;

namespace Monitor {
    class CMonitorFrameScheduler {
      public:
        using stc = std::chrono::steady_clock;

        CMonitorFrameScheduler(PHLMONITOR m);
        ~CMonitorFrameScheduler();

        CMonitorFrameScheduler(const CMonitorFrameScheduler&)            = delete;
        CMonitorFrameScheduler(CMonitorFrameScheduler&&)                 = delete;
        CMonitorFrameScheduler& operator=(const CMonitorFrameScheduler&) = delete;
        CMonitorFrameScheduler& operator=(CMonitorFrameScheduler&&)      = delete;

        void                    onSyncFired();
        void                    onPresented();
        void                    onFrame();
        void                    cancelPending();

      private:
        bool                       canRender();
        void                       onFinishRender();
        bool                       newSchedulingEnabled();
        void                       cancelSyncWaiter();

        bool                       m_renderAtFrame = true;
        bool                       m_pendingThird  = false;
        stc::time_point            m_lastRenderBegun;

        PHLMONITORREF              m_monitor;

        UP<SEventLoopDoLaterLock>  m_deferredCommit;
        WP<SReadableWaiter>        m_syncWaiter;

        WP<CMonitorFrameScheduler> m_self;

        friend class CMonitor;
    };
}

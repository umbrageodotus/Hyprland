#pragma once

#include "Monitor.hpp"

#include <chrono>

struct SScopedDeferred;
class CScopedReadableWait;

namespace Monitor {
    class CMonitorFrameScheduler {
      public:
        using stc = std::chrono::steady_clock;

        CMonitorFrameScheduler(PHLMONITOR m);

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

        bool                       m_renderAtFrame = true;
        stc::time_point            m_lastRenderBegun;

        PHLMONITORREF              m_monitor;

        UP<SScopedDeferred>        m_deferredCommit;
        SP<CScopedReadableWait>    m_syncWaiter;

        WP<CMonitorFrameScheduler> m_self;

        friend class CMonitor;
    };
}

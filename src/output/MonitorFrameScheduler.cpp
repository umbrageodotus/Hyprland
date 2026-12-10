#include "MonitorFrameScheduler.hpp"
#include "../config/ConfigValue.hpp"
#include "../Compositor.hpp"
#include "../render/Renderer.hpp"
#include "../render/SyncFDManager.hpp"
#include "../managers/eventLoop/EventLoopManager.hpp"
#include "OutputCommitCoordinator.hpp"

using namespace Render::GL;
using namespace Monitor;

CMonitorFrameScheduler::CMonitorFrameScheduler(PHLMONITOR m) : m_monitor(m) {
    ;
}

bool CMonitorFrameScheduler::newSchedulingEnabled() {
    static auto PENABLENEW = CConfigValue<Config::BOOL>("render:new_render_scheduling");

    return *PENABLENEW && g_pHyprRenderer->explicitSyncSupported() && m_monitor && !m_monitor->m_directScanoutIsActive && (!m_monitor->m_commitCoordinator->asyncEnabled());
}

void CMonitorFrameScheduler::cancelPending() {
    m_deferredCommit.reset();
    m_syncWaiter.reset();
    m_renderAtFrame = true;
}

void CMonitorFrameScheduler::onSyncFired() {
    const auto PMONITOR = m_monitor.lock();
    m_renderAtFrame     = true;
    if (!PMONITOR || !newSchedulingEnabled() || PMONITOR->m_commitCoordinator->hasStagedRender() || !canRender())
        return;

    if (std::chrono::duration_cast<std::chrono::microseconds>(stc::now() - m_lastRenderBegun).count() / 1000.F < 1000.F / PMONITOR->m_refreshRate) {
        // we are in. Frame is valid. We can just render as normal.
        LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> onSyncFired, didn't miss.", PMONITOR->m_name);
        return;
    }

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> onSyncFired, missed.", PMONITOR->m_name);

    // Render ahead, but leave submission to the next presentation.
    m_renderAtFrame = false;

    m_lastRenderBegun = stc::now();

    // get a ref to ourselves. renderMonitor can destroy this scheduler if it decides to perform a monitor reload
    // FIXME: this is horrible. "renderMonitor" should not be able to do that.
    auto self = m_self;

    g_pHyprRenderer->renderMonitor(PMONITOR, false);

    if (!self)
        return;

    if (!PMONITOR->m_commitCoordinator->hasStagedRender() || !newSchedulingEnabled()) {
        m_renderAtFrame = true;
        return;
    }

    onFinishRender();
}

void CMonitorFrameScheduler::onPresented() {
    const auto PMONITOR = m_monitor.lock();
    // A stage created before a scheduling mode change still needs to be drained.
    if (!PMONITOR || !PMONITOR->m_commitCoordinator->hasStagedRender() || m_deferredCommit)
        return;

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> onPresented, deferring staged frame submission.", PMONITOR->m_name);

    m_deferredCommit = g_pEventLoopManager->deferScoped([this] {
        m_deferredCommit.reset();
        const auto ml = m_monitor.lock();
        if (!ml || !ml->m_output || !ml->m_commitCoordinator->hasStagedRender())
            return;

        g_pHyprRenderer->commitPendingAndDoExplicitSync(ml); // commit the pending frame. If it didn't fire yet (is not rendered) it doesn't matter. Syncs will wait.

        // schedule a frame: we might have some missed damage, which got cleared due to the above commit.
        // TODO: this is not always necessary, but doesn't hurt in general. We likely won't hit this if nothing's happening anyways.
        if (ml->m_damage.hasChanged())
            ml->scheduleFrame();
    });
}

void CMonitorFrameScheduler::onFrame() {
    const auto PMONITOR = m_monitor.lock();
    if (!PMONITOR || !canRender())
        return;

    PMONITOR->recheckSolitary();

    PMONITOR->m_tearingState.busy = false;

    if (PMONITOR->m_tearingState.activelyTearing && PMONITOR->m_solitaryClient.lock() /* can be invalidated by a recheck */) {

        if (!PMONITOR->m_tearingState.frameScheduledWhileBusy)
            return; // we did not schedule a frame yet to be displayed, but we are tearing. Why render?

        PMONITOR->m_tearingState.nextRenderTorn          = true;
        PMONITOR->m_tearingState.frameScheduledWhileBusy = false;
    }

    if (!newSchedulingEnabled()) {
        PMONITOR->m_lastPresentationTimer.reset();

        g_pHyprRenderer->renderMonitor(PMONITOR);
        return;
    }

    if (!m_renderAtFrame) {
        LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> frame event, but m_renderAtFrame = false.", PMONITOR->m_name);
        return;
    }

    LOG(Log::TRACE, "CMonitorFrameScheduler: {} -> frame event, render = true, rendering normally.", PMONITOR->m_name);

    m_lastRenderBegun = stc::now();

    // get a ref to ourselves. renderMonitor can destroy this scheduler if it decides to perform a monitor reload
    // FIXME: this is horrible. "renderMonitor" should not be able to do that.
    auto self = m_self;

    g_pHyprRenderer->renderMonitor(PMONITOR);

    if (!self || !newSchedulingEnabled())
        return;

    onFinishRender();
}

void CMonitorFrameScheduler::onFinishRender() {
    m_syncWaiter.reset();
    const auto SYNC = g_pHyprRenderer->createSyncFDManager();
    if (!SYNC || !SYNC->isValid()) {
        LOG(Log::ERR, "CMonitorFrameScheduler: explicit sync failed, falling back to frame events");
        m_renderAtFrame = true;
        return;
    }

    m_syncWaiter = g_pEventLoopManager->waitReadableScoped(SYNC->takeFd(), [self = m_self] {
        if (self)
            self->onSyncFired();
    });
    if (!m_syncWaiter)
        m_renderAtFrame = true;
}

bool CMonitorFrameScheduler::canRender() {
    if ((g_pCompositor->m_aqBackend->hasSession() && !g_pCompositor->m_aqBackend->session->active) || !g_pCompositor->m_sessionActive) {
        LOG(Log::WARN, "Attempted to render frame on inactive session!");
        return false; // cannot draw on session inactive (different tty)
    }

    if (!m_monitor->m_enabled)
        return false;

    if (!m_monitor->m_commitCoordinator->canBeginFrame())
        return false;

    return true;
}

#include "SurfaceStateQueue.hpp"
#include "../core/Compositor.hpp"
#include "../PresentationTime.hpp"
#include "SurfaceState.hpp"

CSurfaceStateQueue::CSurfaceStateQueue(WP<CWLSurfaceResource> surf) : m_surface(std::move(surf)) {}

void CSurfaceStateQueue::clear() {
    bool discardedFeedbacks = false;
    for (const auto& state : m_queue) {
        if (state->presentationFeedbacks.empty())
            continue;

        PROTO::presentation->discardFeedbacks(state->presentationFeedbacks);
        discardedFeedbacks = true;
    }

    m_queue.clear();
    if (discardedFeedbacks)
        PROTO::presentation->pruneFeedbacks();
}

WP<SSurfaceState> CSurfaceStateQueue::enqueue(UP<SSurfaceState>&& state) {
    return m_queue.emplace_back(std::move(state));
}

void CSurfaceStateQueue::dropState(const WP<SSurfaceState>& state) {
    const auto& it = find(state);
    if (it == m_queue.end())
        return;

    if (!(*it)->presentationFeedbacks.empty()) {
        PROTO::presentation->discardFeedbacks((*it)->presentationFeedbacks);
        PROTO::presentation->pruneFeedbacks();
    }

    m_queue.erase(it);
}

void CSurfaceStateQueue::lock(const WP<SSurfaceState>& weakState, eLockReason reason) {
    ASSERT(reason != LOCK_REASON_NONE);
    const auto& it = find(weakState);
    if (it == m_queue.end())
        return;

    it->get()->lockMask |= reason;
}

void CSurfaceStateQueue::unlock(const WP<SSurfaceState>& state, eLockReason reason) {
    ASSERT(reason != LOCK_REASON_NONE);
    const auto& it = find(state);
    if (it == m_queue.end())
        return;

    it->get()->lockMask &= ~reason;
    tryProcess();
}

void CSurfaceStateQueue::unlockFence(const WP<SSurfaceState>& state) {
    auto it = find(state);
    if (it == m_queue.end())
        return;

    for (const auto& s : m_queue) {
        if (!s->fenceSignaled())
            continue;

        s->lockMask &= ~LOCK_REASON_FENCE;
        s->acquireWaiter.reset();
    }

    tryProcess();
}

void CSurfaceStateQueue::unlockFirst(eLockReason reason) {
    ASSERT(reason != LOCK_REASON_NONE);
    for (const auto& it : m_queue) {
        if ((it->lockMask & reason) != LOCK_REASON_NONE) {
            it->lockMask &= ~reason;
            break;
        }
    }

    tryProcess();
}

auto CSurfaceStateQueue::find(const WP<SSurfaceState>& state) -> std::deque<UP<SSurfaceState>>::iterator {
    if (state.expired())
        return m_queue.end();

    auto* raw = state.get(); // get raw pointer

    for (auto it = m_queue.begin(); it != m_queue.end(); ++it) {
        if (it->get() == raw)
            return it;
    }

    return m_queue.end();
}

void CSurfaceStateQueue::tryProcess() {
    while (!m_queue.empty()) {
        auto& front = m_queue.front();

        if (front->isLocked())
            break;

        auto next = std::next(m_queue.begin());
        if (next != m_queue.end() && !(*next)->isLocked()) {
            front->mergeFrom(**next);

            m_queue.erase(next);
            continue;
        }

        m_surface->commitState(*front);
        m_queue.pop_front();
    }
}

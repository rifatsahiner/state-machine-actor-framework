
#include "uOS.h"

namespace uOS {

namespace {
// Depth > 0 while the current thread is inside a SyncTask cycle (runCycle or inline drain).
thread_local uint32_t t_syncCycleDepth = 0;
} // namespace

void SyncTask::putEvent(std::shared_ptr<const Event>&& event) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    if (_state == RunState::Draining) {
        LOG(LogLevel::LOG_DEBUG, "Dropping event -> signalId: {} while task is draining", event->signal);
        return;
    }
    _eventQueue.emplace(std::move(event));
}

#ifndef NDEBUG
bool SyncTask::isIdle(void) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    return _eventQueue.empty() && !_inCycle;
}
#endif

void SyncTask::stop(bool waitJoin, bool drainQueue) {
    std::unique_lock<std::mutex> lock(_queueMutex);

    if (drainQueue && _state != RunState::Stopped) {
        _state = RunState::Draining;
    } else {
        _state = RunState::Stopped;
    }

    if (waitJoin) {
        if (_inCycle) {
            // Threads already inside a sync cycle must not block on another cycle
            // (avoids self-wait and parallel-scan ABBA deadlocks). The active cycle
            // owns the machine and will finish Draining / exit on Stopped; lifetime
            // is held by _syncScanGraveyard during FW::run(), or by the active
            // cycle's FW::stopTask / FW::_deleteTask stack shared_ptr during an
            // inline drain.
            if (t_syncCycleDepth == 0) {
                _cycleCv.wait(lock, [this] { return !_inCycle; });
            }
        } else if (_state == RunState::Draining) {
            _drainCycle(lock);
        }
    } else if (_state == RunState::Draining && !_inCycle && _eventQueue.empty()) {
        _state = RunState::Stopped;
    }

    lock.unlock();
    LOG(LogLevel::LOG_INFO, "Task stopped");
}

void SyncTask::resume(bool cleanStart) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    if (_state == RunState::Stopped) {
        if (cleanStart) {
            std::queue<std::shared_ptr<const Event>> empty;
            std::swap(_eventQueue, empty);
        }

        _state = RunState::Running;
        LOG(LogLevel::LOG_INFO, "Task started/resumed");
    } else {
        LOG(LogLevel::LOG_ERROR, "Resume called for already running task");
    }
}

void SyncTask::runCycle(void) {
    std::unique_lock<std::mutex> lock(_queueMutex);
    _drainCycle(lock);
}

void SyncTask::_drainCycle(std::unique_lock<std::mutex>& lock) {
    if (_state == RunState::Stopped || _inCycle) {
        return;
    }
    if (_eventQueue.empty()) {
        if (_state == RunState::Draining) {
            _state = RunState::Stopped;
        }
        return;
    }

    _inCycle = true;
    ++t_syncCycleDepth;
    struct CycleGuard {
        SyncTask* self;
        std::unique_lock<std::mutex>& lock;
        ~CycleGuard() {
            --t_syncCycleDepth;
            if (!lock.owns_lock()) {
                lock.lock();
            }
            if (self->_state == RunState::Draining) {
                self->_state = RunState::Stopped;
            }
            self->_inCycle = false;
            self->_cycleCv.notify_all();
        }
    } guard{this, lock};

    while (_state != RunState::Stopped && !_eventQueue.empty()) {
        auto currentEvent = std::move(_eventQueue.front());
        _eventQueue.pop();

        lock.unlock();
        dispatch(*currentEvent);
        lock.lock();
    }
}

void SyncTask::_selfStop(void) { stop(false, false); }

void SyncTask::_selfDelete(void) {
    if (isDeleting()) {
        stop(false, false);
        return;
    }
    FW::deleteTask(_id);
}

} // namespace uOS

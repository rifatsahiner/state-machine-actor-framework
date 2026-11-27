
#include "uOS.h"

#include <sstream>

namespace uOS {

AsyncTask::~AsyncTask() {
    std::lock_guard<std::mutex> joinLock(_joinMutex);
    if (_taskThead.joinable()) {
        LOG(LogLevel::LOG_ERROR, "Async task destructor called while task thread is still joinable");
        {
            std::lock_guard<std::mutex> lock(_queueMutex);
            _state = RunState::Stopped;
        }
        _taskCv.notify_one();
        _taskThead.join();
    }
}

void AsyncTask::putEvent(std::shared_ptr<const Event>&& newEvent) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    if (_state == RunState::Draining) {
        LOG(LogLevel::LOG_DEBUG, "Dropping event -> signalId: {} while task is draining", newEvent->signal);
        return;
    }

    _eventQueue.emplace(std::move(newEvent));
    _taskCv.notify_one();
}

#ifndef NDEBUG
bool AsyncTask::isIdle(void) {
    std::lock_guard<std::mutex> lock(_queueMutex);
    return _eventQueue.empty() && _isProcessing.load(std::memory_order_relaxed) == false;
}
#endif

void AsyncTask::stop(bool waitJoin, bool drainQueue) {
    // Hold _joinMutex across the state change and join when waitJoin is true so
    // stop(true) and resume() share one critical section (lock order: _joinMutex -> _queueMutex).
    // waitJoin == false (e.g. _selfStop / _selfDelete) must not lock _joinMutex so it cannot
    // deadlock against an external caller currently blocked in join().
    std::unique_lock<std::mutex> joinLock(_joinMutex, std::defer_lock);
    if (waitJoin) {
        joinLock.lock();
    }

    {
        std::lock_guard<std::mutex> lock(_queueMutex);
        if (drainQueue && _state != RunState::Stopped) {
            _state = RunState::Draining;
        } else {
            _state = RunState::Stopped;
        }
    }
    _taskCv.notify_one();

    if (waitJoin) {
        if (_taskThead.joinable()) {
            ASSERT_FOR_FATAL(_taskThead.get_id() != std::this_thread::get_id());
            LOG(LogLevel::LOG_INFO, "Waiting for task thread to join");
            _taskThead.join();
        } else {
            LOG(LogLevel::LOG_WARNING, "Task thread is not joinable, may be already stopped or not started");
        }
    }

    LOG(LogLevel::LOG_INFO, "Task stopped");
}

void AsyncTask::resume(bool cleanStart) {
    std::lock_guard<std::mutex> joinLock(_joinMutex);
    {
        std::lock_guard<std::mutex> lock(_queueMutex);
        if (_state != RunState::Stopped) {
            LOG(LogLevel::LOG_ERROR, "Resume called for already running task");
            return;
        }
    }

    if (_taskThead.joinable()) {
        _taskThead.join();
    }

    {
        std::lock_guard<std::mutex> lock(_queueMutex);
        if (cleanStart) {
            std::queue<std::shared_ptr<const Event>> empty;
            std::swap(_eventQueue, empty);
        }
        _state = RunState::Running;
        _taskThead = std::thread{&AsyncTask::_taskLoop, this};
    }

    std::ostringstream oss;
    oss << _taskThead.get_id(); // thread id is not formatable, so use ostringstream
    LOG(LogLevel::LOG_INFO, "Task started with thread id: {}", oss.str());
}

void AsyncTask::_taskLoop(void) {
    prepareLogThread();
    std::unique_lock<std::mutex> threadLock(_queueMutex);

    LOG(LogLevel::LOG_INFO, "Task thread loop entry");

    while (true) {
        while (_eventQueue.empty() && _state == RunState::Running) {
            _taskCv.wait(threadLock);
        }

        if (_state == RunState::Stopped) {
            break;
        }

        if (_eventQueue.empty()) {
            // _state == RunState::Draining and all queued events have been processed
            _state = RunState::Stopped;
            break;
        }

#ifndef NDEBUG
        _isProcessing.store(true, std::memory_order_relaxed);
#endif

        auto currentEvent = std::move(_eventQueue.front());
        _eventQueue.pop();

        threadLock.unlock();

        LOG(LogLevel::LOG_TRACE, "get event -> signalId: {}", currentEvent->signal);
        dispatch(*currentEvent);

#ifndef NDEBUG
        _isProcessing.store(false, std::memory_order_relaxed);
#endif

        threadLock.lock();
    }

    threadLock.unlock();
    LOG(LogLevel::LOG_INFO, "Task thread loop exit");
}

void AsyncTask::_selfStop(void) { stop(false, false); }

void AsyncTask::_selfDelete(void) {
    if (isDeleting()) {
        stop(false, false);
        return;
    }
    FW::deleteAsyncTask(_id);
}

} // namespace uOS


#ifndef uOS_H
#define uOS_H

#include <type_traits>

#include <functional>
#include <utility>

#include <forward_list>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "task.h"

#ifdef uOS_ENABLE_CLI
namespace cli {
class Cli;
class Menu;
class CmdHandler;
namespace detail {
template <typename t> class GenericAsioScheduler;

template <typename t> class CliGenericTelnetServer;

class NewStandaloneAsioLib;
} // namespace detail
} // namespace cli
#endif

namespace uOS {

// static class, wont get instatiated
class FW {
public:
    // fw op
    static void init(int argc, char* argv[], const std::string& appName = "uOS-App", const Config& config = {});
    static int32_t run(void);
    static void kill(void);

    static void setSystemLogLevels(LogLevel fileLevel, LogLevel uiLevel);
    static void setTaskLogLevels(TaskId id, LogLevel fileLevel, LogLevel uiLevel);
    static LogLevel systemFileLogLevel();
    static LogLevel systemUiLogLevel();
    static LogLevel taskFileLogLevel(TaskId id);
    static LogLevel taskUiLogLevel(TaskId id);

    // task op
    static void startTask(TaskId);
    // waitShutdown: for AsyncTask, joins the task thread (do not call with waitShutdown=true
    // from the task's own thread). For SyncTask, waits for an active runCycle only when called
    // from outside a sync cycle; a sync-cycle thread never blocks on another sync cycle (the
    // active cycle owns the machine and finishes Draining / exits on Stopped).
    static void stopTask(TaskId, bool waitShutdown = true, bool drainQueue = false);
    static void resumeTask(TaskId, bool cleanStart);
    // For AsyncTask, do not call from a state-handler for its own task.
    static void deleteTask(TaskId, bool drainQueue = false);
    static std::string_view getTaskState(TaskId taskId);
    static bool isTaskIdle(TaskId taskId);

    // event delivery
    // all post/publish calls consumes event ownership
    // for better performance consider moving the event pointer on post/publish calls to avoid copying
    static void postEvent(TaskId, std::shared_ptr<const Event>);
    static void publishEvent(std::shared_ptr<const Event>);

    static TimerId postEventIn(uint_fast16_t intervalMs, TaskId, std::shared_ptr<const Event>);
    static TimerId postEventEvery(uint_fast16_t intervalMs, TaskId, std::shared_ptr<const Event>);
    static TimerId publishEventIn(uint_fast16_t intervalMs, std::shared_ptr<const Event>);
    static TimerId publishEventEvery(uint_fast16_t intervalMs, std::shared_ptr<const Event>);
    static void cancelTimedEvent(TimerId);

private:
    // private definitions
    struct TimerNode {
        bool isPublish;
        bool isPeriodic;
        TaskId receiverTaskId;
        uint_fast16_t interval;
        std::shared_ptr<const Event> eventPtr;
    };

    static inline bool _initialized = false;
    static volatile inline bool _isRunning = true;

    // active runtime limits (configured in FW::init)
    static inline size_t _maxTaskCount = DEFAULT_MAX_TASK_COUNT;
    static inline size_t _maxTimerCount = DEFAULT_MAX_TIMER_COUNT;
    static inline size_t _syncTasksPerThread = DEFAULT_SYNC_TASKS_PER_THREAD;

    // task related. Ids 1 .. _maxTaskCount; NO_TASK_ID (0) is never stored.
    static inline std::vector<uint8_t> _taskIdUsageList = std::vector<uint8_t>(DEFAULT_MAX_TASK_COUNT + 1, 0);
    static inline std::unordered_map<TaskId, std::shared_ptr<Task>> _taskMap;
    // Non-owning pointers. _taskMap owns the task until deleteTask unlinks it.
    // A delete during a scan parks that shared_ptr in _syncScanGraveyard, so the
    // snapshot pointer stays valid until the scan finishes. The id stays reserved
    // until TaskRelease runs after the destructor returns.
    // _syncScanActive is only touched while _taskMutex is held.
    static inline std::vector<SyncTask*> _syncTaskList;
    static inline bool _syncScanActive = false;
    static inline std::vector<std::shared_ptr<Task>> _syncScanGraveyard;
    static inline std::shared_mutex _taskMutex;
    static inline std::vector<std::pair<TaskId, std::weak_ptr<Task>>> _deleteList;
    static inline std::mutex _listMutex;

    // timer related. Ids 1 .. _maxTimerCount; IDLE_TIMER_ID (0) is never stored.
    static inline std::vector<TimerId> _freeTimerIds;
    static inline size_t _freeTimerHead = 0;
    static inline size_t _freeTimerCount = 0;
    static inline std::unordered_map<TimerId, TimerNode> _timerStorageMap;
    static inline std::forward_list<std::pair<TimerId, uint_fast16_t>> _timerQueue;
    static inline std::mutex _timerMutex;

    // pub-sub related
    static inline std::unordered_map<SignalId, std::vector<TaskId>> _subsMap;
    static inline std::mutex _subsMutex;

#ifdef uOS_ENABLE_CLI
    // cli related
    static std::unique_ptr<cli::Cli> _cli;
    static std::unique_ptr<cli::detail::GenericAsioScheduler<cli::detail::NewStandaloneAsioLib>> _cliScheduler;
    static std::unique_ptr<cli::detail::CliGenericTelnetServer<cli::detail::NewStandaloneAsioLib>> _cliServer;
    static std::unordered_map<std::string, cli::CmdHandler> _menuHandlerMap;
    static inline cli::Menu* _cliRootMenu;
#endif

    // private functions
    static std::shared_ptr<Task> _requireTask(TaskId taskId);
    static std::shared_ptr<Task> _findTask(TaskId taskId);
    static TaskId _getAvailableTaskId(void);
    static TimerId _getAvailableTimerId(void);
    static void _releaseTimerId(TimerId);
    static void _insertTimerQueue(TimerId, uint_fast16_t);
    static TimerId _setupTimedEvent(bool, bool, uint_fast16_t, std::shared_ptr<const Event>&&, TaskId receiverTaskId = NO_TASK_ID);
    static void _handleTick(void);
    static void _handleDelete(void);
    static void _deleteTask(std::shared_ptr<Task> task, TaskId taskId, bool drainQueue);
    static void _finishSyncScan(void);
    // Drops these references outside _taskMutex. TaskRelease frees each id.
    static void _retireTasks(std::vector<std::shared_ptr<Task>> dying);
    static void _releaseTaskId(TaskId taskId);
    // Subs and receiver timers for this id. Call with the id still reserved and _taskMutex released.
    static void _dropTaskRegistrations(TaskId taskId);
    static void _publishEvent(std::shared_ptr<const Event>&&);
    static void _publishEventCommon(std::shared_ptr<const Event>&&, std::vector<TaskId>&);
    static void _sigintHandler(int signum);

#ifdef uOS_ENABLE_CLI
    static void _cliListAllTasks(std::ostream& out);
    static void _cliListTasksWithSearch(std::ostream& out, const std::string& searchStr);
    static void _cliPostSignal(std::ostream& out, int signalId, int targetTaskId);
    static void _cliPostSignalWithSource(std::ostream& out, int signalId, int targetTaskId, int sourceTaskId);
    static void _cliPublishSignal(std::ostream& out, int signalId);
    static void _cliPublishSignalWithSource(std::ostream& out, int signalId, int sourceTaskId);
    static void _cliPostEvent(std::ostream& out, int signalId, const std::string& jsonPath, int targetTaskId);
    static void _cliPostEventWithSource(std::ostream& out, int signalId, const std::string& jsonPath, int targetTaskId, int sourceTaskId);
    static void _cliPublishEvent(std::ostream& out, int signalId, const std::string& jsonPath);
    static void _cliPublishEventWithSource(std::ostream& out, int signalId, const std::string& jsonPath, int sourceTaskId);

    static void _cliPostEventCommon(std::ostream& out, SignalId signalId, const std::string& jsonPath, TaskId targetTaskId,
                                    std::optional<TaskId> sourceTaskId = std::nullopt);
    static void _cliPubEventCommon(std::ostream& out, SignalId signalId, const std::string& jsonPath,
                                   std::optional<TaskId> sourceTaskId = std::nullopt);
#endif

    // protected functions for Task class
    static void subscribe(SignalId, TaskId);
    static void subscribe(std::initializer_list<SignalId>, TaskId);
    static void unsubscribe(SignalId, TaskId);
    static void unsubscribe(std::initializer_list<SignalId>, TaskId);
    static void deleteAsyncTask(TaskId);
#ifdef uOS_ENABLE_CLI
    static void registerCliMenu(TaskId, std::unique_ptr<cli::Menu>&&);
#endif
    // todo: static void registerStaticCliMenu(std::unique_ptr<cli::Menu>&&);

    friend class Task;
    friend class AsyncTask;

    // Frees the id after ~T returns. Every copy of the shared_ptr shares this
    // deleter, so the id stays reserved while createTask holds the object across init().
    template <class T> struct TaskRelease {
        TaskId id;
        void operator()(T* task) const {
            delete task;
            _releaseTaskId(id);
        }
    };

public:
    // task logger is not ready until _topInitialTrans. create logging members there and not on task constructor
    template <class T, class... TaskArgs> static TaskId createTask(std::string taskName = "no-name-inst", TaskArgs&&... taskArgs) {
        static_assert(std::is_base_of_v<Task, T>);

        TaskId newTaskId = NO_TASK_ID;
        std::shared_ptr<Task> task;
        {
            std::lock_guard lock(_taskMutex);
            newTaskId = _getAvailableTaskId();
        }

        // Outside the lock: TaskRelease takes _taskMutex after the destructor,
        // and a constructor that re-enters FW must not nest that lock.
        // A throwing constructor never builds the shared_ptr, so release the id here.
        T* created = nullptr;
        try {
            created = new T(newTaskId, std::move(taskName), std::forward<TaskArgs>(taskArgs)...);
        } catch (...) {
            _dropTaskRegistrations(newTaskId);
            _releaseTaskId(newTaskId);
            throw;
        }
        task = std::shared_ptr<T>(created, TaskRelease<T>{newTaskId});

        {
            std::lock_guard lock(_taskMutex);
            const bool inserted = _taskMap.try_emplace(newTaskId, task).second;
            ASSERT_FOR_FATAL(inserted == true);
            if (auto* syncTask = dynamic_cast<SyncTask*>(task.get())) {
                _syncTaskList.push_back(syncTask);
            }
        }

        // Pure virtuals are unavailable in the constructor. `task` keeps the object
        // alive if deleteTask unlinks it here; the map iterator would not.
        task->init();
        return newTaskId;
    }
};

} // namespace uOS

#include "child_state_machine.h"

#endif // uOS_H
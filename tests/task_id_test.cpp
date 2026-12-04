#include "detail/logger.h"
#include "detail/sync_task_scanner.h"
#include "uOS.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <iostream>
#include <set>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

static_assert(std::is_same_v<uOS::TaskId, uint16_t>);
static_assert(std::is_same_v<uOS::TimerId, uint16_t>);
static_assert(std::is_same_v<uOS::SignalId, uint16_t>);

namespace {

int g_fails = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL " << msg << "\n";
        ++g_fails;
    }
}

class IdTask : public uOS::SyncTask {
public:
    IdTask(uOS::TaskId id, std::string inst) : SyncTask(id, std::move(inst)) {}

private:
    std::string _getTaskName(void) const override { return "IdTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override { return {}; }
    HandleResult _topInitialTrans(void) override { return HandleResult::Ignored; }
};

bool hasCapturedSubstring(const std::string& needle) {
    const auto lines = uOS::Logger::capturedUi();
    return std::any_of(lines.begin(), lines.end(), [&](const std::string& line) { return line.find(needle) != std::string::npos; });
}

void initFw(const std::string& appName, const uOS::Config& config = {}) {
    char arg0[] = "task_id_test";
    char arg1[] = "--no-tui";
    char arg2[] = "--no-cli";
    char* argv[] = {arg0, arg1, arg2};
    uOS::FW::init(3, argv, appName, config);
}

template <class Fn> void runInChild(const char* name, Fn&& fn) {
    std::cout.flush();
    std::cerr.flush();
    const pid_t pid = ::fork();
    if (pid == 0) {
        g_fails = 0;
        fn();
        std::cout.flush();
        std::cerr.flush();
        ::_exit(g_fails == 0 ? 0 : 1);
    }
    int status = 0;
    const pid_t waited = ::waitpid(pid, &status, 0);
    expect(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, name);
}

template <class Fn> void expectDeath(const char* name, Fn&& fn) {
    std::cout.flush();
    std::cerr.flush();
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int devNull = ::open("/dev/null", O_WRONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDOUT_FILENO);
            ::dup2(devNull, STDERR_FILENO);
            ::close(devNull);
        }
        fn();
        ::_exit(0);
    }
    int status = 0;
    const pid_t waited = ::waitpid(pid, &status, 0);
    expect(waited == pid && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, name);
}

void testDefaultTaskCapacity() {
    uOS::Logger::init(0, nullptr, "task-id-test");

    uOS::FW::deleteTask(uOS::NO_TASK_ID);

    const uOS::TaskId first = uOS::FW::createTask<IdTask>("a");
    expect(first != uOS::NO_TASK_ID, "first createTask is not zero");
    uOS::FW::deleteTask(first);

    const uOS::TaskId again = uOS::FW::createTask<IdTask>("b");
    expect(again != uOS::NO_TASK_ID, "id after delete is not zero");
    uOS::FW::deleteTask(again);

    const uOS::TaskId left = uOS::FW::createTask<IdTask>("c");
    const uOS::TaskId right = uOS::FW::createTask<IdTask>("d");
    expect(left != uOS::NO_TASK_ID && right != uOS::NO_TASK_ID && left != right, "two live tasks get distinct non-zero ids");
    uOS::FW::deleteTask(left);
    uOS::FW::deleteTask(right);

    // Default live capacity without explicit FW::init: 1..DEFAULT_MAX_TASK_COUNT (1023 live tasks).
    constexpr int defaultLiveCap = static_cast<int>(uOS::DEFAULT_MAX_TASK_COUNT);
    std::vector<uOS::TaskId> ids;
    ids.reserve(static_cast<std::size_t>(defaultLiveCap));
    std::set<uOS::TaskId> seen;
    bool allNonZero = true;
    for (int i = 0; i < defaultLiveCap; ++i) {
        const uOS::TaskId id = uOS::FW::createTask<IdTask>(std::to_string(i));
        if (id == uOS::NO_TASK_ID) {
            allNonZero = false;
        }
        seen.insert(id);
        ids.push_back(id);
    }
    expect(allNonZero, "full default allocation never returns zero");
    expect(seen.size() == ids.size(), "full default allocation ids are unique");

    for (uOS::TaskId id : ids) {
        uOS::FW::deleteTask(id);
    }
    uOS::Logger::stop();
}

void testCustomConfigAndTimerWrap() {
    initFw("task-id-custom", {
                                 .maxTaskCount = 16,
                                 .maxTimerCount = 8,
                                 .advanced = {.syncTasksPerThread = 4},
                             });

    std::vector<uOS::TaskId> customTasks;
    std::set<uOS::TaskId> customTaskSet;
    for (uint32_t i = 0; i < 16; ++i) {
        const uOS::TaskId id = uOS::FW::createTask<IdTask>("ct" + std::to_string(i));
        customTasks.push_back(id);
        customTaskSet.insert(id);
    }
    expect(customTaskSet.size() == 16 && customTaskSet.count(uOS::NO_TASK_ID) == 0, "custom maxTaskCount allocates 16 unique non-zero IDs");

    // Exhaust 8 timers, cancel half, re-allocate across wrap-around multiple times.
    const uOS::TaskId timerTarget = customTasks[0];
    std::vector<uOS::TimerId> activeTimers;
    std::set<uOS::TimerId> timerSet;
    for (int i = 0; i < 8; ++i) {
        const uOS::TimerId tid = uOS::FW::postEventIn(1000, timerTarget, uOS::new_e<>(uOS::INT_SIGNAL_START));
        activeTimers.push_back(tid);
        timerSet.insert(tid);
    }
    expect(timerSet.size() == 8 && timerSet.count(uOS::IDLE_TIMER_ID) == 0, "custom maxTimerCount allocates 8 unique non-zero timer IDs");

    for (int round = 0; round < 4; ++round) {
        for (int i = 0; i < 4; ++i) {
            uOS::FW::cancelTimedEvent(activeTimers[static_cast<size_t>(i)]);
        }
        activeTimers.erase(activeTimers.begin(), activeTimers.begin() + 4);
        for (int i = 0; i < 4; ++i) {
            const uOS::TimerId tid = uOS::FW::postEventIn(1000, timerTarget, uOS::new_e<>(uOS::INT_SIGNAL_START));
            expect(tid != uOS::IDLE_TIMER_ID && tid <= 8, "wrapped timer ID stays in 1..maxTimerCount");
            activeTimers.push_back(tid);
        }
        std::set<uOS::TimerId> liveSet(activeTimers.begin(), activeTimers.end());
        expect(liveSet.size() == 8, "all 8 live timer IDs remain unique across ring-buffer wrap-around");
    }

    for (uOS::TimerId tid : activeTimers) {
        uOS::FW::cancelTimedEvent(tid);
    }
    for (uOS::TaskId id : customTasks) {
        uOS::FW::deleteTask(id);
    }
    uOS::Logger::stop();
}

void testZeroClamp() {
    initFw("task-id-zero", {
                               .maxTaskCount = 0,
                               .maxTimerCount = 0,
                               .advanced = {.syncTasksPerThread = 0},
                           });
    const uOS::TaskId id = uOS::FW::createTask<IdTask>("only-task");
    expect(id == 1, "zero-clamped maxTaskCount allows 1 task");
    const uOS::TimerId tid = uOS::FW::postEventIn(1000, id, uOS::new_e<>(uOS::INT_SIGNAL_START));
    expect(tid == 1, "zero-clamped maxTimerCount allows 1 timer");
    uOS::FW::cancelTimedEvent(tid);
    uOS::FW::deleteTask(id);
    uOS::Logger::stop();

    expect(hasCapturedSubstring("maxTaskCount (0) is invalid"), "error logged when maxTaskCount is 0");
    expect(hasCapturedSubstring("maxTimerCount (0) is invalid"), "error logged when maxTimerCount is 0");
    expect(hasCapturedSubstring("syncTasksPerThread (0) is invalid"), "error logged when syncTasksPerThread is 0");
}

void testOverMaxClampAndScanCap() {
    // maxTaskCount = 5000 clamps to 4095. With default syncTasksPerThread = 144,
    // requested scan threads is 4095 / 144 + 1 = 29 (not 35 from unclamped 5000,
    // and not 8 from ignored default 1023).
    initFw("task-id-clamped", {
                                  .maxTaskCount = 5000,
                                  .maxTimerCount = 70000,
                              });
    std::thread fwThread([]() { uOS::FW::run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uOS::FW::kill();
    fwThread.join();

    expect(hasCapturedSubstring("exceeds maximum (4095)"), "error logged when maxTaskCount exceeds 4095");
    expect(hasCapturedSubstring("exceeds maximum (65535)"), "error logged when maxTimerCount exceeds 65535");
    if (uOS::maxSyncScanThreadCount() < 29) {
        expect(hasCapturedSubstring("Requested sync scan thread count (29) exceeds host limit"),
               "clamped maxTaskCount=4095 with default divisor requests 29 scan threads and warns");
    }
}

void testExplicit4095ScanCap() {
    // Explicit maxTaskCount = 4095 with default divisor (144) asks for 29 threads,
    // discriminating against ignored default maxTaskCount = 1023 (8 threads).
    initFw("scan-cap-4095", {
                                .maxTaskCount = 4095,
                                .maxTimerCount = 16,
                            });
    std::thread fwThread([]() { uOS::FW::run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uOS::FW::kill();
    fwThread.join();

    if (uOS::maxSyncScanThreadCount() < 29) {
        expect(hasCapturedSubstring("Requested sync scan thread count (29) exceeds host limit"),
               "maxTaskCount=4095 with default syncTasksPerThread=144 requests 29 threads and warns");
    }
}

} // namespace

int main() {
    ::setenv("UOS_LOG_CAPTURE", "1", 1);

    // Pure unit checks for host scan-thread cap bounds.
    expect(uOS::maxSyncScanThreadCount(0) == 8, "unknown hardware_concurrency falls back to 8");
    expect(uOS::maxSyncScanThreadCount(1) == 2, "1-core host floors scan thread cap at 2");
    expect(uOS::maxSyncScanThreadCount(8) == 8, "8-core host caps scan threads at 8");
    expect(uOS::maxSyncScanThreadCount(64) == 64, "64-core host caps scan threads at 64");
    expect(uOS::maxSyncScanThreadCount(128) == 64, "128-core host ceilings scan thread cap at 64");

    // Each FW lifecycle scenario runs in its own child process (one FW::init per process).
    runInChild("default task capacity", testDefaultTaskCapacity);
    runInChild("custom config and timer wrap", testCustomConfigAndTimerWrap);
    runInChild("zero clamp", testZeroClamp);
    runInChild("over-max clamp and scan cap", testOverMaxClampAndScanCap);
    runInChild("explicit 4095 scan cap", testExplicit4095ScanCap);

    // Death tests proving configured caps and single-init guard are actually enforced.
    expectDeath("custom maxTaskCount=16 aborts on 17th task", []() {
        initFw("death-task-cap", {.maxTaskCount = 16, .maxTimerCount = 8});
        std::signal(SIGABRT, SIG_DFL);
        for (int i = 0; i < 16; ++i) {
            uOS::FW::createTask<IdTask>("t" + std::to_string(i));
        }
        uOS::FW::createTask<IdTask>("overflow");
    });

    expectDeath("custom maxTimerCount=8 aborts on 9th timer", []() {
        initFw("death-timer-cap", {.maxTaskCount = 4, .maxTimerCount = 8});
        std::signal(SIGABRT, SIG_DFL);
        const uOS::TaskId id = uOS::FW::createTask<IdTask>("t0");
        for (int i = 0; i < 8; ++i) {
            uOS::FW::postEventIn(1000, id, uOS::new_e<>(uOS::INT_SIGNAL_START));
        }
        uOS::FW::postEventIn(1000, id, uOS::new_e<>(uOS::INT_SIGNAL_START));
    });

    expectDeath("zero-clamped maxTaskCount=0 aborts on 2nd task", []() {
        initFw("death-zero-task", {.maxTaskCount = 0, .maxTimerCount = 4});
        std::signal(SIGABRT, SIG_DFL);
        uOS::FW::createTask<IdTask>("t0");
        uOS::FW::createTask<IdTask>("overflow");
    });

    expectDeath("zero-clamped maxTimerCount=0 aborts on 2nd timer", []() {
        initFw("death-zero-timer", {.maxTaskCount = 4, .maxTimerCount = 0});
        std::signal(SIGABRT, SIG_DFL);
        const uOS::TaskId id = uOS::FW::createTask<IdTask>("t0");
        uOS::FW::postEventIn(1000, id, uOS::new_e<>(uOS::INT_SIGNAL_START));
        uOS::FW::postEventIn(1000, id, uOS::new_e<>(uOS::INT_SIGNAL_START));
    });

    expectDeath("second FW::init in same process aborts", []() {
        initFw("death-second-init-1");
        std::signal(SIGABRT, SIG_DFL);
        initFw("death-second-init-2");
    });

    if (g_fails != 0) {
        std::cerr << g_fails << " failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

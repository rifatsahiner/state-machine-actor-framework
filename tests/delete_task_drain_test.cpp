#include "uOS.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

int g_fails = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "FAIL: " << msg << "\n";
        ++g_fails;
    }
}

bool waitFor(std::function<bool()> pred, std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

constexpr uOS::SignalId SIG_SEQ = uOS::INT_SIGNAL_START + 1;
constexpr uOS::SignalId SIG_GATE = uOS::INT_SIGNAL_START + 2;
constexpr uOS::SignalId SIG_SELF_POST = uOS::INT_SIGNAL_START + 3;
constexpr uOS::SignalId SIG_LATE_EXT = uOS::INT_SIGNAL_START + 4;
constexpr uOS::SignalId SIG_TERMINATE = uOS::INT_SIGNAL_START + 5;
constexpr uOS::SignalId SIG_SELF_STOP = uOS::INT_SIGNAL_START + 6;
constexpr uOS::SignalId SIG_GO_B = uOS::INT_SIGNAL_START + 7;
constexpr uOS::SignalId SIG_WORK_IN_B = uOS::INT_SIGNAL_START + 8;
constexpr uOS::SignalId SIG_OUT_EXIT_A = uOS::INT_SIGNAL_START + 9;
constexpr uOS::SignalId SIG_OUT_ENTER_B = uOS::INT_SIGNAL_START + 10;
constexpr uOS::SignalId SIG_OUT_ENTER_B_SUB = uOS::INT_SIGNAL_START + 11;
constexpr uOS::SignalId SIG_OUT_WORK_B = uOS::INT_SIGNAL_START + 12;
constexpr uOS::SignalId SIG_OUT_PUB_ENTER_B = uOS::INT_SIGNAL_START + 13;
constexpr uOS::SignalId SIG_DELETE_TARGET = uOS::INT_SIGNAL_START + 14;
constexpr uOS::SignalId SIG_SELF_DELETE_DRAIN = uOS::INT_SIGNAL_START + 15;
constexpr uOS::SignalId SIG_POST_AND_DELETE_TARGET = uOS::INT_SIGNAL_START + 16;
constexpr uOS::SignalId SIG_MUTUAL_DELETE = uOS::INT_SIGNAL_START + 17;

struct SeqEvent : uOS::Event {
    int value = 0;
};

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool entered = false;
    bool released = false;

    void enterAndWait() {
        std::unique_lock<std::mutex> lock(mu);
        entered = true;
        cv.notify_all();
        cv.wait(lock, [this] { return released; });
    }

    bool waitEntered(std::chrono::milliseconds timeout = 2000ms) {
        std::unique_lock<std::mutex> lock(mu);
        return cv.wait_for(lock, timeout, [this] { return entered; });
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(mu);
            released = true;
        }
        cv.notify_all();
    }
};

struct Trace {
    std::mutex mu;
    std::vector<std::string> entries;
    std::atomic<int> inDispatch{0};
    std::atomic<bool> concurrentDispatchSeen{false};
    std::atomic<bool> destroyed{false};
    std::vector<std::thread::id> dispatchThreads;

    void record(std::string item) {
        std::lock_guard<std::mutex> lock(mu);
        entries.push_back(std::move(item));
    }

    void recordThread(std::thread::id tid) {
        std::lock_guard<std::mutex> lock(mu);
        dispatchThreads.push_back(tid);
    }

    std::vector<std::string> snapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return entries;
    }

    std::vector<std::thread::id> threadsSnapshot() {
        std::lock_guard<std::mutex> lock(mu);
        return dispatchThreads;
    }
};

template <typename BaseTask>
class RecorderTask : public BaseTask {
public:
    RecorderTask(uOS::TaskId id, std::string inst, std::shared_ptr<Trace> trace, std::shared_ptr<Gate> gate = nullptr,
                 std::function<void()> onSelfPostEvent = nullptr)
        : BaseTask(id, std::move(inst)), _trace(std::move(trace)), _gate(std::move(gate)), _onSelfPostEvent(std::move(onSelfPostEvent)) {}

    ~RecorderTask() override {
        if (_trace) {
            _trace->record("dtor");
            _trace->destroyed.store(true, std::memory_order_release);
        }
    }

private:
    using State = uOS::StateMachine::State;
    using HandleResult = uOS::StateMachine::HandleResult;

    std::string _getTaskName(void) const override { return "RecorderTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {{static_cast<State>(&RecorderTask::active), "active"}};
    }

    HandleResult _topInitialTrans(void) override { return this->_trans(&RecorderTask::active); }

    HandleResult active(const uOS::Event& event) {
        if (event.signal == uOS::StateMachine::ENTRY_SIG || event.signal == uOS::StateMachine::EXIT_SIG ||
            event.signal == uOS::StateMachine::INIT_SIG) {
            return this->_handled();
        }

        const int prev = _trace->inDispatch.fetch_add(1, std::memory_order_acq_rel);
        if (prev != 0) {
            _trace->concurrentDispatchSeen.store(true, std::memory_order_release);
        }
        struct DispatchGuard {
            Trace* t;
            ~DispatchGuard() { t->inDispatch.fetch_sub(1, std::memory_order_acq_rel); }
        } guard{_trace.get()};

        switch (event.signal) {
            case SIG_GATE: {
                _trace->recordThread(std::this_thread::get_id());
                _trace->record("gate");
                if (_gate) {
                    _gate->enterAndWait();
                }
                return this->_handled();
            }
            case SIG_SEQ: {
                const auto& se = uOS::recast_e<SeqEvent>(event);
                _trace->recordThread(std::this_thread::get_id());
                _trace->record("ev:" + std::to_string(se.value));
                return this->_handled();
            }
            case SIG_SELF_POST: {
                const auto& se = uOS::recast_e<SeqEvent>(event);
                _trace->record("self:" + std::to_string(se.value));
                auto extra = this->template new_e<SeqEvent>(SIG_SELF_POST);
                extra->value = se.value + 100;
                this->_selfPost(std::move(extra));
                if (_onSelfPostEvent) {
                    _onSelfPostEvent();
                }
                return this->_handled();
            }
            case SIG_LATE_EXT: {
                _trace->record("late_ext");
                return this->_handled();
            }
            case SIG_TERMINATE: {
                _trace->record("terminate");
                return this->_trans(&RecorderTask::_terminationState);
            }
            case SIG_SELF_STOP: {
                _trace->record("self_stop");
                this->_selfStop();
                return this->_handled();
            }
            case SIG_SELF_DELETE_DRAIN: {
                _trace->record("self_del_drain");
                uOS::FW::deleteTask(this->_id, true);
                return this->_handled();
            }
            default:
                return this->_super(&RecorderTask::top);
        }
    }

    std::shared_ptr<Trace> _trace;
    std::shared_ptr<Gate> _gate;
    std::function<void()> _onSelfPostEvent;
};

class ObserverTask : public uOS::SyncTask {
public:
    ObserverTask(uOS::TaskId id, std::string inst, std::shared_ptr<Trace> trace) : SyncTask(id, std::move(inst)), _trace(std::move(trace)) {}

private:
    std::string _getTaskName(void) const override { return "ObserverTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {{static_cast<State>(&ObserverTask::listen), "listen"}};
    }

    HandleResult _topInitialTrans(void) override {
        _subscribe(SIG_OUT_PUB_ENTER_B);
        return _trans(&ObserverTask::listen);
    }

    HandleResult listen(const uOS::Event& event) {
        switch (event.signal) {
            case SIG_OUT_EXIT_A:
                _trace->record("exit_A");
                return _handled();
            case SIG_OUT_ENTER_B:
                _trace->record("enter_B");
                return _handled();
            case SIG_OUT_PUB_ENTER_B:
                _trace->record("pub_enter_B");
                return _handled();
            case SIG_OUT_ENTER_B_SUB:
                _trace->record("enter_B_sub");
                return _handled();
            case SIG_OUT_WORK_B:
                _trace->record("work_B");
                return _handled();
            default:
                return _super(&ObserverTask::top);
        }
    }

    std::shared_ptr<Trace> _trace;
};

template <typename BaseTask>
class TransitionTask : public BaseTask {
public:
    TransitionTask(uOS::TaskId id, std::string inst, uOS::TaskId observerId) : BaseTask(id, std::move(inst)), _observerId(observerId) {}

private:
    using State = uOS::StateMachine::State;
    using HandleResult = uOS::StateMachine::HandleResult;

    std::string _getTaskName(void) const override { return "TransitionTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {
            {static_cast<State>(&TransitionTask::stateA), "stateA"},
            {static_cast<State>(&TransitionTask::stateB), "stateB"},
            {static_cast<State>(&TransitionTask::stateBSub), "stateBSub"},
        };
    }

    HandleResult _topInitialTrans(void) override { return this->_trans(&TransitionTask::stateA); }

    HandleResult stateA(const uOS::Event& event) {
        switch (event.signal) {
            case uOS::StateMachine::EXIT_SIG:
                uOS::FW::postEvent(_observerId, this->template new_e<uOS::Event>(SIG_OUT_EXIT_A));
                return this->_handled();
            case SIG_GO_B:
                return this->_trans(&TransitionTask::stateB);
            default:
                return this->_super(&TransitionTask::top);
        }
    }

    HandleResult stateB(const uOS::Event& event) {
        switch (event.signal) {
            case uOS::StateMachine::ENTRY_SIG:
                uOS::FW::postEvent(_observerId, this->template new_e<uOS::Event>(SIG_OUT_ENTER_B));
                uOS::FW::publishEvent(this->template new_e<uOS::Event>(SIG_OUT_PUB_ENTER_B));
                return this->_handled();
            case uOS::StateMachine::INIT_SIG:
                return this->_trans(&TransitionTask::stateBSub);
            default:
                return this->_super(&TransitionTask::top);
        }
    }

    HandleResult stateBSub(const uOS::Event& event) {
        switch (event.signal) {
            case uOS::StateMachine::ENTRY_SIG:
                uOS::FW::postEvent(_observerId, this->template new_e<uOS::Event>(SIG_OUT_ENTER_B_SUB));
                return this->_handled();
            case SIG_WORK_IN_B:
                uOS::FW::postEvent(_observerId, this->template new_e<uOS::Event>(SIG_OUT_WORK_B));
                return this->_handled();
            default:
                return this->_super(&TransitionTask::stateB);
        }
    }

    uOS::TaskId _observerId;
};

template <typename BaseTask>
class DeleterTask : public BaseTask {
public:
    DeleterTask(uOS::TaskId id, std::string inst, uOS::TaskId targetId, std::shared_ptr<std::atomic<bool>> doneFlag)
        : BaseTask(id, std::move(inst)), _targetId(targetId), _done(std::move(doneFlag)) {}

private:
    using State = uOS::StateMachine::State;
    using HandleResult = uOS::StateMachine::HandleResult;

    std::string _getTaskName(void) const override { return "DeleterTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {{static_cast<State>(&DeleterTask::ready), "ready"}};
    }

    HandleResult _topInitialTrans(void) override { return this->_trans(&DeleterTask::ready); }

    HandleResult ready(const uOS::Event& event) {
        if (event.signal == SIG_DELETE_TARGET) {
            uOS::FW::deleteTask(_targetId, true);
            _done->store(true, std::memory_order_release);
            return this->_handled();
        }
        if (event.signal == SIG_POST_AND_DELETE_TARGET) {
            auto e1 = uOS::new_e<SeqEvent>(SIG_SEQ);
            e1->value = 11;
            auto e2 = uOS::new_e<SeqEvent>(SIG_SEQ);
            e2->value = 22;
            uOS::FW::postEvent(_targetId, std::move(e1));
            uOS::FW::postEvent(_targetId, std::move(e2));
            uOS::FW::deleteTask(_targetId, true);
            _done->store(true, std::memory_order_release);
            return this->_handled();
        }
        return this->_super(&DeleterTask::top);
    }

    uOS::TaskId _targetId;
    std::shared_ptr<std::atomic<bool>> _done;
};

struct TwoPartyBarrier {
    std::mutex mu;
    std::condition_variable cv;
    int arrived = 0;

    bool arriveAndWait(std::chrono::milliseconds timeout = 2000ms) {
        std::unique_lock<std::mutex> lock(mu);
        ++arrived;
        if (arrived >= 2) {
            cv.notify_all();
            return true;
        }
        return cv.wait_for(lock, timeout, [this] { return arrived >= 2; });
    }
};

class IdleFillerSyncTask : public uOS::SyncTask {
public:
    IdleFillerSyncTask(uOS::TaskId id, std::string inst) : SyncTask(id, std::move(inst)) {}

private:
    std::string _getTaskName(void) const override { return "IdleFillerSyncTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {{static_cast<State>(&IdleFillerSyncTask::idle), "idle"}};
    }
    HandleResult _topInitialTrans(void) override { return _trans(&IdleFillerSyncTask::idle); }
    HandleResult idle(const uOS::Event&) { return _super(&IdleFillerSyncTask::top); }
};

class MutualPeerSyncTask : public uOS::SyncTask {
public:
    MutualPeerSyncTask(uOS::TaskId id, std::string inst, std::shared_ptr<Trace> trace, std::shared_ptr<TwoPartyBarrier> barrier,
                       std::shared_ptr<std::atomic<uOS::TaskId>> peerId, bool drainPeer, std::shared_ptr<std::atomic<bool>> barrierOk)
        : SyncTask(id, std::move(inst)), _trace(std::move(trace)), _barrier(std::move(barrier)), _peerId(std::move(peerId)),
          _drainPeer(drainPeer), _barrierOk(std::move(barrierOk)) {}

    ~MutualPeerSyncTask() override {
        _trace->record("dtor");
        _trace->destroyed.store(true, std::memory_order_release);
    }

private:
    std::string _getTaskName(void) const override { return "MutualPeerSyncTask"; }
    std::vector<std::pair<State, std::string_view>> _getStateNameMap(void) const override {
        return {{static_cast<State>(&MutualPeerSyncTask::active), "active"}};
    }
    HandleResult _topInitialTrans(void) override { return _trans(&MutualPeerSyncTask::active); }
    HandleResult active(const uOS::Event& event) {
        switch (event.signal) {
            case SIG_MUTUAL_DELETE: {
                _trace->recordThread(std::this_thread::get_id());
                const bool synced = _barrier->arriveAndWait();
                if (!synced) {
                    _barrierOk->store(false, std::memory_order_release);
                }
                _trace->record("mutual");
                uOS::FW::deleteTask(_peerId->load(std::memory_order_acquire), _drainPeer);
                return _handled();
            }
            case SIG_SEQ: {
                const auto& se = uOS::recast_e<SeqEvent>(event);
                _trace->record("ev:" + std::to_string(se.value));
                return _handled();
            }
            default:
                return _super(&MutualPeerSyncTask::top);
        }
    }

    std::shared_ptr<Trace> _trace;
    std::shared_ptr<TwoPartyBarrier> _barrier;
    std::shared_ptr<std::atomic<uOS::TaskId>> _peerId;
    bool _drainPeer;
    std::shared_ptr<std::atomic<bool>> _barrierOk;
};

std::shared_ptr<SeqEvent> makeSeq(uOS::SignalId sig, int val) {
    auto e = uOS::new_e<SeqEvent>(sig);
    e->value = val;
    return e;
}

void testDefaultImmediateDelete() {
    // SyncTask: default deleteTask discards queued events
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-imm", trace);
        uOS::FW::startTask(id);
        for (int i = 1; i <= 4; ++i) {
            uOS::FW::postEvent(id, makeSeq(SIG_SEQ, i));
        }
        uOS::FW::deleteTask(id);
        const auto log = trace->snapshot();
        expect(log == std::vector<std::string>{"dtor"}, "SyncTask default deleteTask discards queued events");
    }

    // AsyncTask: default deleteTask discards queued events after current in-flight event
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-imm", trace, gate);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for immediate delete test");
        for (int i = 1; i <= 4; ++i) {
            uOS::FW::postEvent(id, makeSeq(SIG_SEQ, i));
        }

        std::thread deleter([id]() { uOS::FW::deleteTask(id); });
        std::this_thread::sleep_for(20ms);
        gate->release();
        deleter.join();

        const auto log = trace->snapshot();
        expect(log == std::vector<std::string>{"gate", "dtor"}, "AsyncTask default deleteTask discards queued events");
    }
}

void testStopAndResumeWithDrain() {
    // SyncTask: stopTask(id, true, true) drains, then resumeTask works
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-stop-drain", trace);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 2));
        uOS::FW::stopTask(id, true, true);

        expect(trace->snapshot() == (std::vector<std::string>{"ev:1", "ev:2"}), "SyncTask stopTask(true, true) drains queued events");
        expect(uOS::FW::isTaskIdle(id), "SyncTask is idle after stopTask(true, true)");

        // Event posted while stopped stays queued until resume(false)
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));
        uOS::FW::resumeTask(id, false);
        uOS::FW::stopTask(id, true, true);
        expect(trace->snapshot() == (std::vector<std::string>{"ev:1", "ev:2", "ev:3"}), "SyncTask resume(false) + stopTask(true, true) drains post-stop event");

        uOS::FW::deleteTask(id);
        expect(trace->destroyed.load(), "SyncTask destroyed cleanly after stop+resume+delete");
    }

    // AsyncTask: stopTask(id, true, true) drains on worker thread, then resumeTask works
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-stop-drain", trace, gate);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for stopTask drain test");
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 2));

        std::thread stopper([id]() { uOS::FW::stopTask(id, true, true); });
        std::this_thread::sleep_for(20ms);
        gate->release();
        stopper.join();

        expect(trace->snapshot() == (std::vector<std::string>{"gate", "ev:1", "ev:2"}), "AsyncTask stopTask(true, true) drains queued events");

        uOS::FW::resumeTask(id, true);
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));
        uOS::FW::stopTask(id, true, true);
        expect(trace->snapshot() == (std::vector<std::string>{"gate", "ev:1", "ev:2", "ev:3"}), "AsyncTask resume + stopTask(true, true) drains new event");

        uOS::FW::deleteTask(id);
        expect(trace->destroyed.load(), "AsyncTask destroyed cleanly after stop+resume+delete");
    }
}

void testDeleteWithDrainFifoAndThreadAffinity() {
    // SyncTask without FW::run()
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-del-drain", trace);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 10));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 20));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 30));

        uOS::FW::deleteTask(id, true);
        expect(trace->snapshot() == (std::vector<std::string>{"ev:10", "ev:20", "ev:30", "dtor"}),
               "SyncTask deleteTask(true) drains FIFO before destructor");
    }

    // AsyncTask: drains FIFO on its own worker thread (not caller thread) before destructor
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-del-drain", trace, gate);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for deleteTask drain test");
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 10));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 20));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 30));

        std::thread::id deleterTid;
        std::thread deleter([id, &deleterTid]() {
            deleterTid = std::this_thread::get_id();
            uOS::FW::deleteTask(id, true);
        });
        std::this_thread::sleep_for(20ms);
        gate->release();
        deleter.join();

        expect(trace->snapshot() == (std::vector<std::string>{"gate", "ev:10", "ev:20", "ev:30", "dtor"}),
               "AsyncTask deleteTask(true) drains FIFO before destructor");

        const auto tids = trace->threadsSnapshot();
        bool allOnWorker = tids.size() == 4;
        for (const auto tid : tids) {
            if (tid != tids.front() || tid == deleterTid) {
                allOnWorker = false;
            }
        }
        expect(allOnWorker, "AsyncTask drained all events on its own dedicated worker thread");
    }
}

void testStateTransitionsAndEntryExitOutputsDuringDrain() {
    const std::vector<std::string> expected{"exit_A", "enter_B", "pub_enter_B", "enter_B_sub", "work_B"};

    // SyncTask
    {
        auto obsTrace = std::make_shared<Trace>();
        auto obsId = uOS::FW::createTask<ObserverTask>("obs-sync", obsTrace);
        uOS::FW::startTask(obsId);

        auto id = uOS::FW::createTask<TransitionTask<uOS::SyncTask>>("trans-sync", obsId);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GO_B));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_WORK_IN_B));

        uOS::FW::deleteTask(id, true);
        uOS::FW::stopTask(obsId, true, true);
        expect(obsTrace->snapshot() == expected, "SyncTask drain runs HSM transitions and entry/exit/init output events");
        uOS::FW::deleteTask(obsId);
    }

    // AsyncTask
    {
        auto obsTrace = std::make_shared<Trace>();
        auto obsId = uOS::FW::createTask<ObserverTask>("obs-async", obsTrace);
        uOS::FW::startTask(obsId);

        auto id = uOS::FW::createTask<TransitionTask<uOS::AsyncTask>>("trans-async", obsId);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GO_B));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_WORK_IN_B));

        uOS::FW::deleteTask(id, true);
        uOS::FW::stopTask(obsId, true, true);
        expect(obsTrace->snapshot() == expected, "AsyncTask drain runs HSM transitions and entry/exit/init output events");
        uOS::FW::deleteTask(obsId);
    }
}

void testCutoffDropsPostDeleteAndSelfPostEvents() {
    // SyncTask: _selfPost and external post during drain are dropped (no livelock)
    {
        auto trace = std::make_shared<Trace>();
        uOS::TaskId id = uOS::NO_TASK_ID;
        id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-cutoff", trace, nullptr, [&id]() {
            uOS::FW::postEvent(id, uOS::new_e<>(SIG_LATE_EXT));
        });
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, makeSeq(SIG_SELF_POST, 1));
        uOS::FW::postEvent(id, makeSeq(SIG_SELF_POST, 2));

        uOS::FW::deleteTask(id, true);
        expect(trace->snapshot() == (std::vector<std::string>{"self:1", "self:2", "dtor"}),
               "SyncTask drops _selfPost and external events posted after deleteTask(true) begins");
    }

    // AsyncTask: _selfPost and external post during drain are dropped (no livelock)
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        uOS::TaskId id = uOS::NO_TASK_ID;
        id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-cutoff", trace, gate, [&id]() {
            uOS::FW::postEvent(id, uOS::new_e<>(SIG_LATE_EXT));
        });
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for cutoff test");
        uOS::FW::postEvent(id, makeSeq(SIG_SELF_POST, 1));
        uOS::FW::postEvent(id, makeSeq(SIG_SELF_POST, 2));

        std::thread deleter([id]() { uOS::FW::deleteTask(id, true); });
        std::this_thread::sleep_for(20ms);
        // Post after deleteTask(true) has switched state to Draining
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_LATE_EXT));
        gate->release();
        deleter.join();

        expect(trace->snapshot() == (std::vector<std::string>{"gate", "self:1", "self:2", "dtor"}),
               "AsyncTask drops _selfPost and external events posted after deleteTask(true) begins");
    }
}

void testSelfDeleteAndSelfStopDuringDrain() {
    // SyncTask: _terminationState (_selfDelete) mid-drain
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-selfdel", trace);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_TERMINATE));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));

        uOS::FW::deleteTask(id, true);
        expect(trace->snapshot() == (std::vector<std::string>{"ev:1", "terminate", "dtor"}),
               "SyncTask _selfDelete mid-drain skips remaining events cleanly");
    }

    // SyncTask: _selfStop mid-drain
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-selfstop", trace);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_SELF_STOP));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));

        uOS::FW::deleteTask(id, true);
        expect(trace->snapshot() == (std::vector<std::string>{"ev:1", "self_stop", "dtor"}),
               "SyncTask _selfStop mid-drain skips remaining events cleanly");
    }

    // AsyncTask: _terminationState (_selfDelete) mid-drain
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-selfdel", trace, gate);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for selfDelete mid-drain test");
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_TERMINATE));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));

        std::thread deleter([id]() { uOS::FW::deleteTask(id, true); });
        std::this_thread::sleep_for(20ms);
        gate->release();
        deleter.join();

        expect(trace->snapshot() == (std::vector<std::string>{"gate", "ev:1", "terminate", "dtor"}),
               "AsyncTask _selfDelete mid-drain skips remaining events cleanly");
    }

    // AsyncTask: _selfStop mid-drain
    {
        auto trace = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-selfstop", trace, gate);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for selfStop mid-drain test");
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_SELF_STOP));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 3));

        std::thread deleter([id]() { uOS::FW::deleteTask(id, true); });
        std::this_thread::sleep_for(20ms);
        gate->release();
        deleter.join();

        expect(trace->snapshot() == (std::vector<std::string>{"gate", "ev:1", "self_stop", "dtor"}),
               "AsyncTask _selfStop mid-drain skips remaining events cleanly");
    }
}

void testNonRunningTasksDoNotDispatchOnDrain() {
    // Never-started SyncTask & AsyncTask
    {
        auto st = std::make_shared<Trace>();
        auto sid = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-unstarted", st);
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 1));
        uOS::FW::deleteTask(sid, true);
        expect(st->snapshot() == std::vector<std::string>{"dtor"}, "Never-started SyncTask does not dispatch on deleteTask(true)");

        auto at = std::make_shared<Trace>();
        auto aid = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-unstarted", at);
        uOS::FW::postEvent(aid, makeSeq(SIG_SEQ, 1));
        uOS::FW::deleteTask(aid, true);
        expect(at->snapshot() == std::vector<std::string>{"dtor"}, "Never-started AsyncTask does not dispatch on deleteTask(true)");
    }

    // Already-stopped SyncTask & AsyncTask
    {
        auto st = std::make_shared<Trace>();
        auto sid = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-stopped", st);
        uOS::FW::startTask(sid);
        uOS::FW::stopTask(sid, true, false);
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 1));
        uOS::FW::deleteTask(sid, true);
        expect(st->snapshot() == std::vector<std::string>{"dtor"}, "Already-stopped SyncTask does not dispatch on deleteTask(true)");

        auto at = std::make_shared<Trace>();
        auto aid = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-stopped", at);
        uOS::FW::startTask(aid);
        uOS::FW::stopTask(aid, true, false);
        uOS::FW::postEvent(aid, makeSeq(SIG_SEQ, 1));
        uOS::FW::deleteTask(aid, true);
        expect(at->snapshot() == std::vector<std::string>{"dtor"}, "Already-stopped AsyncTask does not dispatch on deleteTask(true)");
    }
}

void testNonScanInlineDrainDeletes() {
    // 1. Non-scan (_syncScanActive == false): FW::stopTask(A, true, true) inline drain
    // where A's handler calls FW::deleteTask(A, true) on itself. FW::stopTask's stack
    // shared_ptr keeps A alive until _drainCycle finishes remaining queued events.
    {
        auto trace = std::make_shared<Trace>();
        auto id = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-nonscan-selfdel", trace);
        uOS::FW::startTask(id);
        uOS::FW::postEvent(id, uOS::new_e<>(SIG_SELF_DELETE_DRAIN));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 2));

        uOS::FW::stopTask(id, true, true);
        expect(trace->destroyed.load(std::memory_order_acquire),
               "Non-scan inline drain self-delete destroys task when FW::stopTask returns");
        expect(trace->snapshot() == (std::vector<std::string>{"self_del_drain", "ev:1", "ev:2", "dtor"}),
               "Non-scan inline drain self-delete finishes all queued events before destructor");
    }

    // 2. Non-scan (_syncScanActive == false): two concurrent FW::stopTask(true, true)
    // inline drains mutually deleting each other via FW::deleteTask(peer, true).
    // Each thread's FW::stopTask frame keeps its own draining task alive until done.
    {
        auto traceA = std::make_shared<Trace>();
        auto traceB = std::make_shared<Trace>();
        auto barrier = std::make_shared<TwoPartyBarrier>();
        auto barrierOk = std::make_shared<std::atomic<bool>>(true);
        auto peerOfA = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);
        auto peerOfB = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);

        const auto idA = uOS::FW::createTask<MutualPeerSyncTask>("nonscan-a", traceA, barrier, peerOfA, true, barrierOk);
        const auto idB = uOS::FW::createTask<MutualPeerSyncTask>("nonscan-b", traceB, barrier, peerOfB, true, barrierOk);
        peerOfA->store(idB, std::memory_order_release);
        peerOfB->store(idA, std::memory_order_release);

        uOS::FW::startTask(idA);
        uOS::FW::startTask(idB);
        uOS::FW::postEvent(idA, uOS::new_e<>(SIG_MUTUAL_DELETE));
        uOS::FW::postEvent(idA, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(idA, makeSeq(SIG_SEQ, 2));
        uOS::FW::postEvent(idB, uOS::new_e<>(SIG_MUTUAL_DELETE));
        uOS::FW::postEvent(idB, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(idB, makeSeq(SIG_SEQ, 2));

        std::thread tA([idA]() { uOS::FW::stopTask(idA, true, true); });
        std::thread tB([idB]() { uOS::FW::stopTask(idB, true, true); });
        tA.join();
        tB.join();

        expect(barrierOk->load(std::memory_order_acquire), "Non-scan mutual inline drains ran concurrently");
        expect(traceA->destroyed.load(std::memory_order_acquire) && traceB->destroyed.load(std::memory_order_acquire),
               "Non-scan mutual inline drains destroyed both tasks after draining");
        expect(traceA->snapshot() == (std::vector<std::string>{"mutual", "ev:1", "ev:2", "dtor"}),
               "Non-scan mutual inline drain peer A drained full queue before destructor");
        expect(traceB->snapshot() == (std::vector<std::string>{"mutual", "ev:1", "ev:2", "dtor"}),
               "Non-scan mutual inline drain peer B drained full queue before destructor");
    }
}

void testAsyncStopResumeRaceStress() {
    auto trace = std::make_shared<Trace>();
    auto id = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-stop-resume-stress", trace);
    uOS::FW::startTask(id);
    uOS::FW::stopTask(id, true, false);

    constexpr int kRounds = 200;
    std::atomic<bool> start{false};

    std::thread resumer([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < kRounds; ++i) {
            uOS::FW::resumeTask(id, true);
            uOS::FW::postEvent(id, makeSeq(SIG_SEQ, i));
        }
    });

    std::thread stopper([&]() {
        while (!start.load(std::memory_order_acquire)) {
        }
        for (int i = 0; i < kRounds; ++i) {
            uOS::FW::stopTask(id, true, (i % 2) == 0);
        }
    });

    start.store(true, std::memory_order_release);
    resumer.join();
    stopper.join();

    // Ensure task is left in a consistent, usable state after concurrent stop/resume stress.
    uOS::FW::stopTask(id, true, false);
    const auto beforeCount = trace->snapshot().size();
    uOS::FW::resumeTask(id, true);
    uOS::FW::postEvent(id, makeSeq(SIG_SEQ, 9999));
    uOS::FW::deleteTask(id, true);

    const auto log = trace->snapshot();
    expect(log.size() >= beforeCount + 2 && log[log.size() - 2] == "ev:9999" && log.back() == "dtor",
           "AsyncTask remains consistent and deadlock-free after concurrent stop(true)/resume stress");
}

void testLiveFrameworkConcurrency() {
    // Prepare parallel sync-scan mutual-delete tasks BEFORE FW::run() starts so both slices
    // are guaranteed to enter their peer handlers concurrently on tick 0.
    // Total sync tasks = 146 (>= DEFAULT_SYNC_TASKS_PER_THREAD = 144) -> 2 scan threads:
    // Slice 0: [0, 73) contains A1 (idx 0) and A2 (idx 1).
    // Slice 1: [73, 146) contains B1 (idx 144) and B2 (idx 145).
    auto traceA1 = std::make_shared<Trace>();
    auto traceB1 = std::make_shared<Trace>();
    auto barrier1 = std::make_shared<TwoPartyBarrier>();
    auto barrier1Ok = std::make_shared<std::atomic<bool>>(true);
    auto peerOfA1 = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);
    auto peerOfB1 = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);

    auto traceA2 = std::make_shared<Trace>();
    auto traceB2 = std::make_shared<Trace>();
    auto barrier2 = std::make_shared<TwoPartyBarrier>();
    auto barrier2Ok = std::make_shared<std::atomic<bool>>(true);
    auto peerOfA2 = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);
    auto peerOfB2 = std::make_shared<std::atomic<uOS::TaskId>>(uOS::NO_TASK_ID);

    const auto idA1 = uOS::FW::createTask<MutualPeerSyncTask>("peer-a1", traceA1, barrier1, peerOfA1, false, barrier1Ok);
    const auto idA2 = uOS::FW::createTask<MutualPeerSyncTask>("peer-a2", traceA2, barrier2, peerOfA2, true, barrier2Ok);

    std::vector<uOS::TaskId> fillers;
    fillers.reserve(uOS::DEFAULT_SYNC_TASKS_PER_THREAD - 2);
    for (size_t i = 0; i < uOS::DEFAULT_SYNC_TASKS_PER_THREAD - 2; ++i) {
        const auto fid = uOS::FW::createTask<IdleFillerSyncTask>("f" + std::to_string(i));
        uOS::FW::startTask(fid);
        fillers.push_back(fid);
    }

    const auto idB1 = uOS::FW::createTask<MutualPeerSyncTask>("peer-b1", traceB1, barrier1, peerOfB1, false, barrier1Ok);
    const auto idB2 = uOS::FW::createTask<MutualPeerSyncTask>("peer-b2", traceB2, barrier2, peerOfB2, true, barrier2Ok);

    peerOfA1->store(idB1, std::memory_order_release);
    peerOfB1->store(idA1, std::memory_order_release);
    peerOfA2->store(idB2, std::memory_order_release);
    peerOfB2->store(idA2, std::memory_order_release);

    uOS::FW::startTask(idA1);
    uOS::FW::startTask(idB1);
    uOS::FW::startTask(idA2);
    uOS::FW::startTask(idB2);

    // Queue events for both mutual-delete pairs before launching FW::run()
    uOS::FW::postEvent(idA1, uOS::new_e<>(SIG_MUTUAL_DELETE));
    uOS::FW::postEvent(idA1, makeSeq(SIG_SEQ, 1));
    uOS::FW::postEvent(idB1, uOS::new_e<>(SIG_MUTUAL_DELETE));
    uOS::FW::postEvent(idB1, makeSeq(SIG_SEQ, 1));

    uOS::FW::postEvent(idA2, uOS::new_e<>(SIG_MUTUAL_DELETE));
    uOS::FW::postEvent(idA2, makeSeq(SIG_SEQ, 1));
    uOS::FW::postEvent(idA2, makeSeq(SIG_SEQ, 2));
    uOS::FW::postEvent(idB2, uOS::new_e<>(SIG_MUTUAL_DELETE));
    uOS::FW::postEvent(idB2, makeSeq(SIG_SEQ, 1));
    uOS::FW::postEvent(idB2, makeSeq(SIG_SEQ, 2));

    std::thread fwThread([]() { uOS::FW::run(); });

    // Regression 1: Parallel sync-scan mutual immediate delete (no ABBA deadlock)
    expect(waitFor([&]() { return traceA1->destroyed.load(std::memory_order_acquire) && traceB1->destroyed.load(std::memory_order_acquire); }),
           "Parallel sync-scan mutual deleteTask(false) finishes without deadlock");
    expect(barrier1Ok->load(std::memory_order_acquire), "Parallel mutual deleteTask(false) peers ran concurrently on two scan slices");
    {
        const auto tA = traceA1->threadsSnapshot();
        const auto tB = traceB1->threadsSnapshot();
        expect(!tA.empty() && !tB.empty() && tA.front() != tB.front(),
               "Mutual deleteTask(false) peers executed on distinct SyncTaskScanner threads");
    }

    // Regression 2: Parallel sync-scan mutual draining delete (no ABBA deadlock, both queues drained)
    expect(waitFor([&]() { return traceA2->destroyed.load(std::memory_order_acquire) && traceB2->destroyed.load(std::memory_order_acquire); }),
           "Parallel sync-scan mutual deleteTask(true) finishes without deadlock");
    expect(barrier2Ok->load(std::memory_order_acquire), "Parallel mutual deleteTask(true) peers ran concurrently on two scan slices");
    expect(traceA2->snapshot() == (std::vector<std::string>{"mutual", "ev:1", "ev:2", "dtor"}),
           "Parallel mutual deleteTask(true) peer A drained full queue before graveyard destruction");
    expect(traceB2->snapshot() == (std::vector<std::string>{"mutual", "ev:1", "ev:2", "dtor"}),
           "Parallel mutual deleteTask(true) peer B drained full queue before graveyard destruction");

    for (auto fid : fillers) {
        uOS::FW::deleteTask(fid);
    }

    // Regression 3: SyncTask calling deleteTask(ownId, true) from its own handler during live scan
    // (including a subsequent queued event and _selfStop after early unlink)
    {
        auto st = std::make_shared<Trace>();
        auto sid = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-self-del-drain", st);
        uOS::FW::startTask(sid);
        uOS::FW::postEvent(sid, uOS::new_e<>(SIG_SELF_DELETE_DRAIN));
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 2));

        expect(waitFor([&]() { return st->destroyed.load(std::memory_order_acquire); }),
               "SyncTask self deleteTask(ownId, true) drains and destroys without assert");
        expect(st->snapshot() == (std::vector<std::string>{"self_del_drain", "ev:1", "ev:2", "dtor"}),
               "SyncTask self deleteTask(ownId, true) processed remaining queued events before graveyard destruction");
    }
    {
        auto st = std::make_shared<Trace>();
        auto sid = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-self-del-then-stop", st);
        uOS::FW::startTask(sid);
        uOS::FW::postEvent(sid, uOS::new_e<>(SIG_SELF_DELETE_DRAIN));
        uOS::FW::postEvent(sid, uOS::new_e<>(SIG_SELF_STOP));
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 99));

        expect(waitFor([&]() { return st->destroyed.load(std::memory_order_acquire); }),
               "SyncTask _selfStop after early unlink in self deleteTask(ownId, true) does not crash");
        expect(st->snapshot() == (std::vector<std::string>{"self_del_drain", "self_stop", "dtor"}),
               "SyncTask _selfStop after self deleteTask(ownId, true) skips remaining events cleanly");
    }

    // Regression 4: SyncTask A posts to SyncTask B and calls deleteTask(B, true) AFTER B already ran in the same scan
    {
        auto traceB = std::make_shared<Trace>();
        auto syncB = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-b-already-ran", traceB);
        uOS::FW::startTask(syncB);

        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        auto syncA = uOS::FW::createTask<DeleterTask<uOS::SyncTask>>("sync-a-post-and-del", syncB, doneFlag);
        uOS::FW::startTask(syncA);

        // syncB is earlier in _syncTaskList than syncA; syncB has no events when visited,
        // then syncA posts ev:11, ev:22 to syncB and immediately calls deleteTask(syncB, true).
        uOS::FW::postEvent(syncA, uOS::new_e<>(SIG_POST_AND_DELETE_TARGET));

        expect(waitFor([&]() { return doneFlag->load(std::memory_order_acquire) && traceB->destroyed.load(std::memory_order_acquire); }),
               "SyncTask A post+deleteTask(B, true) completes after B already ran in the same scan");
        expect(traceB->snapshot() == (std::vector<std::string>{"ev:11", "ev:22", "dtor"}),
               "SyncTask B drained events posted after its earlier runCycle in the same scan");

        uOS::FW::deleteTask(syncA);
    }

    // 8a: Non-blocking drain stopTask(id, false, true) for both SyncTask and AsyncTask under live FW::run()
    {
        auto st = std::make_shared<Trace>();
        auto sid = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-nb-drain", st);
        uOS::FW::startTask(sid);
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(sid, makeSeq(SIG_SEQ, 2));
        uOS::FW::stopTask(sid, false, true);

        const bool syncDone = waitFor([&]() { return st->snapshot().size() == 2 && uOS::FW::isTaskIdle(sid); });
        expect(syncDone && st->snapshot() == (std::vector<std::string>{"ev:1", "ev:2"}),
               "SyncTask non-blocking stopTask(false, true) drains on FW::run() tick");
        uOS::FW::deleteTask(sid);

        auto at = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto aid = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-nb-drain", at, gate);
        uOS::FW::startTask(aid);
        uOS::FW::postEvent(aid, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for non-blocking stopTask(false, true)");
        uOS::FW::postEvent(aid, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(aid, makeSeq(SIG_SEQ, 2));
        uOS::FW::stopTask(aid, false, true);
        gate->release();

        const bool asyncDone = waitFor([&]() { return at->snapshot().size() == 3 && uOS::FW::isTaskIdle(aid); });
        expect(asyncDone && at->snapshot() == (std::vector<std::string>{"gate", "ev:1", "ev:2"}),
               "AsyncTask non-blocking stopTask(false, true) drains on its worker thread");
        uOS::FW::deleteTask(aid);
    }

    // 8b: AsyncTask calls deleteTask(syncId, true) while SyncTaskScanner is actively mid-dispatch on syncId
    {
        auto st = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto syncId = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-overlap", st, gate);
        uOS::FW::startTask(syncId);

        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        auto deleterId = uOS::FW::createTask<DeleterTask<uOS::AsyncTask>>("async-deleter", syncId, doneFlag);
        uOS::FW::startTask(deleterId);

        uOS::FW::postEvent(syncId, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "SyncTask entered gate inside live SyncTaskScanner scan");

        for (int i = 1; i <= 5; ++i) {
            uOS::FW::postEvent(syncId, makeSeq(SIG_SEQ, i));
        }

        // Trigger AsyncTask to call FW::deleteTask(syncId, true) while SyncTaskScanner holds _inCycle
        uOS::FW::postEvent(deleterId, uOS::new_e<>(SIG_DELETE_TARGET));
        std::this_thread::sleep_for(25ms);
        // Post a late event after deleteTask started draining
        uOS::FW::postEvent(syncId, uOS::new_e<>(SIG_LATE_EXT));

        gate->release();

        expect(waitFor([&]() { return doneFlag->load(std::memory_order_acquire); }), "AsyncTask finished deleteTask(syncId, true)");
        expect(waitFor([&]() { return st->destroyed.load(std::memory_order_acquire); }), "Overlapped SyncTask retired after scan finished");
        expect(!st->concurrentDispatchSeen.load(std::memory_order_acquire), "Zero concurrent dispatch() on SyncTask during overlap");
        expect(st->snapshot() == (std::vector<std::string>{"gate", "ev:1", "ev:2", "ev:3", "ev:4", "ev:5", "dtor"}),
               "Overlapped SyncTask processed exact queued FIFO events and dropped late post");

        uOS::FW::deleteTask(deleterId);
    }

    // 8c: SyncTask A calls deleteTask(syncB, true) during a live FW::run() scan
    {
        auto traceB = std::make_shared<Trace>();
        auto syncB = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-b", traceB);
        uOS::FW::startTask(syncB);

        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        auto syncA = uOS::FW::createTask<DeleterTask<uOS::SyncTask>>("sync-a", syncB, doneFlag);
        uOS::FW::startTask(syncA);

        // Post to syncB and trigger syncA to delete syncB with drainQueue=true
        uOS::FW::postEvent(syncB, makeSeq(SIG_SEQ, 1));
        uOS::FW::postEvent(syncB, makeSeq(SIG_SEQ, 2));
        uOS::FW::postEvent(syncA, uOS::new_e<>(SIG_DELETE_TARGET));

        expect(waitFor([&]() { return doneFlag->load(std::memory_order_acquire) && traceB->destroyed.load(std::memory_order_acquire); }),
               "SyncTask A deleted SyncTask B with drainQueue=true during scan");
        expect(!traceB->concurrentDispatchSeen.load(std::memory_order_acquire), "Zero concurrent dispatch() on SyncTask B");
        expect(traceB->snapshot() == (std::vector<std::string>{"ev:1", "ev:2", "dtor"}),
               "SyncTask B drained all queued events before retirement");

        uOS::FW::deleteTask(syncA);
    }

    // 8d: AsyncTask _selfDelete during deleteTask(true) leaves no stale _deleteList entry for reused TaskId
    {
        auto t1 = std::make_shared<Trace>();
        auto gate = std::make_shared<Gate>();
        auto id1 = uOS::FW::createTask<RecorderTask<uOS::AsyncTask>>("async-reuse-1", t1, gate);
        uOS::FW::startTask(id1);
        uOS::FW::postEvent(id1, uOS::new_e<>(SIG_GATE));
        expect(gate->waitEntered(), "AsyncTask entered gate for TaskId reuse safety test");
        uOS::FW::postEvent(id1, uOS::new_e<>(SIG_TERMINATE));

        std::thread deleter([id1]() { uOS::FW::deleteTask(id1, true); });
        std::this_thread::sleep_for(20ms);
        gate->release();
        deleter.join();

        // Immediately create a new task; it will reuse id1. Let FW::run() execute _handleDelete() several times.
        auto t2 = std::make_shared<Trace>();
        auto id2 = uOS::FW::createTask<RecorderTask<uOS::SyncTask>>("sync-reuse-2", t2);
        uOS::FW::startTask(id2);
        std::this_thread::sleep_for(60ms);

        expect(!t2->destroyed.load(std::memory_order_acquire), "Newly created task reusing TaskId is not deleted by stale _deleteList");
        uOS::FW::postEvent(id2, makeSeq(SIG_SEQ, 99));
        expect(waitFor([&]() { return t2->snapshot() == std::vector<std::string>{"ev:99"}; }),
               "Newly created task reusing TaskId processes events normally");
        uOS::FW::deleteTask(id2);
    }

    uOS::FW::kill();
    fwThread.join();
}

} // namespace

int main() {
    ::setenv("UOS_LOG_CAPTURE", "1", 1);
    char arg0[] = "delete_task_drain_test";
    char arg1[] = "--no-tui";
    char arg2[] = "--no-cli";
    char* argv[] = {arg0, arg1, arg2};
    uOS::FW::init(3, argv, "delete-task-drain-test");

    testDefaultImmediateDelete();
    testStopAndResumeWithDrain();
    testDeleteWithDrainFifoAndThreadAffinity();
    testStateTransitionsAndEntryExitOutputsDuringDrain();
    testCutoffDropsPostDeleteAndSelfPostEvents();
    testSelfDeleteAndSelfStopDuringDrain();
    testNonRunningTasksDoNotDispatchOnDrain();
    testNonScanInlineDrainDeletes();
    testAsyncStopResumeRaceStress();
    testLiveFrameworkConcurrency();

    if (g_fails != 0) {
        std::cerr << g_fails << " failed\n";
        return 1;
    }
    std::cout << "ok\n";
    return 0;
}

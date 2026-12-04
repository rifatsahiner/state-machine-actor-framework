#ifndef uOS_DEFS_H
#define uOS_DEFS_H

#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>

namespace uOS {

// Runtime framework configuration limits and defaults.
// ID 0 is reserved (NO_TASK_ID / IDLE_TIMER_ID):
// - Live tasks use IDs 1..maxTaskCount (max 4095; internal usage table has maxTaskCount + 1 entries).
// - Live timers use IDs 1..maxTimerCount (max 65535; free-list holds maxTimerCount entries).
constexpr uint32_t MAX_TASK_COUNT_LIMIT = 4095;
constexpr uint32_t MAX_TIMER_COUNT_LIMIT = 65535;

constexpr uint32_t DEFAULT_MAX_TASK_COUNT = 1023;
constexpr uint32_t DEFAULT_MAX_TIMER_COUNT = 4096;

// One more scan thread per this many registered sync tasks.
// thread_count = count / syncTasksPerThread + 1
// 144 puts 1024 tasks on 8 threads. A CPU-only sweep on this 8-thread
// machine was a little faster at 16, and 8 stayed within 15% of that on a
// warm run. Five threads, from a 256 divisor, stayed outside that band.
constexpr uint32_t DEFAULT_SYNC_TASKS_PER_THREAD = 144;

struct Config {
    uint32_t maxTaskCount = DEFAULT_MAX_TASK_COUNT;
    uint32_t maxTimerCount = DEFAULT_MAX_TIMER_COUNT;

    struct Advanced {
        uint32_t syncTasksPerThread = DEFAULT_SYNC_TASKS_PER_THREAD;
    } advanced{};
};

// timerId
using TimerId = uint16_t;

// Not a live timer. Allocation never returns this value.
constexpr TimerId IDLE_TIMER_ID = 0;

// taskId
using TaskId = uint16_t;

// Not a live task. Allocation never returns this value. Distinct from isTaskIdle.
constexpr TaskId NO_TASK_ID = 0;

// signal
using SignalId = uint16_t;

// published tick signals
constexpr SignalId SIG_TICK_SEC = static_cast<SignalId>(4);
constexpr SignalId SIG_TICK_MIN = static_cast<SignalId>(5);
constexpr SignalId SIG_TICK_HOUR = static_cast<SignalId>(6);

// Offsets for user signals
constexpr SignalId INT_SIGNAL_START = static_cast<SignalId>(7);
constexpr SignalId CHILD_SIGNAL_START = static_cast<SignalId>(64);
constexpr SignalId EXT_SIGNAL_START = static_cast<SignalId>(96);

// event
struct Event {
    SignalId signal;
    std::optional<TaskId> source;

    constexpr Event(SignalId s = 0, std::optional<TaskId> src = std::nullopt) : signal(s), source(src) {}

    virtual ~Event() = default;
};

// event utility
template <class T = Event> std::shared_ptr<T> new_e(std::optional<SignalId> signalId = std::nullopt) {
    static_assert(std::is_base_of_v<Event, T>);

    auto ptr = std::make_shared<T>();
    if (signalId) {
        ptr->signal = signalId.value();
    }
    return ptr;
}

template <class T> const T& recast_e(const Event& eventRef) {
    static_assert(std::is_base_of_v<Event, T>);
#ifndef NDEBUG
    // exact runtime type check in debug mode
    if (typeid(eventRef) != typeid(T)) {
        throw std::runtime_error("Type mismatch in recast_e: Expected exactly " + std::string(typeid(T).name()) + ", got " +
                                 std::string(typeid(eventRef).name()));
    }
#endif
    return static_cast<const T&>(eventRef);
}

// Same values as quill::LogLevel, minus Backtrace. LOG_TRACE is TRACE_L1.
// LOG_NONE is a threshold that drops every statement.
enum class LogLevel : uint8_t {
    LOG_TRACE_L3 = 0,
    LOG_TRACE_L2,
    LOG_TRACE_L1,
    LOG_TRACE = LOG_TRACE_L1,
    LOG_DEBUG,
    LOG_INFO,
    LOG_NOTICE,
    LOG_WARNING,
    LOG_ERROR,
    LOG_CRITICAL,
    LOG_NONE = 10
};

// define the unreachable intrinsic based on compiler
#if defined(_MSC_VER)
#define FW_UNREACHABLE() __assume(0)
#elif defined(__GNUC__) || defined(__clang__)
#define FW_UNREACHABLE() __builtin_unreachable()
#else
#define FW_UNREACHABLE()
#endif

// custom assert for fatal errors that uses regulear assert in debug mode and aborts in release mode
#ifdef NDEBUG
// Release Build: Abort and hint to the compiler that this is unreachable
#define ASSERT_FOR_FATAL(expr)                                                                                                                       \
    do {                                                                                                                                             \
        if (!(expr)) {                                                                                                                               \
            std::abort();                                                                                                                            \
            FW_UNREACHABLE();                                                                                                                        \
        }                                                                                                                                            \
    } while (0)
#else
// Debug Build: Use standard assert for breakpoints
#define ASSERT_FOR_FATAL(expr) assert(expr)
#endif

} // namespace uOS

#endif // uOS_DEFS_H
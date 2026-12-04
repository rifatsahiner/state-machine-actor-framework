#ifndef LOGGER_H
#define LOGGER_H

#include "log_stream.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uOS {

struct LogLimits {
    std::uintmax_t maxFileBytes = 64ull * 1024ull * 1024ull;
    std::uintmax_t maxFolderBytes = 1024ull * 1024ull * 1024ull;
    std::size_t maxFolderFiles = 4096;
};

inline constexpr uint16_t kSystemViewId = 0xFFFE;
static_assert(MAX_TASK_COUNT_LIMIT < kSystemViewId, "TaskId range must not collide with kSystemViewId");

class Logger {
public:
    static void init(int argc, char* argv[], const std::string& appName = "uOS", std::optional<std::function<void(void)>> quitCb = std::nullopt);
    static void start(void);
    static void stop(void);
    // Call after the run loop has stopped accepting work and before task
    // destructors run. Process exit then flushes in Logger::stop() instead of
    // waiting on one logger removal per task. Mid-run deleteTask still waits.
    static void beginFrameworkShutdown();

    static LogStream openTask(std::string_view actorName, std::string_view instName, TaskId id, LogLimits limits = {});
    static void detachTask(TaskId id);

    static void setSystemLogLevels(LogLevel fileLevel, LogLevel uiLevel);
    static void setTaskLogLevels(TaskId id, LogLevel fileLevel, LogLevel uiLevel);
    static LogLevel systemFileLogLevel();
    static LogLevel systemUiLogLevel();
    static LogLevel taskFileLogLevel(TaskId id);
    static LogLevel taskUiLogLevel(TaskId id);

    static std::filesystem::path logRoot();
    // Lines handed to the TUI or the console since init. Empty unless UOS_LOG_CAPTURE is set.
    static std::vector<std::string> capturedUi();

private:
    static LogStream makeStream(const std::filesystem::path& folder, const std::filesystem::path& path, std::string loggerName, std::string typeName,
                                uint16_t viewId, LogLimits limits, bool system, TaskId id, bool attachTui = true);
};

} // namespace uOS

#endif

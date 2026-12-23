#ifndef LOGGER_H
#define LOGGER_H

// nexus-agent logger: std-only. Three `Logger::log` overloads plus a level
// enum; timestamp formatting uses std::time (no Qt).
//
// NOTE: logging goes to a FILE, not stdout/stderr. The TUI owns the terminal
// (nexustui runs the terminal in raw mode), so any std::cout write would be
// drawn over / interleave with the widget buffer and corrupt the interface.
// Inspect the tail of the log file (default ./nexus-agent.log) to debug.

#include <ctime>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>

class Logger
{
public:
    enum Level { DEBUG, INFO, WARN, ERROR };

    static void log(const std::string &message, Level level = INFO, const std::string &module = "main")
    {
        output(message, level, module);
    }

    static void log(const char* message, Level level = INFO, const char* module = "main")
    {
        output(std::string(message), level, std::string(module));
    }

    /// THE TEST SEAM (the config-interface pass, Task 2): install a sink to
    /// CAPTURE every logged line — the loader's WARN pins (the L3
    /// provider-without-api_url warn, the overlay-shadow warn) are asserted
    /// through it. Null by default; production never sets it. The sink is
    /// invoked under the same logMutex as the file write (thread-safe), and
    /// a null sink is a single branch (no measurable cost).
    using LogSink = std::function<void(const std::string&, Level,
                                       const std::string&)>;
    static void setTestSink(LogSink sink) { sinkRef() = std::move(sink); }

    // Lazily opened, append-mode log file. Never closed explicitly — the
    // process-lifetime static keeps it open until exit.
    static std::ofstream &stream()
    {
        // Per-RUN log file (2026-09-26): one process, one file — the old
        // shared append-mode log interleaved concurrent runs (live session
        // + loadtest harness + operator restarts) and made "check the log"
        // useless. Name carries the epoch seconds so the newest run sorts
        // last; `ls -t nexus-agent-*.log | head -1` is the live one.
        static std::ofstream s([] {
          char buf[64];
          std::snprintf(buf, sizeof(buf), "nexus-agent-%lld.log",
                       (long long)std::time(nullptr));
          return std::string(buf);
        }(),
                              std::ios::app);
        return s;
    }

private:
    /// The sink storage (function-local static — header-only, no ODR issue).
    static LogSink& sinkRef()
    {
        static LogSink s;
        return s;
    }

    static void output(const std::string &message, Level level, const std::string &module)
    {
        static std::mutex logMutex;
        std::lock_guard<std::mutex> lock(logMutex);
        std::time_t now = std::time(nullptr);
        char ts[24];
        std::strftime(ts, sizeof(ts), "[%Y-%m-%d %H:%M:%S]", std::localtime(&now));
        const char* lvl = (level == DEBUG ? "[DEBUG]"
                           : level == INFO ? "[INFO]"
                           : level == WARN ? "[WARNING]"
                           : "[ERROR]");
        stream() << ts << " [" << module << "] " << lvl << " " << message << std::endl;
        // THE TEST SEAM: a captured sink sees every line (under logMutex ✓).
        LogSink& sink = sinkRef();
        if (sink) sink(message, level, module);
    }
};

#endif

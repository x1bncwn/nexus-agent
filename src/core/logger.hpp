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

    // Lazily opened, append-mode log file. Never closed explicitly — the
    // process-lifetime static keeps it open until exit.
    static std::ofstream &stream()
    {
        static std::ofstream s("nexus-agent.log", std::ios::app);
        return s;
    }

private:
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
    }
};

#endif

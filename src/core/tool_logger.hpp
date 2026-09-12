#ifndef TOOL_LOGGER_H
#define TOOL_LOGGER_H

#include <string>
#include <iostream>
#include <mutex>
#include <chrono>
#include <ctime>

// tool::Logger is a thin wrapper over the shared Logger (file-backed); the
// TUI owns stdout when it's running, so tool messages must not write there.
#include "logger.hpp"

namespace tool {

enum Level { DEBUG, INFO, WARN, ERROR };

class Logger {
public:
    static void log(const std::string& message, Level level = INFO, const std::string& module = "tool") {
        ::Logger::Level lvl = ::Logger::INFO;
        switch (level) {
            case tool::DEBUG: lvl = ::Logger::DEBUG; break;
            case tool::INFO: lvl = ::Logger::INFO; break;
            case tool::WARN: lvl = ::Logger::WARN; break;
            case tool::ERROR: lvl = ::Logger::ERROR; break;
        }
        ::Logger::log(message, lvl, module);
    }
};

} // namespace tool

#endif // TOOL_LOGGER_H
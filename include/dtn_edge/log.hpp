#pragma once

#include <string>

namespace dtn {

enum class LogLevel {
    Error = 0,
    Warn = 1,
    Info = 2,
    Debug = 3,
};

// Minimal structured logger. In production the daemon writes to stderr, which
// systemd captures in journald together with the unit's SyslogIdentifier.
// A file destination is also supported for non-systemd deployments.
//
// Format:
//   2026-12-07T12:00:00Z level=info component=acquisition msg="client accepted"
//
// Secrets must never be passed to this API.
class Logger {
public:
    static bool configure(const std::string& level,
                          const std::string& output,
                          std::string& error);

    static void log(LogLevel level,
                    const std::string& component,
                    const std::string& message);

    static void error(const std::string& component, const std::string& message);
    static void warn(const std::string& component, const std::string& message);
    static void info(const std::string& component, const std::string& message);
    static void debug(const std::string& component, const std::string& message);

    static void shutdown();

    static bool parse_level(const std::string& text, LogLevel& out);
    static const char* level_name(LogLevel level);

private:
    static void write(LogLevel level,
                      const std::string& component,
                      const std::string& message);
};

} // namespace dtn

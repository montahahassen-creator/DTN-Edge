#include "dtn_edge/log.hpp"

#include <cstdio>
#include <ctime>
#include <fstream>
#include <mutex>
#include <sstream>

namespace dtn {
namespace {

std::mutex g_mutex;
LogLevel g_level = LogLevel::Info;
std::string g_output = "stderr";
std::ofstream g_file;
bool g_file_open = false;

std::string now_iso() {
    std::time_t now = std::time(nullptr);
    std::tm utc{};
    gmtime_r(&now, &utc);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return buffer;
}

std::string escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (char c : value) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\x%02x",
                                  static_cast<unsigned char>(c));
                    out += buffer;
                }
                else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

} // namespace

bool Logger::parse_level(const std::string& text, LogLevel& out) {
    if (text == "error") { out = LogLevel::Error; return true; }
    if (text == "warn" || text == "warning") { out = LogLevel::Warn; return true; }
    if (text == "info") { out = LogLevel::Info; return true; }
    if (text == "debug") { out = LogLevel::Debug; return true; }
    return false;
}

const char* Logger::level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Error: return "error";
        case LogLevel::Warn: return "warn";
        case LogLevel::Info: return "info";
        case LogLevel::Debug: return "debug";
    }
    return "info";
}

bool Logger::configure(const std::string& level,
                       const std::string& output,
                       std::string& error) {
    LogLevel parsed = LogLevel::Info;
    if (!parse_level(level, parsed)) {
        error = "invalid log level: " + level;
        return false;
    }

    std::lock_guard<std::mutex> lock(g_mutex);

    if (output == "stderr" || output == "stdout") {
        g_output = output;
        g_file.close();
        g_file_open = false;
    }
    else if (!output.empty()) {
        g_file.open(output, std::ios::app);
        if (!g_file) {
            error = "cannot open log file: " + output;
            return false;
        }
        g_output = output;
        g_file_open = true;
    }
    else {
        error = "log output must not be empty";
        return false;
    }

    g_level = parsed;
    return true;
}

void Logger::write(LogLevel level,
                   const std::string& component,
                   const std::string& message) {
    std::lock_guard<std::mutex> lock(g_mutex);

    if (static_cast<int>(level) > static_cast<int>(g_level)) {
        return;
    }

    std::ostringstream line;
    line << now_iso()
         << " level=" << level_name(level)
         << " component=" << escape(component)
         << " msg=\"" << escape(message) << "\"\n";
    const std::string text = line.str();

    if (g_file_open) {
        g_file << text;
        g_file.flush();
    }
    else if (g_output == "stdout") {
        std::fwrite(text.data(), 1, text.size(), stdout);
        std::fflush(stdout);
    }
    else {
        std::fwrite(text.data(), 1, text.size(), stderr);
        std::fflush(stderr);
    }
}

void Logger::log(LogLevel level,
                 const std::string& component,
                 const std::string& message) {
    write(level, component, message);
}

void Logger::error(const std::string& component, const std::string& message) {
    write(LogLevel::Error, component, message);
}

void Logger::warn(const std::string& component, const std::string& message) {
    write(LogLevel::Warn, component, message);
}

void Logger::info(const std::string& component, const std::string& message) {
    write(LogLevel::Info, component, message);
}

void Logger::debug(const std::string& component, const std::string& message) {
    write(LogLevel::Debug, component, message);
}

void Logger::shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file_open) {
        g_file.flush();
        g_file.close();
        g_file_open = false;
    }
}

} // namespace dtn

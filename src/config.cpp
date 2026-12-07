#include "dtn_edge/config.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace dtn {
namespace {

// ---------------------------------------------------------------------------
// A deliberately small YAML subset parser.
//
// Supported:
//   key: value
//   key:
//     nested: value
//   list:
//     - item
//   # comments, single/double quoted strings, booleans, integers, doubles.
//
// This is enough for the daemon configuration and avoids adding a YAML
// dependency to an embedded target. Any unsupported construct is rejected with
// a line number instead of being silently ignored.
// ---------------------------------------------------------------------------

struct Scalar {
    std::string value;
    int line{0};
};

struct Sequence {
    std::vector<std::pair<std::string, int>> items;
};

struct Document {
    std::map<std::string, Scalar> scalars;
    std::map<std::string, Sequence> sequences;
    std::set<std::string> sections;

    const Scalar* scalar(const std::string& key) const {
        auto it = scalars.find(key);
        return it == scalars.end() ? nullptr : &it->second;
    }

    const Sequence* sequence(const std::string& key) const {
        auto it = sequences.find(key);
        return it == sequences.end() ? nullptr : &it->second;
    }
};

std::string trim(const std::string& text) {
    std::size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin]))) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::string strip_comment(const std::string& line) {
    bool single = false;
    bool double_quote = false;
    bool escaped = false;

    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (c == '\\' && double_quote) {
            escaped = true;
            continue;
        }
        if (c == '\'' && !double_quote) {
            single = !single;
            continue;
        }
        if (c == '"' && !single) {
            double_quote = !double_quote;
            continue;
        }
        if (c == '#' && !single && !double_quote &&
            (i == 0 || std::isspace(static_cast<unsigned char>(line[i - 1])))) {
            return line.substr(0, i);
        }
    }
    return line;
}

bool unquote(const std::string& raw, std::string& out, std::string& error) {
    const std::string value = trim(raw);
    if (value.empty()) {
        out.clear();
        return true;
    }

    const char quote = value.front();
    if (quote != '"' && quote != '\'') {
        out = value;
        return true;
    }

    out.clear();
    std::size_t i = 1;
    bool closed = false;

    while (i < value.size()) {
        const char c = value[i++];
        if (c == quote) {
            if (quote == '\'' && i < value.size() && value[i] == '\'') {
                out.push_back('\'');
                ++i;
                continue;
            }
            closed = true;
            break;
        }
        if (quote == '"' && c == '\\') {
            if (i >= value.size()) {
                error = "unterminated escape sequence";
                return false;
            }
            const char escape = value[i++];
            switch (escape) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case '0': out.push_back('\0'); break;
                default:
                    error = std::string("unsupported escape \\") + escape;
                    return false;
            }
            continue;
        }
        out.push_back(c);
    }

    if (!closed) {
        error = "unterminated quoted string";
        return false;
    }

    if (!trim(value.substr(i)).empty()) {
        error = "unexpected text after quoted string";
        return false;
    }

    return true;
}

bool parse_document(const std::string& path,
                    std::ifstream& input,
                    Document& doc,
                    std::string& error) {
    struct Level {
        int indent;
        std::string key;
    };
    std::vector<Level> stack;

    std::string line;
    int line_number = 0;

    auto fail = [&](const std::string& detail) {
        error = path + ":" + std::to_string(line_number) + ": " + detail;
        return false;
    };

    auto join_path = [&](const std::string& key) {
        std::string full;
        for (const Level& level : stack) {
            if (!full.empty()) {
                full += ".";
            }
            full += level.key;
        }
        if (!full.empty() && !key.empty()) {
            full += ".";
        }
        full += key;
        return full;
    };

    while (std::getline(input, line)) {
        ++line_number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }

        int indent = 0;
        while (indent < static_cast<int>(line.size()) &&
               line[static_cast<std::size_t>(indent)] == ' ') {
            ++indent;
        }
        if (indent < static_cast<int>(line.size()) &&
            line[static_cast<std::size_t>(indent)] == '\t') {
            return fail("tabs are not allowed for indentation");
        }

        std::string content = trim(strip_comment(
            line.substr(static_cast<std::size_t>(indent))));
        if (content.empty()) {
            continue;
        }

        if (content.front() == '-') {
            if (stack.empty()) {
                return fail("list item without a parent key");
            }
            if (indent <= stack.back().indent) {
                return fail("list item must be indented under its key");
            }
            std::string item = trim(content.substr(1));
            if (item.empty()) {
                return fail("empty list item");
            }
            std::string value;
            std::string detail;
            if (!unquote(item, value, detail)) {
                return fail(detail);
            }
            doc.sequences[join_path("")].items.emplace_back(value, line_number);
            continue;
        }

        // Parse `key: value`, where the colon is not inside quotes.
        bool single = false;
        bool double_quote = false;
        std::size_t colon = std::string::npos;
        for (std::size_t i = 0; i < content.size(); ++i) {
            const char c = content[i];
            if (c == '\'' && !double_quote) {
                single = !single;
            }
            else if (c == '"' && !single) {
                double_quote = !double_quote;
            }
            else if (c == ':' && !single && !double_quote) {
                colon = i;
                break;
            }
        }
        if (colon == std::string::npos) {
            return fail("expected 'key: value'");
        }

        const std::string key = trim(content.substr(0, colon));
        if (key.empty()) {
            return fail("empty key");
        }
        for (char c : key) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) ||
                  c == '_' || c == '-' || c == '.')) {
                return fail("invalid character in key '" + key + "'");
            }
        }

        while (!stack.empty() && stack.back().indent >= indent) {
            stack.pop_back();
        }
        if (stack.empty() && indent != 0) {
            return fail("unexpected indentation");
        }
        if (!stack.empty() && indent <= stack.back().indent) {
            return fail("invalid indentation");
        }

        const std::string full = join_path(key);
        const std::string raw_value = trim(content.substr(colon + 1));

        if (raw_value.empty()) {
            if (doc.sections.count(full) != 0) {
                return fail("duplicate section '" + full + "'");
            }
            doc.sections.insert(full);
            stack.push_back({indent, key});
            continue;
        }

        std::string value;
        std::string detail;
        if (!unquote(raw_value, value, detail)) {
            return fail(detail);
        }

        if (doc.scalars.count(full) != 0 || doc.sections.count(full) != 0 ||
            doc.sequences.count(full) != 0) {
            return fail("duplicate key '" + full + "'");
        }
        doc.scalars[full] = Scalar{value, line_number};
    }

    // A list parent is stored in `sequences`; it must not also be reported as
    // an object section by the unknown-key check.
    for (const auto& entry : doc.sequences) {
        doc.sections.erase(entry.first);
    }

    return true;
}

bool parse_int(const std::string& text, long long& out) {
    if (text.empty()) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') {
        return false;
    }
    out = value;
    return true;
}

bool parse_unsigned(const std::string& text, unsigned long long& out) {
    if (text.empty() || text.front() == '-') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') {
        return false;
    }
    out = value;
    return true;
}

bool parse_double(const std::string& text, double& out) {
    if (text.empty()) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (errno == ERANGE || end == text.c_str() || *end != '\0' ||
        !std::isfinite(value)) {
        return false;
    }
    out = value;
    return true;
}

bool parse_bool(const std::string& text, bool& out) {
    std::string value;
    value.reserve(text.size());
    for (char c : text) {
        value.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }
    if (value == "true" || value == "yes" || value == "on" || value == "1") {
        out = true;
        return true;
    }
    if (value == "false" || value == "no" || value == "off" || value == "0") {
        out = false;
        return true;
    }
    return false;
}

// Reads a typed value from the document. On failure it records a precise
// message and flips `ok` to false; callers can keep reading because the
// remaining errors do not matter once one is reported.
class Reader {
public:
    Reader(const Document& doc, const std::string& path)
        : doc_(doc), path_(path) {}

    bool ok() const { return ok_; }
    std::string error() const { return error_; }

    std::string string_value(const std::string& key,
                             const std::string& fallback) {
        const Scalar* scalar = doc_.scalar(key);
        if (scalar == nullptr) {
            return fallback;
        }
        if (doc_.sequence(key) != nullptr || doc_.sections.count(key) != 0) {
            fail(key, scalar->line, "expected a scalar value");
            return fallback;
        }
        return scalar->value;
    }

    long long int_value(const std::string& key,
                        long long fallback,
                        long long minimum,
                        long long maximum) {
        const Scalar* scalar = doc_.scalar(key);
        if (scalar == nullptr) {
            return fallback;
        }
        long long value = 0;
        if (!parse_int(scalar->value, value)) {
            fail(key, scalar->line, "expected an integer");
            return fallback;
        }
        if (value < minimum || value > maximum) {
            fail(key, scalar->line,
                 "value out of range [" + std::to_string(minimum) + ", " +
                 std::to_string(maximum) + "]");
            return fallback;
        }
        return value;
    }

    double double_value(const std::string& key,
                        double fallback,
                        double minimum,
                        double maximum) {
        const Scalar* scalar = doc_.scalar(key);
        if (scalar == nullptr) {
            return fallback;
        }
        double value = 0.0;
        if (!parse_double(scalar->value, value)) {
            fail(key, scalar->line, "expected a number");
            return fallback;
        }
        if (value < minimum || value > maximum) {
            fail(key, scalar->line,
                 "value out of range [" + std::to_string(minimum) + ", " +
                 std::to_string(maximum) + "]");
            return fallback;
        }
        return value;
    }

    bool bool_value(const std::string& key, bool fallback) {
        const Scalar* scalar = doc_.scalar(key);
        if (scalar == nullptr) {
            return fallback;
        }
        bool value = false;
        if (!parse_bool(scalar->value, value)) {
            fail(key, scalar->line, "expected true or false");
            return fallback;
        }
        return value;
    }

    std::vector<std::string> list_value(const std::string& key,
                                        std::vector<std::string> fallback) {
        const Sequence* sequence = doc_.sequence(key);
        if (sequence == nullptr) {
            return fallback;
        }
        std::vector<std::string> out;
        out.reserve(sequence->items.size());
        for (const auto& item : sequence->items) {
            out.push_back(item.first);
        }
        if (out.empty()) {
            fail(key, 0, "list must not be empty");
        }
        return out;
    }

    std::vector<uid_t> uid_list_value(const std::string& key,
                                      std::vector<uid_t> fallback) {
        const Sequence* sequence = doc_.sequence(key);
        if (sequence == nullptr) {
            return fallback;
        }
        std::vector<uid_t> out;
        for (const auto& item : sequence->items) {
            unsigned long long value = 0;
            if (!parse_unsigned(item.first, value)) {
                fail(key, item.second, "expected a numeric uid");
                continue;
            }
            out.push_back(static_cast<uid_t>(value));
        }
        return out;
    }

    void fail(const std::string& key, int line, const std::string& detail) {
        if (!ok_) {
            return;
        }
        ok_ = false;
        error_ = path_ + (line > 0 ? ":" + std::to_string(line) : "") +
                 ": " + key + ": " + detail;
    }

private:
    const Document& doc_;
    std::string path_;
    bool ok_{true};
    std::string error_;
};

bool file_readable(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), R_OK) == 0;
}

bool valid_log_level(const std::string& level) {
    return level == "error" || level == "warn" || level == "info" ||
           level == "debug";
}

std::string env_value(const char* name) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? std::string(value) : std::string{};
}

bool env_int(const char* name, long long& out, std::string& error) {
    const std::string value = env_value(name);
    if (value.empty()) {
        return true;
    }
    if (!parse_int(value, out)) {
        error = std::string("invalid integer in ") + name + ": '" + value + "'";
        return false;
    }
    return true;
}

bool env_bool(const char* name, bool& out, std::string& error) {
    const std::string value = env_value(name);
    if (value.empty()) {
        return true;
    }
    if (!parse_bool(value, out)) {
        error = std::string("invalid boolean in ") + name + ": '" + value + "'";
        return false;
    }
    return true;
}

void append_list(std::string& out, const std::vector<std::string>& values) {
    out += "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += values[i];
    }
    out += "]";
}

} // namespace

// ---------------------------------------------------------------------------
// Public configuration API
// ---------------------------------------------------------------------------

Config Config::defaults() {
    Config config;
    // Developer defaults preserve the historical behaviour: all three
    // transports are candidates when no configuration is supplied.
    config.mqtt.enabled = true;
    config.http.enabled = true;
    config.tcp.enabled = true;
    return config;
}

std::vector<std::string> parse_protocol_list(const std::string& value) {
    std::vector<std::string> protocols;
    std::string current;
    for (char c : value) {
        if (c == ',' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (!current.empty()) {
                protocols.push_back(current);
                current.clear();
            }
        }
        else {
            current.push_back(c);
        }
    }
    if (!current.empty()) {
        protocols.push_back(current);
    }
    return protocols;
}

bool Config::load_file(const std::string& path, Config& out, std::string& error) {
    std::ifstream input(path);
    if (!input) {
        error = "cannot open configuration file: " + path;
        return false;
    }

    Document doc;
    if (!parse_document(path, input, doc, error)) {
        return false;
    }

    Reader reader(doc, path);
    Config config = out;

    // socket
    config.socket.path = reader.string_value("socket.path", config.socket.path);
    {
        const Scalar* mode = doc.scalar("socket.mode");
        if (mode != nullptr) {
            errno = 0;
            char* end = nullptr;
            const long value = std::strtol(mode->value.c_str(), &end, 8);
            if (errno == ERANGE || end == mode->value.c_str() || *end != '\0' ||
                value < 0 || value > 0777) {
                reader.fail("socket.mode", mode->line,
                            "expected an octal mode such as 0660");
            }
            else {
                config.socket.mode = static_cast<int>(value);
            }
        }
    }
    config.socket.max_clients = static_cast<int>(reader.int_value(
        "socket.max_clients", config.socket.max_clients, 1, 100000));
    config.socket.idle_timeout_ms = static_cast<int>(reader.int_value(
        "socket.idle_timeout_ms", config.socket.idle_timeout_ms, 100, 86400000));
    config.socket.max_line_bytes = static_cast<std::size_t>(reader.int_value(
        "socket.max_line_bytes",
        static_cast<long long>(config.socket.max_line_bytes),
        1024, 64LL * 1024 * 1024));
    config.socket.max_output_bytes = static_cast<std::size_t>(reader.int_value(
        "socket.max_output_bytes",
        static_cast<long long>(config.socket.max_output_bytes),
        1024, 64LL * 1024 * 1024));
    config.socket.backlog = static_cast<int>(reader.int_value(
        "socket.backlog", config.socket.backlog, 1, 65535));
    config.socket.allowed_uids = reader.uid_list_value(
        "socket.allowed_uids", config.socket.allowed_uids);

    // storage
    config.storage.path = reader.string_value("storage.path", config.storage.path);
    config.storage.retention_success_seconds = reader.int_value(
        "storage.retention_success_seconds",
        config.storage.retention_success_seconds, 0, 100LL * 365 * 24 * 3600);
    config.storage.retention_failed_seconds = reader.int_value(
        "storage.retention_failed_seconds",
        config.storage.retention_failed_seconds, 0, 100LL * 365 * 24 * 3600);
    config.storage.prune_interval_seconds = reader.int_value(
        "storage.prune_interval_seconds",
        config.storage.prune_interval_seconds, 1, 365LL * 24 * 3600);
    config.storage.vacuum_on_prune = reader.bool_value(
        "storage.vacuum_on_prune", config.storage.vacuum_on_prune);

    // retry
    config.retry.max_attempts = static_cast<int>(reader.int_value(
        "retry.max_attempts", config.retry.max_attempts, 1, 1000000));
    config.retry.initial_backoff_ms = static_cast<int>(reader.int_value(
        "retry.initial_backoff_ms", config.retry.initial_backoff_ms,
        1, 86400000));
    config.retry.max_backoff_ms = static_cast<int>(reader.int_value(
        "retry.max_backoff_ms", config.retry.max_backoff_ms,
        1, 86400000));
    config.retry.jitter = reader.double_value(
        "retry.jitter", config.retry.jitter, 0.0, 1.0);

    // transports
    config.mqtt.enabled = reader.bool_value("mqtt.enabled", config.mqtt.enabled);
    config.mqtt.host = reader.string_value("mqtt.host", config.mqtt.host);
    config.mqtt.port = static_cast<int>(reader.int_value(
        "mqtt.port", config.mqtt.port, 1, 65535));
    config.mqtt.topic = reader.string_value("mqtt.topic", config.mqtt.topic);
    config.mqtt.client_id = reader.string_value(
        "mqtt.client_id", config.mqtt.client_id);
    config.mqtt.username = reader.string_value(
        "mqtt.username", config.mqtt.username);
    config.mqtt.password = reader.string_value(
        "mqtt.password", config.mqtt.password);
    config.mqtt.keep_alive_seconds = static_cast<int>(reader.int_value(
        "mqtt.keep_alive_seconds", config.mqtt.keep_alive_seconds, 1, 65535));
    config.mqtt.timeout_seconds = static_cast<int>(reader.int_value(
        "mqtt.timeout_seconds", config.mqtt.timeout_seconds, 1, 3600));
    config.mqtt.tls.enabled = reader.bool_value(
        "mqtt.tls.enabled", config.mqtt.tls.enabled);
    config.mqtt.tls.ca_file = reader.string_value(
        "mqtt.tls.ca_file", config.mqtt.tls.ca_file);
    config.mqtt.tls.cert_file = reader.string_value(
        "mqtt.tls.cert_file", config.mqtt.tls.cert_file);
    config.mqtt.tls.key_file = reader.string_value(
        "mqtt.tls.key_file", config.mqtt.tls.key_file);
    config.mqtt.tls.verify_hostname = reader.bool_value(
        "mqtt.tls.verify_hostname", config.mqtt.tls.verify_hostname);

    config.http.enabled = reader.bool_value("http.enabled", config.http.enabled);
    config.http.host = reader.string_value("http.host", config.http.host);
    config.http.port = static_cast<int>(reader.int_value(
        "http.port", config.http.port, 1, 65535));
    config.http.endpoint = reader.string_value(
        "http.endpoint", config.http.endpoint);
    config.http.timeout_seconds = static_cast<int>(reader.int_value(
        "http.timeout_seconds", config.http.timeout_seconds, 1, 3600));
    config.http.username = reader.string_value(
        "http.username", config.http.username);
    config.http.password = reader.string_value(
        "http.password", config.http.password);
    config.http.tls.enabled = reader.bool_value(
        "http.tls.enabled", config.http.tls.enabled);
    config.http.tls.ca_file = reader.string_value(
        "http.tls.ca_file", config.http.tls.ca_file);
    config.http.tls.cert_file = reader.string_value(
        "http.tls.cert_file", config.http.tls.cert_file);
    config.http.tls.key_file = reader.string_value(
        "http.tls.key_file", config.http.tls.key_file);
    config.http.tls.verify_hostname = reader.bool_value(
        "http.tls.verify_hostname", config.http.tls.verify_hostname);

    config.tcp.enabled = reader.bool_value("tcp.enabled", config.tcp.enabled);
    config.tcp.host = reader.string_value("tcp.host", config.tcp.host);
    config.tcp.port = static_cast<int>(reader.int_value(
        "tcp.port", config.tcp.port, 1, 65535));
    config.tcp.timeout_seconds = static_cast<int>(reader.int_value(
        "tcp.timeout_seconds", config.tcp.timeout_seconds, 1, 3600));

    // log
    config.log.level = reader.string_value("log.level", config.log.level);
    config.log.output = reader.string_value("log.output", config.log.output);

    // Transport order (`transports:`; `protocols:` is an accepted alias).
    config.protocols = reader.list_value("transports", config.protocols);
    if (doc.sequence("transports") == nullptr) {
        config.protocols = reader.list_value("protocols", config.protocols);
    }

    if (!reader.ok()) {
        error = reader.error();
        return false;
    }

    // Reject unknown keys so a typo cannot silently change behaviour.
    static const std::set<std::string> known_scalars = {
        "socket.path", "socket.mode", "socket.max_clients",
        "socket.idle_timeout_ms", "socket.max_line_bytes",
        "socket.max_output_bytes", "socket.backlog",
        "storage.path", "storage.retention_success_seconds",
        "storage.retention_failed_seconds",
        "storage.prune_interval_seconds", "storage.vacuum_on_prune",
        "retry.max_attempts", "retry.initial_backoff_ms",
        "retry.max_backoff_ms", "retry.jitter",
        "mqtt.enabled", "mqtt.host", "mqtt.port", "mqtt.topic",
        "mqtt.client_id", "mqtt.username", "mqtt.password",
        "mqtt.keep_alive_seconds", "mqtt.timeout_seconds",
        "mqtt.tls.enabled", "mqtt.tls.ca_file", "mqtt.tls.cert_file",
        "mqtt.tls.key_file", "mqtt.tls.verify_hostname",
        "http.enabled", "http.host", "http.port", "http.endpoint",
        "http.timeout_seconds", "http.username", "http.password",
        "http.tls.enabled", "http.tls.ca_file", "http.tls.cert_file",
        "http.tls.key_file", "http.tls.verify_hostname",
        "tcp.enabled", "tcp.host", "tcp.port", "tcp.timeout_seconds",
        "log.level", "log.output"
    };
    static const std::set<std::string> known_sections = {
        "socket", "storage", "retry", "mqtt", "mqtt.tls", "http",
        "http.tls", "tcp", "log"
    };
    static const std::set<std::string> known_sequences = {
        "socket.allowed_uids", "transports", "protocols"
    };

    for (const auto& entry : doc.scalars) {
        if (known_scalars.count(entry.first) == 0) {
            error = path + ":" + std::to_string(entry.second.line) +
                    ": unknown key '" + entry.first + "'";
            return false;
        }
    }
    for (const auto& entry : doc.sections) {
        if (known_sections.count(entry) == 0) {
            error = path + ": unknown section '" + entry + "'";
            return false;
        }
    }
    for (const auto& entry : doc.sequences) {
        if (known_sequences.count(entry.first) == 0) {
            error = path + ": unknown list '" + entry.first + "'";
            return false;
        }
    }

    out = config;
    return true;
}

bool Config::apply_environment(std::string& error) {
    const std::string socket = env_value("DTN_EDGE_SOCKET");
    if (!socket.empty()) {
        this->socket.path = socket;
    }
    const std::string socket_mode = env_value("DTN_EDGE_SOCKET_MODE");
    if (!socket_mode.empty()) {
        errno = 0;
        char* end = nullptr;
        const long value = std::strtol(socket_mode.c_str(), &end, 8);
        if (errno == ERANGE || end == socket_mode.c_str() || *end != '\0' ||
            value < 0 || value > 0777) {
            error = "invalid octal mode in DTN_EDGE_SOCKET_MODE: '" +
                    socket_mode + "'";
            return false;
        }
        this->socket.mode = static_cast<int>(value);
    }

    long long number = 0;
    if (!env_int("DTN_EDGE_MAX_CLIENTS", number, error)) return false;
    if (!env_value("DTN_EDGE_MAX_CLIENTS").empty()) {
        this->socket.max_clients = static_cast<int>(number);
    }
    if (!env_int("DTN_EDGE_IDLE_TIMEOUT_MS", number, error)) return false;
    if (!env_value("DTN_EDGE_IDLE_TIMEOUT_MS").empty()) {
        this->socket.idle_timeout_ms = static_cast<int>(number);
    }
    if (!env_int("DTN_EDGE_MAX_LINE_BYTES", number, error)) return false;
    if (!env_value("DTN_EDGE_MAX_LINE_BYTES").empty()) {
        this->socket.max_line_bytes = static_cast<std::size_t>(number);
    }

    const std::string db = env_value("DTN_EDGE_DB_PATH");
    if (!db.empty()) {
        this->storage.path = db;
    }
    if (!env_int("DTN_EDGE_RETENTION_SUCCESS_SECONDS", number, error)) return false;
    if (!env_value("DTN_EDGE_RETENTION_SUCCESS_SECONDS").empty()) {
        this->storage.retention_success_seconds = number;
    }
    if (!env_int("DTN_EDGE_RETENTION_FAILED_SECONDS", number, error)) return false;
    if (!env_value("DTN_EDGE_RETENTION_FAILED_SECONDS").empty()) {
        this->storage.retention_failed_seconds = number;
    }
    if (!env_int("DTN_EDGE_PRUNE_INTERVAL_SECONDS", number, error)) return false;
    if (!env_value("DTN_EDGE_PRUNE_INTERVAL_SECONDS").empty()) {
        this->storage.prune_interval_seconds = number;
    }
    if (!env_bool("DTN_EDGE_VACUUM_ON_PRUNE",
                  this->storage.vacuum_on_prune, error)) {
        return false;
    }

    // Retry policy. DTN_EDGE_MAX_RETRIES and DTN_EDGE_BACKOFF_MS are the
    // historical names; the others are additive.
    if (!env_int("DTN_EDGE_MAX_RETRIES", number, error)) return false;
    if (!env_value("DTN_EDGE_MAX_RETRIES").empty()) {
        this->retry.max_attempts = static_cast<int>(number);
    }
    if (!env_int("DTN_EDGE_BACKOFF_MS", number, error)) return false;
    if (!env_value("DTN_EDGE_BACKOFF_MS").empty()) {
        this->retry.initial_backoff_ms = static_cast<int>(number);
    }
    if (!env_int("DTN_EDGE_MAX_BACKOFF_MS", number, error)) return false;
    if (!env_value("DTN_EDGE_MAX_BACKOFF_MS").empty()) {
        this->retry.max_backoff_ms = static_cast<int>(number);
    }
    {
        const std::string jitter = env_value("DTN_EDGE_RETRY_JITTER");
        if (!jitter.empty()) {
            double value = 0.0;
            if (!parse_double(jitter, value) || value < 0.0 || value > 1.0) {
                error = "invalid DTN_EDGE_RETRY_JITTER: '" + jitter + "'";
                return false;
            }
            this->retry.jitter = value;
        }
    }

    auto apply_transport = [&](const char* name, bool& enabled) {
        bool value = enabled;
        if (!env_bool(name, value, error)) {
            return false;
        }
        enabled = value;
        return true;
    };
    if (!apply_transport("DTN_EDGE_MQTT_ENABLED", this->mqtt.enabled)) return false;
    if (!apply_transport("DTN_EDGE_HTTP_ENABLED", this->http.enabled)) return false;
    if (!apply_transport("DTN_EDGE_TCP_ENABLED", this->tcp.enabled)) return false;

    const std::string mqtt_host = env_value("DTN_EDGE_MQTT_HOST");
    if (!mqtt_host.empty()) this->mqtt.host = mqtt_host;
    if (!env_int("DTN_EDGE_MQTT_PORT", number, error)) return false;
    if (!env_value("DTN_EDGE_MQTT_PORT").empty()) {
        this->mqtt.port = static_cast<int>(number);
    }
    const std::string mqtt_topic = env_value("DTN_EDGE_MQTT_TOPIC");
    if (!mqtt_topic.empty()) this->mqtt.topic = mqtt_topic;
    const std::string mqtt_client = env_value("DTN_EDGE_MQTT_CLIENT_ID");
    if (!mqtt_client.empty()) this->mqtt.client_id = mqtt_client;
    const std::string mqtt_user = env_value("DTN_EDGE_MQTT_USERNAME");
    if (!mqtt_user.empty()) this->mqtt.username = mqtt_user;
    const std::string mqtt_password = env_value("DTN_EDGE_MQTT_PASSWORD");
    if (!mqtt_password.empty()) this->mqtt.password = mqtt_password;
    if (!env_int("DTN_EDGE_MQTT_TIMEOUT", number, error)) return false;
    if (!env_value("DTN_EDGE_MQTT_TIMEOUT").empty()) {
        this->mqtt.timeout_seconds = static_cast<int>(number);
    }
    if (!apply_transport("DTN_EDGE_MQTT_TLS", this->mqtt.tls.enabled)) return false;
    const std::string mqtt_ca = env_value("DTN_EDGE_MQTT_CA_FILE");
    if (!mqtt_ca.empty()) this->mqtt.tls.ca_file = mqtt_ca;
    const std::string mqtt_cert = env_value("DTN_EDGE_MQTT_CERT_FILE");
    if (!mqtt_cert.empty()) this->mqtt.tls.cert_file = mqtt_cert;
    const std::string mqtt_key = env_value("DTN_EDGE_MQTT_KEY_FILE");
    if (!mqtt_key.empty()) this->mqtt.tls.key_file = mqtt_key;

    const std::string http_host = env_value("DTN_EDGE_HTTP_HOST");
    if (!http_host.empty()) this->http.host = http_host;
    if (!env_int("DTN_EDGE_HTTP_PORT", number, error)) return false;
    if (!env_value("DTN_EDGE_HTTP_PORT").empty()) {
        this->http.port = static_cast<int>(number);
    }
    const std::string http_endpoint = env_value("DTN_EDGE_HTTP_ENDPOINT");
    if (!http_endpoint.empty()) this->http.endpoint = http_endpoint;
    if (!env_int("DTN_EDGE_HTTP_TIMEOUT", number, error)) return false;
    if (!env_value("DTN_EDGE_HTTP_TIMEOUT").empty()) {
        this->http.timeout_seconds = static_cast<int>(number);
    }
    const std::string http_user = env_value("DTN_EDGE_HTTP_USERNAME");
    if (!http_user.empty()) this->http.username = http_user;
    const std::string http_password = env_value("DTN_EDGE_HTTP_PASSWORD");
    if (!http_password.empty()) this->http.password = http_password;
    if (!apply_transport("DTN_EDGE_HTTP_TLS", this->http.tls.enabled)) return false;
    const std::string http_ca = env_value("DTN_EDGE_HTTP_CA_FILE");
    if (!http_ca.empty()) this->http.tls.ca_file = http_ca;
    const std::string http_cert = env_value("DTN_EDGE_HTTP_CERT_FILE");
    if (!http_cert.empty()) this->http.tls.cert_file = http_cert;
    const std::string http_key = env_value("DTN_EDGE_HTTP_KEY_FILE");
    if (!http_key.empty()) this->http.tls.key_file = http_key;

    const std::string tcp_host = env_value("DTN_EDGE_TCP_HOST");
    if (!tcp_host.empty()) this->tcp.host = tcp_host;
    if (!env_int("DTN_EDGE_TCP_PORT", number, error)) return false;
    if (!env_value("DTN_EDGE_TCP_PORT").empty()) {
        this->tcp.port = static_cast<int>(number);
    }
    if (!env_int("DTN_EDGE_TCP_TIMEOUT", number, error)) return false;
    if (!env_value("DTN_EDGE_TCP_TIMEOUT").empty()) {
        this->tcp.timeout_seconds = static_cast<int>(number);
    }

    const std::string log_level = env_value("DTN_EDGE_LOG_LEVEL");
    if (!log_level.empty()) this->log.level = log_level;
    const std::string log_output = env_value("DTN_EDGE_LOG_OUTPUT");
    if (!log_output.empty()) this->log.output = log_output;

    // Historical protocol override: it defines both the order and the set of
    // enabled transports.
    const std::string protocols = env_value("DTN_EDGE_PROTOCOLS");
    if (!protocols.empty()) {
        this->protocols = parse_protocol_list(protocols);
        this->mqtt.enabled = false;
        this->http.enabled = false;
        this->tcp.enabled = false;
        for (const std::string& protocol : this->protocols) {
            if (protocol == "mqtt") this->mqtt.enabled = true;
            if (protocol == "http") this->http.enabled = true;
            if (protocol == "tcp") this->tcp.enabled = true;
        }
    }

    return true;
}

bool Config::validate(std::string& error) const {
    auto fail = [&](const std::string& detail) {
        error = detail;
        return false;
    };

    if (socket.path.empty()) {
        return fail("socket.path must not be empty");
    }
    if (socket.path.size() >= 100) {
        return fail("socket.path is too long for an AF_UNIX address");
    }
    if (socket.mode < 0 || socket.mode > 0777) {
        return fail("socket.mode must be an octal value between 0 and 0777");
    }
    if (socket.max_clients < 1) {
        return fail("socket.max_clients must be at least 1");
    }
    if (socket.idle_timeout_ms < 100) {
        return fail("socket.idle_timeout_ms must be at least 100");
    }
    if (socket.max_line_bytes < 1024) {
        return fail("socket.max_line_bytes must be at least 1024");
    }
    if (socket.max_output_bytes < 1024) {
        return fail("socket.max_output_bytes must be at least 1024");
    }
    if (socket.backlog < 1) {
        return fail("socket.backlog must be at least 1");
    }

    if (storage.path.empty()) {
        return fail("storage.path must not be empty");
    }
    if (storage.retention_success_seconds < 0 ||
        storage.retention_failed_seconds < 0) {
        return fail("retention ages must be zero or positive");
    }
    if ((storage.retention_success_seconds > 0 ||
         storage.retention_failed_seconds > 0) &&
        storage.prune_interval_seconds < 1) {
        return fail("storage.prune_interval_seconds must be at least 1");
    }

    if (retry.max_attempts < 1) {
        return fail("retry.max_attempts must be at least 1");
    }
    if (retry.initial_backoff_ms < 1 || retry.max_backoff_ms < 1) {
        return fail("retry backoff values must be positive");
    }
    if (retry.initial_backoff_ms > retry.max_backoff_ms) {
        return fail("retry.initial_backoff_ms must not exceed retry.max_backoff_ms");
    }
    if (retry.jitter < 0.0 || retry.jitter > 1.0) {
        return fail("retry.jitter must be between 0.0 and 1.0");
    }

    if (protocols.empty()) {
        return fail("at least one transport must be configured");
    }
    std::set<std::string> seen;
    bool any_enabled = false;
    for (const std::string& protocol : protocols) {
        if (protocol != "mqtt" && protocol != "http" && protocol != "tcp") {
            return fail("unknown transport '" + protocol + "'");
        }
        if (!seen.insert(protocol).second) {
            return fail("duplicate transport '" + protocol + "'");
        }
        const bool enabled =
            (protocol == "mqtt" && mqtt.enabled) ||
            (protocol == "http" && http.enabled) ||
            (protocol == "tcp" && tcp.enabled);
        any_enabled = any_enabled || enabled;
    }
    if (!any_enabled) {
        return fail("no enabled transport in the configured transport list");
    }

    if (mqtt.enabled) {
        if (mqtt.host.empty()) return fail("mqtt.host must not be empty");
        if (mqtt.port < 1 || mqtt.port > 65535) {
            return fail("mqtt.port must be between 1 and 65535");
        }
        if (mqtt.topic.empty()) return fail("mqtt.topic must not be empty");
        if (mqtt.topic.find_first_of("+#") != std::string::npos) {
            return fail("mqtt.topic must not contain wildcards");
        }
        if (mqtt.keep_alive_seconds < 1) {
            return fail("mqtt.keep_alive_seconds must be positive");
        }
        if (mqtt.timeout_seconds < 1) {
            return fail("mqtt.timeout_seconds must be positive");
        }
        if (!mqtt.password.empty() && mqtt.username.empty()) {
            return fail("mqtt.password requires mqtt.username");
        }
        if (mqtt.tls.enabled) {
            if (!mqtt.tls.ca_file.empty() && !file_readable(mqtt.tls.ca_file)) {
                return fail("mqtt.tls.ca_file is not readable: " + mqtt.tls.ca_file);
            }
            if (mqtt.tls.cert_file.empty() != mqtt.tls.key_file.empty()) {
                return fail("mqtt.tls.cert_file and mqtt.tls.key_file must be set together");
            }
            if (!mqtt.tls.cert_file.empty() &&
                (!file_readable(mqtt.tls.cert_file) ||
                 !file_readable(mqtt.tls.key_file))) {
                return fail("mqtt TLS client certificate or key is not readable");
            }
        }
    }

    if (http.enabled) {
        if (http.host.empty()) return fail("http.host must not be empty");
        if (http.port < 1 || http.port > 65535) {
            return fail("http.port must be between 1 and 65535");
        }
        if (http.endpoint.empty() || http.endpoint.front() != '/') {
            return fail("http.endpoint must start with '/'");
        }
        if (http.timeout_seconds < 1) {
            return fail("http.timeout_seconds must be positive");
        }
        if (http.tls.enabled) {
            if (!http.tls.ca_file.empty() && !file_readable(http.tls.ca_file)) {
                return fail("http.tls.ca_file is not readable: " + http.tls.ca_file);
            }
            if (http.tls.cert_file.empty() != http.tls.key_file.empty()) {
                return fail("http.tls.cert_file and http.tls.key_file must be set together");
            }
            if (!http.tls.cert_file.empty() &&
                (!file_readable(http.tls.cert_file) ||
                 !file_readable(http.tls.key_file))) {
                return fail("http TLS client certificate or key is not readable");
            }
        }
    }

    if (tcp.enabled) {
        if (tcp.host.empty()) return fail("tcp.host must not be empty");
        if (tcp.port < 1 || tcp.port > 65535) {
            return fail("tcp.port must be between 1 and 65535");
        }
        if (tcp.timeout_seconds < 1) {
            return fail("tcp.timeout_seconds must be positive");
        }
    }

    if (!valid_log_level(log.level)) {
        return fail("log.level must be one of: error, warn, info, debug");
    }
    if (log.output.empty()) {
        return fail("log.output must not be empty");
    }

    return true;
}

std::string Config::redacted_summary() const {
    std::ostringstream out;
    out << "socket=" << socket.path
        << " mode=0" << std::oct << socket.mode << std::dec
        << " max_clients=" << socket.max_clients
        << " idle_timeout_ms=" << socket.idle_timeout_ms;
    if (!socket.allowed_uids.empty()) {
        out << " allowed_uids=[";
        for (std::size_t i = 0; i < socket.allowed_uids.size(); ++i) {
            if (i > 0) out << ", ";
            out << socket.allowed_uids[i];
        }
        out << "]";
    }

    out << " storage=" << storage.path
        << " retention_success=" << storage.retention_success_seconds
        << "s retention_failed=" << storage.retention_failed_seconds << "s";

    out << " retry(max_attempts=" << retry.max_attempts
        << ", initial=" << retry.initial_backoff_ms
        << "ms, max=" << retry.max_backoff_ms
        << "ms, jitter=" << retry.jitter << ")";

    out << " transports=";
    {
        std::string joined;
        append_list(joined, protocols);
        out << joined;
    }

    out << " mqtt=" << (mqtt.enabled ? "on" : "off")
        << "(" << mqtt.host << ":" << mqtt.port
        << " tls=" << (mqtt.tls.enabled ? "on" : "off")
        << " auth=" << (mqtt.username.empty() ? "none" : "set") << ")";
    out << " http=" << (http.enabled ? "on" : "off")
        << "(" << http.host << ":" << http.port << http.endpoint
        << " tls=" << (http.tls.enabled ? "on" : "off")
        << " auth=" << (http.username.empty() ? "none" : "set") << ")";
    out << " tcp=" << (tcp.enabled ? "on" : "off")
        << "(" << tcp.host << ":" << tcp.port << ")";
    out << " log=" << log.level << "/" << log.output;

    return out.str();
}

} // namespace dtn

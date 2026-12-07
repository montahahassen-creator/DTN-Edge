#include "dtn_edge/config.hpp"
#include "dtn_edge/data_acquisition.hpp"
#include "dtn_edge/http_manager.hpp"
#include "dtn_edge/log.hpp"
#include "dtn_edge/message_manager.hpp"
#include "dtn_edge/mqtt_manager.hpp"
#include "dtn_edge/network_manager.hpp"
#include "dtn_edge/storage.hpp"
#include "dtn_edge/transport.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// Mis a 1 par le gestionnaire de signal (async-signal-safe).
volatile std::sig_atomic_t g_stop = 0;

extern "C" void on_signal(int) {
    g_stop = 1;
}

bool should_stop() {
    return g_stop != 0;
}

constexpr std::size_t kMaxPayloadSize = 1024 * 1024;

// Attente interruptible : reactif a SIGINT/SIGTERM.
void sleep_interruptible(std::chrono::milliseconds duration)
{
    const auto deadline = std::chrono::steady_clock::now() + duration;

    while (!should_stop() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// ---------------------------------------------------------------------------
// Pert petits utilitaires JSON (protocole v2), sans dependance externe.
// ---------------------------------------------------------------------------

bool parse_json_string(const std::string& text, std::size_t& pos, std::string& out)
{
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    ++pos;
    out.clear();

    while (pos < text.size()) {
        const unsigned char c = static_cast<unsigned char>(text[pos++]);

        if (c == '"') {
            return true;
        }

        if (c != '\\') {
            out.push_back(static_cast<char>(c));
            continue;
        }

        if (pos >= text.size()) {
            return false;
        }

        const char escape = text[pos++];
        switch (escape) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > text.size()) {
                    return false;
                }
                unsigned int code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = text[pos++];
                    code <<= 4;
                    if (h >= '0' && h <= '9') {
                        code |= static_cast<unsigned int>(h - '0');
                    }
                    else if (h >= 'a' && h <= 'f') {
                        code |= static_cast<unsigned int>(h - 'a' + 10);
                    }
                    else if (h >= 'A' && h <= 'F') {
                        code |= static_cast<unsigned int>(h - 'A' + 10);
                    }
                    else {
                        return false;
                    }
                }

                if (code <= 0x7F) {
                    out.push_back(static_cast<char>(code));
                }
                else if (code <= 0x7FF) {
                    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                else {
                    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                break;
            }
            default:
                return false;
        }
    }

    return false;
}

bool json_value_position(const std::string& json,
                         const std::string& key,
                         std::size_t& pos)
{
    const std::string needle = "\"" + key + "\"";
    const std::size_t key_pos = json.find(needle);

    if (key_pos == std::string::npos) {
        return false;
    }

    const std::size_t colon = json.find(':', key_pos + needle.size());
    if (colon == std::string::npos) {
        return false;
    }

    pos = colon + 1;
    while (pos < json.size() &&
           std::isspace(static_cast<unsigned char>(json[pos]))) {
        ++pos;
    }

    return pos < json.size();
}

bool json_get_string(const std::string& json,
                     const std::string& key,
                     std::string& out)
{
    std::size_t pos = 0;
    return json_value_position(json, key, pos)
        && parse_json_string(json, pos, out);
}

bool json_get_int64(const std::string& json,
                    const std::string& key,
                    long long& out)
{
    std::size_t pos = 0;
    if (!json_value_position(json, key, pos)) {
        return false;
    }

    bool negative = false;
    if (json[pos] == '-') {
        negative = true;
        ++pos;
    }

    if (pos >= json.size() ||
        !std::isdigit(static_cast<unsigned char>(json[pos]))) {
        return false;
    }

    // Accumule sans jamais dépasser la capacité de long long : une saisie
    // hostile comme "999999999999999999999" doit être rejetée, pas provoquer
    // un dépassement signé (comportement indéfini en C++).
    const unsigned long long limit = negative
        ? static_cast<unsigned long long>(LLONG_MAX) + 1ULL
        : static_cast<unsigned long long>(LLONG_MAX);

    unsigned long long value = 0;
    while (pos < json.size() &&
           std::isdigit(static_cast<unsigned char>(json[pos]))) {
        const unsigned int digit =
            static_cast<unsigned int>(json[pos] - '0');
        if (value > (limit - digit) / 10ULL) {
            return false;
        }
        value = value * 10ULL + digit;
        ++pos;
    }

    if (negative) {
        out = (value == static_cast<unsigned long long>(LLONG_MAX) + 1ULL)
            ? LLONG_MIN
            : -static_cast<long long>(value);
    }
    else {
        out = static_cast<long long>(value);
    }
    return true;
}

bool json_get_int(const std::string& json,
                  const std::string& key,
                  int& out)
{
    long long value = 0;
    if (!json_get_int64(json, key, value)) {
        return false;
    }
    if (value < INT_MIN || value > INT_MAX) {
        return false;
    }
    out = static_cast<int>(value);
    return true;
}

bool json_get_bool(const std::string& json,
                   const std::string& key,
                   bool& out)
{
    std::size_t pos = 0;
    if (!json_value_position(json, key, pos)) {
        return false;
    }

    if (json.compare(pos, 4, "true") == 0) {
        out = true;
        return true;
    }
    if (json.compare(pos, 5, "false") == 0) {
        out = false;
        return true;
    }
    return false;
}

std::string v2_error(const std::string& code,
                     const std::string& detail = "")
{
    std::string out = "DTN/2 {\"ok\":false,\"error\":\""
                    + MessageManager::json_escape(code) + "\"";

    if (!detail.empty()) {
        out += ",\"detail\":\"" + MessageManager::json_escape(detail) + "\"";
    }

    out += "}";
    return out;
}

std::string v2_submit_ok(const Message& message, bool duplicate)
{
    return "DTN/2 {\"ok\":true,\"id\":\""
         + MessageManager::json_escape(message.id)
         + "\",\"status\":\"" + MessageManager::json_escape(message.status)
         + "\",\"duplicate\":" + (duplicate ? "true" : "false") + "}";
}

std::string v2_status_ok(const Message& message)
{
    return "DTN/2 {\"ok\":true,\"id\":\""
         + MessageManager::json_escape(message.id)
         + "\",\"status\":\"" + MessageManager::json_escape(message.status)
         + "\",\"retry_count\":" + std::to_string(message.retry_count)
         + ",\"priority\":" + std::to_string(message.priority)
         + ",\"created_at\":\"" + MessageManager::json_escape(message.created_at)
         + "\",\"next_attempt_at\":" + std::to_string(message.next_attempt_at)
         + ",\"failed_at\":" + std::to_string(message.failed_at)
         + ",\"last_error\":\"" + MessageManager::json_escape(message.last_error)
         + "\",\"retry_history\":\""
         + MessageManager::json_escape(message.retry_history) + "\"}";
}

std::string v2_ack_ok(const std::string& id, bool duplicate)
{
    return "DTN/2 {\"ok\":true,\"id\":\""
         + MessageManager::json_escape(id)
         + "\",\"status\":\"DELIVERED\",\"duplicate\":"
         + (duplicate ? "true" : "false") + "}";
}

std::string v2_prune_ok(const PruneResult& result)
{
    return "DTN/2 {\"ok\":true,\"deleted\":"
         + std::to_string(result.deleted)
         + ",\"sent\":" + std::to_string(result.sent)
         + ",\"delivered\":" + std::to_string(result.delivered)
         + ",\"failed\":" + std::to_string(result.failed)
         + ",\"vacuumed\":" + (result.vacuumed ? "true" : "false")
         + "}";
}

std::string v2_failure_list(const std::vector<Message>& failures)
{
    std::string out = "DTN/2 {\"ok\":true,\"failures\":[";
    for (std::size_t i = 0; i < failures.size(); ++i) {
        const Message& m = failures[i];
        if (i > 0) {
            out += ",";
        }
        out += "{\"id\":\"" + MessageManager::json_escape(m.id)
             + "\",\"status\":\"" + MessageManager::json_escape(m.status)
             + "\",\"retry_count\":" + std::to_string(m.retry_count)
             + ",\"priority\":" + std::to_string(m.priority)
             + ",\"created_at\":\"" + MessageManager::json_escape(m.created_at)
             + "\",\"failed_at\":" + std::to_string(m.failed_at)
             + ",\"last_error\":\"" + MessageManager::json_escape(m.last_error)
             + "\",\"retry_history\":\""
             + MessageManager::json_escape(m.retry_history) + "\"}";
    }
    out += "],\"count\":" + std::to_string(failures.size()) + "}";
    return out;
}

bool valid_message_id(const std::string& id)
{
    if (id.empty() || id.size() > 256) {
        return false;
    }

    for (char c : id) {
        if (c == '\n' || c == '\r' || c == '\0') {
            return false;
        }
    }

    return true;
}

// Per-message exponential backoff. `failed_attempts` is 1 for the first
// failed attempt, so the first delay is initial_backoff_ms. The result is
// capped at max_backoff_ms and optionally increased by up to `jitter`.
int compute_backoff_ms(const dtn::RetryConfig& retry,
                       int failed_attempts,
                       std::mt19937_64& rng)
{
    long long delay = retry.initial_backoff_ms;
    const long long cap = retry.max_backoff_ms;

    for (int attempt = 1; attempt < failed_attempts && delay < cap; ++attempt) {
        delay *= 2;
        if (delay > cap) {
            delay = cap;
        }
    }
    if (delay > cap) {
        delay = cap;
    }

    if (retry.jitter > 0.0 && delay > 0) {
        std::uniform_real_distribution<double> dist(0.0, retry.jitter);
        delay += static_cast<long long>(dist(rng) * static_cast<double>(delay));
        if (delay > cap) {
            delay = cap;
        }
    }

    if (delay < 1) {
        delay = 1;
    }
    return static_cast<int>(std::min<long long>(delay, INT_MAX));
}

std::vector<std::string> active_protocols(const dtn::Config& config)
{
    std::vector<std::string> active;
    for (const std::string& protocol : config.protocols) {
        if ((protocol == "mqtt" && config.mqtt.enabled) ||
            (protocol == "http" && config.http.enabled) ||
            (protocol == "tcp" && config.tcp.enabled)) {
            active.push_back(protocol);
        }
    }
    return active;
}

std::string json_string_array(const std::vector<std::string>& values)
{
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) {
            out += ",";
        }
        out += "\"" + MessageManager::json_escape(values[i]) + "\"";
    }
    out += "]";
    return out;
}

void usage(const char* program)
{
    std::cout
        << "Usage: " << program << " [options] [transports]\n"
        << "\n"
        << "Options:\n"
        << "  --config PATH    Load a YAML configuration file\n"
        << "  --check-config   Validate the configuration and exit\n"
        << "  --help           Show this message\n"
        << "\n"
        << "The optional positional argument is a comma-separated transport\n"
        << "order (for example \"tcp\" or \"http,mqtt\").\n"
        << "Defaults: /etc/dtn-edge/config.yaml when present, then DTN_EDGE_*\n"
        << "environment variables, then built-in development defaults.\n";
}

} // namespace

int main(int argc, char* argv[])
{
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    try
    {
        // -------------------------------------------------------------------
        // 1. Command line, configuration file, environment overrides.
        // -------------------------------------------------------------------
        std::string config_path;
        bool config_path_explicit = false;
        bool check_config = false;
        std::string positional_protocols;

        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--help" || arg == "-h") {
                usage(argv[0]);
                return 0;
            }
            if (arg == "--check-config") {
                check_config = true;
                continue;
            }
            if (arg == "--config") {
                if (i + 1 >= argc) {
                    std::cerr << "--config requires a path\n";
                    return 2;
                }
                config_path = argv[++i];
                config_path_explicit = true;
                continue;
            }
            if (arg.rfind("--config=", 0) == 0) {
                config_path = arg.substr(std::string("--config=").size());
                config_path_explicit = true;
                continue;
            }
            if (!arg.empty() && arg.front() == '-') {
                std::cerr << "Unknown option: " << arg << "\n";
                usage(argv[0]);
                return 2;
            }
            if (positional_protocols.empty()) {
                positional_protocols = arg;
            }
            else {
                std::cerr << "Unexpected argument: " << arg << "\n";
                return 2;
            }
        }

        if (config_path.empty()) {
            const char* from_env = std::getenv("DTN_EDGE_CONFIG");
            if (from_env != nullptr && *from_env != '\0') {
                config_path = from_env;
                config_path_explicit = true;
            }
        }

        const std::string default_config = "/etc/dtn-edge/config.yaml";

        dtn::Config config = dtn::Config::defaults();

        if (config_path.empty()) {
            std::ifstream probe(default_config);
            if (probe.good()) {
                config_path = default_config;
            }
        }

        if (!config_path.empty()) {
            std::string error;
            if (!dtn::Config::load_file(config_path, config, error)) {
                if (config_path_explicit || config_path == default_config) {
                    // A file discovered at the production path must be valid:
                    // silently falling back would hide an operator mistake.
                    std::cerr << "Configuration error: " << error << "\n";
                    return 2;
                }
            }
        }

        std::string error;
        if (!config.apply_environment(error)) {
            std::cerr << "Configuration error: " << error << "\n";
            return 2;
        }

        // Command-line transport order has the highest precedence.
        if (!positional_protocols.empty()) {
            config.protocols = dtn::parse_protocol_list(positional_protocols);
            config.mqtt.enabled = false;
            config.http.enabled = false;
            config.tcp.enabled = false;
            for (const std::string& protocol : config.protocols) {
                if (protocol == "mqtt") config.mqtt.enabled = true;
                if (protocol == "http") config.http.enabled = true;
                if (protocol == "tcp") config.tcp.enabled = true;
            }
        }

        if (!config.validate(error)) {
            std::cerr << "Configuration error: " << error << "\n";
            return 2;
        }

        if (!dtn::Logger::configure(config.log.level, config.log.output, error)) {
            std::cerr << "Logging error: " << error << "\n";
            return 2;
        }

        const std::vector<std::string> active = active_protocols(config);

        if (check_config) {
            std::cout << "configuration OK: " << config.redacted_summary() << "\n";
            dtn::Logger::shutdown();
            return 0;
        }

        dtn::Logger::info(
            "main",
            "configuration loaded: " + config.redacted_summary()
        );

        // -------------------------------------------------------------------
        // 2. Storage and transports.
        // -------------------------------------------------------------------
        Storage storage(config.storage.path);
        MessageManager message_manager;

        TransportManager transports;

        for (const std::string& protocol : active) {
            if (protocol == "http") {
                transports.add(std::make_shared<HttpManager>(config.http));
            }
            else if (protocol == "mqtt") {
                transports.add(std::make_shared<MqttManager>(config.mqtt));
            }
            else if (protocol == "tcp") {
                transports.add(std::make_shared<NetworkManager>(config.tcp));
            }
        }

        if (transports.empty()) {
            throw std::runtime_error("Aucun transport valide configure");
        }

        const dtn::RetryConfig& retry = config.retry;
        std::mt19937_64 rng(
            static_cast<std::uint64_t>(std::random_device{}()) ^
            static_cast<std::uint64_t>(
                std::chrono::steady_clock::now().time_since_epoch().count()
            )
        );

        // Automatic retention: keep terminal rows for the configured ages.
        const bool retention_enabled =
            config.storage.retention_success_seconds > 0 ||
            config.storage.retention_failed_seconds > 0;
        auto next_prune = std::chrono::steady_clock::now() +
            std::chrono::seconds(config.storage.prune_interval_seconds);

        // -------------------------------------------------------------------
        // 3. Acquisition server (epoll, one event loop, serialized handlers).
        // -------------------------------------------------------------------
        AcquisitionOptions acquisition_options;
        acquisition_options.max_clients = config.socket.max_clients;
        acquisition_options.idle_timeout_ms = config.socket.idle_timeout_ms;
        acquisition_options.max_line_bytes = config.socket.max_line_bytes;
        acquisition_options.max_output_bytes = config.socket.max_output_bytes;
        acquisition_options.backlog = config.socket.backlog;
        acquisition_options.socket_mode = static_cast<mode_t>(config.socket.mode);
        acquisition_options.allowed_uids = config.socket.allowed_uids;

        DataAcquisition acquisition(
            config.socket.path,

            [&](const std::string& payload) -> bool
            {
                if (payload.empty() || payload.size() >= kMaxPayloadSize) {
                    return false;
                }

                Message message = message_manager.create(payload);

                if (storage.insert(message))
                {
                    dtn::Logger::info(
                        "acquisition",
                        "message stored id=" + message.id +
                        " bytes=" + std::to_string(payload.size())
                    );
                    return true;
                }

                dtn::Logger::error("acquisition", "SQLite insert failed");
                return false;
            },

            [&](const std::string& line) -> std::string
            {
                const std::string prefix = "DTN/2 ";
                if (line.compare(0, prefix.size(), prefix) != 0) {
                    return v2_error("protocol", "missing DTN/2 prefix");
                }

                const std::string body = line.substr(prefix.size());

                std::string command;
                if (!json_get_string(body, "cmd", command) || command.empty()) {
                    return v2_error("invalid_argument", "missing cmd");
                }

                // --- submit ---
                if (command == "submit") {
                    std::string payload;
                    std::string requested_id;
                    int priority = 0;

                    if (!json_get_string(body, "payload", payload)) {
                        return v2_error("invalid_argument", "missing payload");
                    }
                    if (payload.empty() || payload.size() > kMaxPayloadSize) {
                        return v2_error("invalid_argument", "invalid payload size");
                    }

                    json_get_string(body, "id", requested_id);
                    json_get_int(body, "priority", priority);

                    if (!requested_id.empty() && !valid_message_id(requested_id)) {
                        return v2_error("invalid_argument", "invalid id");
                    }

                    Message message = message_manager.create(payload, priority);
                    if (!requested_id.empty()) {
                        message.id = requested_id;
                    }

                    const InsertOutcome outcome = storage.insert_unique(message);

                    if (outcome == InsertOutcome::Error) {
                        return v2_error("storage", "SQLite insert failed");
                    }

                    const bool duplicate = (outcome == InsertOutcome::Duplicate);

                    if (duplicate) {
                        Message existing = message;
                        if (storage.get(message.id, existing)) {
                            message = existing;
                        }
                    }
                    else {
                        dtn::Logger::info(
                            "acquisition",
                            "message stored id=" + message.id +
                            " bytes=" + std::to_string(payload.size())
                        );
                    }

                    return v2_submit_ok(message, duplicate);
                }

                // --- status ---
                if (command == "status") {
                    std::string id;
                    if (!json_get_string(body, "id", id) || id.empty()) {
                        return v2_error("invalid_argument", "missing id");
                    }

                    Message message;
                    if (!storage.get(id, message)) {
                        return v2_error("not_found", "unknown message id");
                    }

                    return v2_status_ok(message);
                }

                // --- ack (application-level, SENT -> DELIVERED) ---
                if (command == "ack") {
                    std::string id;
                    if (!json_get_string(body, "id", id) || id.empty()) {
                        return v2_error("invalid_argument", "missing id");
                    }

                    switch (storage.acknowledge(id)) {
                        case AckOutcome::Delivered:
                            return v2_ack_ok(id, false);
                        case AckOutcome::AlreadyDelivered:
                            return v2_ack_ok(id, true);
                        case AckOutcome::NotSent:
                            return v2_error(
                                "not_sent",
                                "message has no transport ACK yet"
                            );
                        case AckOutcome::NotFound:
                            return v2_error("not_found", "unknown message id");
                        case AckOutcome::Error:
                            return v2_error("storage", "SQLite update failed");
                    }

                    return v2_error("storage", "unreachable ack outcome");
                }

                // --- health ---
                if (command == "health") {
                    const StorageStats counters = storage.stats();

                    return "DTN/2 {\"ok\":true,\"storage\":"
                         + std::string(storage.healthy() ? "true" : "false")
                         + ",\"links\":" + json_string_array(active)
                         + ",\"queue\":{\"total\":" + std::to_string(counters.total)
                         + ",\"pending\":" + std::to_string(counters.pending)
                         + ",\"sent\":" + std::to_string(counters.sent)
                         + ",\"delivered\":" + std::to_string(counters.delivered)
                         + ",\"failed\":" + std::to_string(counters.failed)
                         + "}}";
                }

                // --- stats ---
                if (command == "stats") {
                    const StorageStats counters = storage.stats();

                    return "DTN/2 {\"ok\":true,\"total\":"
                         + std::to_string(counters.total)
                         + ",\"pending\":" + std::to_string(counters.pending)
                         + ",\"sent\":" + std::to_string(counters.sent)
                         + ",\"delivered\":" + std::to_string(counters.delivered)
                         + ",\"failed\":" + std::to_string(counters.failed)
                         + ",\"retries\":" + std::to_string(counters.retries)
                         + "}";
                }

                // --- prune (retention policy for terminal messages) ---
                if (command == "prune") {
                    long long success_age = 0;
                    long long failed_age = 0;
                    bool vacuum = false;

                    json_get_int64(body, "success_age", success_age);
                    json_get_int64(body, "failed_age", failed_age);
                    json_get_bool(body, "vacuum", vacuum);

                    if (success_age < 0 || failed_age < 0) {
                        return v2_error(
                            "invalid_argument",
                            "ages must be zero or positive"
                        );
                    }
                    if (success_age == 0 && failed_age == 0) {
                        return v2_error(
                            "invalid_argument",
                            "set success_age or failed_age"
                        );
                    }

                    const PruneResult result = storage.prune(
                        success_age, failed_age, vacuum
                    );

                    if (!result.ok) {
                        return v2_error("storage", "prune failed");
                    }
                    dtn::Logger::info(
                        "storage",
                        "prune deleted=" + std::to_string(result.deleted)
                    );
                    return v2_prune_ok(result);
                }

                // --- failures (dead-letter inspection) ---
                if (command == "failures") {
                    int limit = 100;
                    json_get_int(body, "limit", limit);
                    if (limit < 1) {
                        limit = 1;
                    }
                    if (limit > 1000) {
                        limit = 1000;
                    }

                    return v2_failure_list(storage.failures(limit));
                }

                // --- requeue (dead-letter recovery) ---
                if (command == "requeue") {
                    bool all = false;
                    json_get_bool(body, "all", all);

                    if (all) {
                        const long long count = storage.requeue_all();
                        if (count < 0) {
                            return v2_error("storage", "requeue failed");
                        }
                        dtn::Logger::info(
                            "storage",
                            "requeued " + std::to_string(count) + " failed messages"
                        );
                        return "DTN/2 {\"ok\":true,\"requeued\":"
                             + std::to_string(count) + "}";
                    }

                    std::string id;
                    if (!json_get_string(body, "id", id) || id.empty()) {
                        return v2_error(
                            "invalid_argument",
                            "missing id (or set all:true)"
                        );
                    }

                    switch (storage.requeue(id)) {
                        case RequeueOutcome::Requeued:
                            dtn::Logger::info(
                                "storage",
                                "requeued failed message id=" + id
                            );
                            return "DTN/2 {\"ok\":true,\"id\":\""
                                 + MessageManager::json_escape(id)
                                 + "\",\"status\":\"PENDING\"}";
                        case RequeueOutcome::NotFound:
                            return v2_error("not_found", "unknown message id");
                        case RequeueOutcome::NotFailed:
                            return v2_error(
                                "not_failed",
                                "message is not in FAILED state"
                            );
                        case RequeueOutcome::Error:
                            return v2_error("storage", "requeue failed");
                    }

                    return v2_error("storage", "unreachable requeue outcome");
                }

                return v2_error("unknown_command", command);
            },

            acquisition_options
        );

        std::thread acquisition_thread(
            [&acquisition]()
            {
                try
                {
                    acquisition.run();
                }
                catch (const std::exception& e)
                {
                    dtn::Logger::error(
                        "acquisition",
                        std::string("server stopped: ") + e.what()
                    );
                    g_stop = 1;
                }
            }
        );

        dtn::Logger::info(
            "main",
            "DTN-Edge started transports=" + json_string_array(active) +
            " max_attempts=" + std::to_string(retry.max_attempts)
        );

        // -------------------------------------------------------------------
        // 4. Forwarding loop: eligible PENDING rows, per-message backoff.
        // -------------------------------------------------------------------
        while (!should_stop())
        {
            std::vector<Message> messages = storage.pending(5);

            for (const Message& message : messages)
            {
                if (should_stop()) {
                    break;
                }

                // The row may have been re-queued or otherwise changed by an
                // operator between the batch query and this attempt. Re-check
                // the durable state before spending a transport timeout.
                Message current;
                if (!storage.get(message.id, current) ||
                    current.status != "PENDING") {
                    continue;
                }

                dtn::Logger::debug(
                    "forward",
                    "attempt id=" + current.id +
                    " retry=" + std::to_string(current.retry_count)
                );

                const std::string used = transports.send(current);

                if (!used.empty())
                {
                    if (storage.mark_sent(current.id)) {
                        dtn::Logger::info(
                            "forward",
                            "SENT via " + used + " id=" + current.id
                        );
                    }
                    else {
                        // ACK reçu mais la ligne n'était plus PENDING (état
                        // terminal atteint entre-temps) : ne pas écraser.
                        dtn::Logger::warn(
                            "forward",
                            "ACK received but state is not PENDING id=" + current.id
                        );
                    }
                }
                else
                {
                    const int failed_attempts = current.retry_count + 1;
                    const std::string reason =
                        "no transport confirmed the ACK";

                    if (failed_attempts >= retry.max_attempts)
                    {
                        storage.mark_failed(current.id, reason);
                        dtn::Logger::warn(
                            "forward",
                            "FAILED after " + std::to_string(failed_attempts) +
                            " attempts id=" + current.id
                        );
                    }
                    else
                    {
                        const int delay_ms = compute_backoff_ms(
                            retry, failed_attempts, rng
                        );
                        storage.mark_retry(current.id, reason, delay_ms);
                        dtn::Logger::info(
                            "forward",
                            "retry scheduled in " + std::to_string(delay_ms) +
                            " ms id=" + current.id
                        );
                    }
                }
            }

            if (should_stop()) {
                break;
            }

            // Automatic retention. PENDING rows are never touched by prune.
            if (retention_enabled &&
                std::chrono::steady_clock::now() >= next_prune) {
                const PruneResult pruned = storage.prune(
                    config.storage.retention_success_seconds,
                    config.storage.retention_failed_seconds,
                    config.storage.vacuum_on_prune
                );
                if (pruned.ok) {
                    dtn::Logger::info(
                        "storage",
                        "automatic prune deleted=" +
                        std::to_string(pruned.deleted)
                    );
                }
                else {
                    dtn::Logger::warn("storage", "automatic prune failed");
                }
                next_prune = std::chrono::steady_clock::now() +
                    std::chrono::seconds(config.storage.prune_interval_seconds);
            }

            // Short poll interval so newly submitted messages are picked up
            // immediately even while future retries are scheduled. Per-message
            // next_attempt_at enforces the real backoff.
            sleep_interruptible(std::chrono::milliseconds(200));
        }

        dtn::Logger::info("main", "shutdown requested; stopping acquisition");
        acquisition.stop();

        if (acquisition_thread.joinable()) {
            acquisition_thread.join();
        }

        // A final checkpoint happens in ~Storage(); pending rows were never
        // deleted, so a restart resumes exactly where this process stopped.
        const StorageStats final_stats = storage.stats();
        dtn::Logger::info(
            "main",
            "stopped pending=" + std::to_string(final_stats.pending) +
            " sent=" + std::to_string(final_stats.sent) +
            " delivered=" + std::to_string(final_stats.delivered) +
            " failed=" + std::to_string(final_stats.failed)
        );
        dtn::Logger::shutdown();
    }
    catch (const std::exception& e)
    {
        dtn::Logger::error(
            "main",
            std::string("fatal error: ") + e.what()
        );
        std::cerr << "Erreur principale : " << e.what() << std::endl;
        dtn::Logger::shutdown();
        return 1;
    }

    return 0;
}

#pragma once

#include <sys/types.h>

#include <cstddef>
#include <string>
#include <vector>

namespace dtn {

// TLS settings shared by the HTTP and MQTT transports. Certificate
// verification is always on when TLS is enabled; `ca_file` may be left empty
// to use the system trust store. `cert_file`/`key_file` are for mutual TLS.
struct TlsConfig {
    bool enabled{false};
    std::string ca_file;
    std::string cert_file;
    std::string key_file;
    bool verify_hostname{true};
};

struct MqttConfig {
    bool enabled{false};
    std::string host{"127.0.0.1"};
    int port{1883};
    std::string topic{"dtn/edge/messages"};
    std::string client_id;
    std::string username;
    std::string password;
    int keep_alive_seconds{60};
    int timeout_seconds{3};
    TlsConfig tls;
};

struct HttpConfig {
    bool enabled{false};
    std::string host{"127.0.0.1"};
    int port{8000};
    std::string endpoint{"/messages"};
    int timeout_seconds{3};
    std::string username;
    std::string password;
    TlsConfig tls;
};

struct TcpConfig {
    bool enabled{false};
    std::string host{"127.0.0.1"};
    int port{9000};
    int timeout_seconds{3};
};

// Per-message retry policy. The delay before attempt N (N >= 1) is
// initial_backoff_ms * 2^(N-1), capped at max_backoff_ms, with optional
// jitter in [0, jitter * delay].
struct RetryConfig {
    int max_attempts{10};
    int initial_backoff_ms{2000};
    int max_backoff_ms{60000};
    double jitter{0.0};
};

struct StorageConfig {
    std::string path{"dtn_edge.db"};
    // Zero disables retention for that category.
    long long retention_success_seconds{0};
    long long retention_failed_seconds{0};
    long long prune_interval_seconds{300};
    bool vacuum_on_prune{false};
};

struct SocketConfig {
    std::string path{"/tmp/dtn_edge.sock"};
    int mode{0660}; // octal, e.g. 0660
    int max_clients{64};
    int idle_timeout_ms{5000};
    std::size_t max_line_bytes{2 * 1024 * 1024};
    std::size_t max_output_bytes{1024 * 1024};
    int backlog{64};
    // Empty means "any local uid". Non-empty restricts the socket to the
    // listed uids using SO_PEERCRED.
    std::vector<uid_t> allowed_uids;
};

struct LogConfig {
    std::string level{"info"};  // error, warn, info, debug
    std::string output{"stderr"}; // stderr, stdout, or a file path
};

// Central daemon configuration. Only the daemon uses this type; libdtn never
// sees transport, storage, or socket internals.
struct Config {
    SocketConfig socket;
    StorageConfig storage;
    RetryConfig retry;
    MqttConfig mqtt;
    HttpConfig http;
    TcpConfig tcp;
    LogConfig log;

    // Ordered transport candidates. A transport is only used when it appears
    // here *and* its `enabled` flag is true.
    std::vector<std::string> protocols{"mqtt", "http", "tcp"};

    // Developer-friendly defaults used when no config file and no environment
    // override exists. The shipped example uses the production paths.
    static Config defaults();

    // Load a YAML configuration file. Returns false and fills `error` on a
    // syntax, type, or schema error. Unknown keys are rejected so typos do not
    // silently change behaviour.
    static bool load_file(const std::string& path, Config& out, std::string& error);

    // Overlay DTN_EDGE_* environment variables for backwards compatibility.
    // Returns false if an override is malformed.
    bool apply_environment(std::string& error);

    // Validate cross-field invariants and transport settings. Returns false
    // and fills `error` with a single actionable message.
    bool validate(std::string& error) const;

    // Human-readable, secret-free summary for logs and `--check-config`.
    std::string redacted_summary() const;
};

// Parse "mqtt,http,tcp" (also accepts spaces) into an ordered list.
std::vector<std::string> parse_protocol_list(const std::string& value);

} // namespace dtn

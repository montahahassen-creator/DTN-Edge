// Unit tests for the YAML configuration subset, validation, environment
// overrides, and secret redaction.

#include "dtn_edge/config.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(bool condition, const std::string& message) {
    if (!condition) {
        ++g_failures;
        std::cerr << "FAIL: " << message << "\n";
    }
}

void unset_environment() {
    const char* names[] = {
        "DTN_EDGE_CONFIG", "DTN_EDGE_SOCKET", "DTN_EDGE_SOCKET_MODE",
        "DTN_EDGE_MAX_CLIENTS", "DTN_EDGE_IDLE_TIMEOUT_MS",
        "DTN_EDGE_MAX_LINE_BYTES", "DTN_EDGE_DB_PATH",
        "DTN_EDGE_RETENTION_SUCCESS_SECONDS",
        "DTN_EDGE_RETENTION_FAILED_SECONDS",
        "DTN_EDGE_PRUNE_INTERVAL_SECONDS", "DTN_EDGE_VACUUM_ON_PRUNE",
        "DTN_EDGE_MAX_RETRIES", "DTN_EDGE_BACKOFF_MS",
        "DTN_EDGE_MAX_BACKOFF_MS", "DTN_EDGE_RETRY_JITTER",
        "DTN_EDGE_PROTOCOLS", "DTN_EDGE_MQTT_ENABLED",
        "DTN_EDGE_HTTP_ENABLED", "DTN_EDGE_TCP_ENABLED",
        "DTN_EDGE_MQTT_HOST", "DTN_EDGE_MQTT_PORT", "DTN_EDGE_MQTT_TOPIC",
        "DTN_EDGE_MQTT_CLIENT_ID", "DTN_EDGE_MQTT_USERNAME",
        "DTN_EDGE_MQTT_PASSWORD", "DTN_EDGE_MQTT_TIMEOUT",
        "DTN_EDGE_MQTT_TLS", "DTN_EDGE_MQTT_CA_FILE",
        "DTN_EDGE_MQTT_CERT_FILE", "DTN_EDGE_MQTT_KEY_FILE",
        "DTN_EDGE_HTTP_HOST", "DTN_EDGE_HTTP_PORT", "DTN_EDGE_HTTP_ENDPOINT",
        "DTN_EDGE_HTTP_TIMEOUT", "DTN_EDGE_HTTP_USERNAME",
        "DTN_EDGE_HTTP_PASSWORD", "DTN_EDGE_HTTP_TLS",
        "DTN_EDGE_HTTP_CA_FILE", "DTN_EDGE_HTTP_CERT_FILE",
        "DTN_EDGE_HTTP_KEY_FILE", "DTN_EDGE_TCP_HOST", "DTN_EDGE_TCP_PORT",
        "DTN_EDGE_TCP_TIMEOUT", "DTN_EDGE_LOG_LEVEL", "DTN_EDGE_LOG_OUTPUT",
    };
    for (const char* name : names) {
        ::unsetenv(name);
    }
}

std::string write_config(const std::string& name, const std::string& text) {
    const std::filesystem::path path =
        std::filesystem::path("/tmp/opencode") / name;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    out << text;
    out.close();
    return path.string();
}

const char* kFullConfig = R"(
socket:
  path: /tmp/opencode/dtn-edge-test.sock
  mode: "0660"
  max_clients: 12
  idle_timeout_ms: 1500
  max_line_bytes: 65536
  max_output_bytes: 65536
  backlog: 32
  allowed_uids:
    - 0
    - 1000
storage:
  path: /tmp/opencode/dtn-edge-test.db
  retention_success_seconds: 3600
  retention_failed_seconds: 86400
  prune_interval_seconds: 60
  vacuum_on_prune: true
retry:
  max_attempts: 7
  initial_backoff_ms: 100
  max_backoff_ms: 5000
  jitter: 0.25
mqtt:
  enabled: false
  host: broker.local
  port: 8883
  topic: dtn/edge/test
  username: "sensor"
  password: "super-secret-value"
  keep_alive_seconds: 30
  timeout_seconds: 4
  tls:
    enabled: true
    ca_file: ""
    cert_file: ""
    key_file: ""
    verify_hostname: true
http:
  enabled: true
  host: relay.local
  port: 8443
  endpoint: /ingest
  timeout_seconds: 5
  username: "http-user"
  password: "http-secret"
  tls:
    enabled: true
    ca_file: ""
    cert_file: ""
    key_file: ""
    verify_hostname: true
tcp:
  enabled: false
  host: collector.local
  port: 9100
  timeout_seconds: 2
transports:
  - http
  - tcp
log:
  level: debug
  output: stderr
)";

void test_full_configuration() {
    unset_environment();
    const std::string path = write_config("full.yaml", kFullConfig);

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(dtn::Config::load_file(path, config, error),
          "full configuration should parse: " + error);

    check(config.socket.path == "/tmp/opencode/dtn-edge-test.sock",
          "socket path");
    check(config.socket.mode == 0660, "socket mode");
    check(config.socket.max_clients == 12, "max clients");
    check(config.socket.idle_timeout_ms == 1500, "idle timeout");
    check(config.socket.allowed_uids.size() == 2 &&
          config.socket.allowed_uids[1] == 1000,
          "allowed uids");
    check(config.storage.path == "/tmp/opencode/dtn-edge-test.db",
          "storage path");
    check(config.storage.retention_success_seconds == 3600,
          "success retention");
    check(config.storage.vacuum_on_prune, "vacuum flag");
    check(config.retry.max_attempts == 7, "max attempts");
    check(config.retry.initial_backoff_ms == 100, "initial backoff");
    check(config.retry.max_backoff_ms == 5000, "max backoff");
    check(config.retry.jitter > 0.24 && config.retry.jitter < 0.26, "jitter");
    check(!config.mqtt.enabled, "mqtt disabled");
    check(config.mqtt.host == "broker.local", "mqtt host");
    check(config.mqtt.port == 8883, "mqtt port");
    check(config.mqtt.password == "super-secret-value", "mqtt password parsed");
    check(config.mqtt.tls.enabled, "mqtt TLS");
    check(config.http.enabled, "http enabled");
    check(config.http.endpoint == "/ingest", "http endpoint");
    check(!config.tcp.enabled, "tcp disabled");
    check(config.protocols.size() == 2 && config.protocols[0] == "http" &&
          config.protocols[1] == "tcp",
          "transport order");
    check(config.log.level == "debug", "log level");

    check(config.validate(error), "full configuration should validate: " + error);

    const std::string summary = config.redacted_summary();
    check(summary.find("super-secret-value") == std::string::npos,
          "MQTT password leaked in redacted summary");
    check(summary.find("http-secret") == std::string::npos,
          "HTTP password leaked in redacted summary");
    check(summary.find("auth=set") != std::string::npos,
          "redacted summary should report that auth is configured");

    std::filesystem::remove(path);
}

void test_unknown_key_rejected() {
    unset_environment();
    const std::string path = write_config(
        "unknown.yaml",
        "socket:\n  path: /tmp/x.sock\n  max_clints: 3\n");

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(!dtn::Config::load_file(path, config, error),
          "unknown key should be rejected");
    check(error.find("max_clints") != std::string::npos,
          "error should name the unknown key: " + error);

    std::filesystem::remove(path);
}

void test_malformed_yaml_rejected() {
    unset_environment();
    const std::string path = write_config(
        "malformed.yaml",
        "socket:\n\tpath: /tmp/x.sock\n");

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(!dtn::Config::load_file(path, config, error),
          "tab indentation should be rejected");
    check(error.find("tabs") != std::string::npos,
          "error should mention tabs: " + error);

    std::filesystem::remove(path);
}

void test_bad_types_rejected() {
    unset_environment();
    const std::string path = write_config(
        "bad-type.yaml",
        "retry:\n  max_attempts: not-a-number\n");

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(!dtn::Config::load_file(path, config, error),
          "non-numeric integer should be rejected");
    check(error.find("max_attempts") != std::string::npos,
          "error should name the field: " + error);

    std::filesystem::remove(path);
}

void test_environment_overrides() {
    unset_environment();
    ::setenv("DTN_EDGE_SOCKET", "/tmp/opencode/env.sock", 1);
    ::setenv("DTN_EDGE_DB_PATH", "/tmp/opencode/env.db", 1);
    ::setenv("DTN_EDGE_MAX_RETRIES", "4", 1);
    ::setenv("DTN_EDGE_BACKOFF_MS", "25", 1);
    ::setenv("DTN_EDGE_RETRY_JITTER", "0.5", 1);
    ::setenv("DTN_EDGE_PROTOCOLS", "tcp", 1);
    ::setenv("DTN_EDGE_LOG_LEVEL", "warn", 1);

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(config.apply_environment(error), "environment should apply: " + error);

    check(config.socket.path == "/tmp/opencode/env.sock", "env socket path");
    check(config.storage.path == "/tmp/opencode/env.db", "env storage path");
    check(config.retry.max_attempts == 4, "env max attempts");
    check(config.retry.initial_backoff_ms == 25, "env backoff");
    check(config.retry.jitter == 0.5, "env jitter");
    check(config.protocols.size() == 1 && config.protocols[0] == "tcp",
          "env protocol list");
    check(config.tcp.enabled && !config.mqtt.enabled && !config.http.enabled,
          "DTN_EDGE_PROTOCOLS must enable exactly the listed transports");
    check(config.log.level == "warn", "env log level");
    check(config.validate(error), "environment config validates: " + error);

    unset_environment();
}

void test_invalid_environment_rejected() {
    unset_environment();
    ::setenv("DTN_EDGE_MAX_RETRIES", "many", 1);

    dtn::Config config = dtn::Config::defaults();
    std::string error;
    check(!config.apply_environment(error),
          "non-numeric environment value should be rejected");
    check(error.find("DTN_EDGE_MAX_RETRIES") != std::string::npos,
          "error should name the variable: " + error);

    unset_environment();
}

void test_validation_rules() {
    unset_environment();

    {
        dtn::Config config = dtn::Config::defaults();
        std::string error;
        check(config.validate(error), "defaults should validate: " + error);
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.retry.initial_backoff_ms = 10000;
        config.retry.max_backoff_ms = 1000;
        std::string error;
        check(!config.validate(error), "initial > max backoff should be rejected");
        check(error.find("initial_backoff_ms") != std::string::npos,
              "backoff error should be actionable: " + error);
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.protocols = {"tcp"};
        config.tcp.enabled = false;
        std::string error;
        check(!config.validate(error), "no enabled transport should be rejected");
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.protocols = {"carrier-pigeon"};
        std::string error;
        check(!config.validate(error), "unknown transport should be rejected");
        check(error.find("carrier-pigeon") != std::string::npos,
              "unknown transport should be named: " + error);
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.socket.path = std::string(200, 'x');
        std::string error;
        check(!config.validate(error), "over-long socket path should be rejected");
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.mqtt.password = "secret";
        config.mqtt.username.clear();
        std::string error;
        check(!config.validate(error),
              "MQTT password without username should be rejected");
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.http.endpoint = "messages";
        std::string error;
        check(!config.validate(error),
              "HTTP endpoint without leading slash should be rejected");
    }

    {
        dtn::Config config = dtn::Config::defaults();
        config.log.level = "verbose";
        std::string error;
        check(!config.validate(error), "unknown log level should be rejected");
    }
}

} // namespace

int main() {
    test_full_configuration();
    test_unknown_key_rejected();
    test_malformed_yaml_rejected();
    test_bad_types_rejected();
    test_environment_overrides();
    test_invalid_environment_rejected();
    test_validation_rules();

    if (g_failures != 0) {
        std::cerr << g_failures << " config test(s) failed\n";
        return 1;
    }

    std::cout << "config tests passed\n";
    return 0;
}

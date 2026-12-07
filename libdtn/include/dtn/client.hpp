#pragma once

// Public API for applications that talk to the dtn-edge daemon over its local
// Unix socket. The application only deals with this header; it never needs to
// know how the daemon stores or forwards messages.

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dtn {

// Error codes returned by every API operation.
enum class ErrorCode {
    Ok,
    InvalidArgument,   // bad payload / options supplied by the caller
    Transport,         // socket, connect or I/O failure
    Timeout,           // daemon did not answer in time
    Rejected,          // daemon answered ERROR
    Protocol,          // daemon answered something this client does not understand
    NotFound,          // unknown message id (daemon v2)
    Storage,           // daemon accepted the connection but failed to persist (v2)
    Unsupported,       // daemon does not speak the required protocol version
};

const char* describe(ErrorCode code) noexcept;

struct Config {
    // Empty means DTN_EDGE_SOCKET, or /tmp/dtn_edge.sock when unset.
    std::string socket_path;
    std::chrono::milliseconds default_timeout{5000};
};

// Correlation handle for a submitted message. With protocol v2 the daemon
// uses the client-supplied id (or the generated one) as its own message id,
// so this handle can be passed to status()/wait_for_delivery().
struct Submission {
    std::string local_id;
};

struct SubmitOptions {
    // Optional client-supplied idempotency key. Empty means "generate one".
    // Re-submitting the same id is deduplicated by the daemon.
    std::string client_id;
    // Message priority (higher is delivered first). Supported by protocol v2.
    int priority{0};
    // Zero means Config::default_timeout.
    std::chrono::milliseconds timeout{0};
};

struct SubmitResult {
    ErrorCode error{ErrorCode::Ok};
    Submission submission;
    // True when the daemon already had this id and did not insert a copy.
    bool duplicate{false};
    std::string detail;
    explicit operator bool() const noexcept { return error == ErrorCode::Ok; }
};

enum class MessageState {
    Unknown,
    Pending,
    Sent,
    Delivered,
    Failed,
};

struct MessageStatus {
    MessageState state{MessageState::Unknown};
    int retry_count{0};
    std::string last_error;
};

struct StatusResult {
    ErrorCode error{ErrorCode::Unsupported};
    MessageStatus status;
    std::string detail;
};

struct Health {
    bool daemon_reachable{false};
    std::optional<bool> storage_ok;
    // True when at least one upstream transport is configured. This is a
    // configuration check, not a live connectivity probe.
    std::optional<bool> link_ok;
    // Upstream transports configured in the daemon (e.g. "mqtt", "http").
    std::vector<std::string> links;
};

struct HealthResult {
    ErrorCode error{ErrorCode::Unsupported};
    Health health;
    std::string detail;
};

// Aggregated spool counters reported by the daemon ("stats" command).
struct Stats {
    long long total{0};
    long long pending{0};
    long long sent{0};
    long long delivered{0};
    long long failed{0};
    long long retries{0};
};

struct StatsResult {
    ErrorCode error{ErrorCode::Unsupported};
    Stats stats;
    std::string detail;
};

using DeliveryCallback = std::function<void(
    const Submission& submission,
    MessageState state,
    std::string_view detail
)>;

class Client {
public:
    explicit Client(Config config = {});
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    Client(Client&&) = delete;
    Client& operator=(Client&&) = delete;

    // Store-and-forward intake. OK means the message is already on disk.
    // Supplying the same client_id twice is idempotent (duplicate == true).
    SubmitResult submit(std::string_view payload, const SubmitOptions& options = {});

    // Asks the daemon for the current state of a previously submitted message.
    StatusResult status(const Submission& submission,
                        std::chrono::milliseconds timeout = {});

    // Queries storage health and the configured upstream transports (v2).
    HealthResult health(std::chrono::milliseconds timeout = {});

    // Aggregated spool counters (protocol v2).
    StatsResult stats(std::chrono::milliseconds timeout = {});

    // Blocking delivery wait: polls status() until SENT/FAILED or timeout.
    ErrorCode wait_for_delivery(const Submission& submission,
                                std::chrono::milliseconds timeout,
                                MessageState* final_state = nullptr);

    // Registers a callback invoked when a tracked submission reaches a final
    // state. The SDK polls status() in the background.
    void set_delivery_callback(DeliveryCallback callback,
                               std::chrono::milliseconds poll_interval =
                                   std::chrono::milliseconds{1000});

    // Best-effort mirror of the daemon's configured upstream protocol from the
    // environment (first entry of DTN_EDGE_PROTOCOLS, then DTN_EDGE_PROTOCOL,
    // default "mqtt"). The application never selects or speaks the protocol.
    std::string upstream_protocol() const;

    const std::string& socket_path() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Generates a random local correlation id (hex string).
std::string make_local_id();

// Maximum payload accepted by the wire protocol (one extra byte is used by '\n').
constexpr std::size_t kMaxPayloadSize = 1024 * 1024 - 1;

} // namespace dtn


// ---------------------------------------------------------------------------
// Flat call API (FreeRTOS style)
// ---------------------------------------------------------------------------
// Same library, no class/method syntax required. An application can simply
// include this header and call dtn_* functions with a client handle.

using dtn_client_t = dtn::Client;
using dtn_config_t = dtn::Config;
using dtn_submission_t = dtn::Submission;
using dtn_submit_options_t = dtn::SubmitOptions;
using dtn_submit_result_t = dtn::SubmitResult;
using dtn_status_t = dtn::ErrorCode;
using dtn_status_result_t = dtn::StatusResult;
using dtn_health_result_t = dtn::HealthResult;
using dtn_stats_result_t = dtn::StatsResult;
using dtn_message_state_t = dtn::MessageState;
using dtn_delivery_callback_t = dtn::DeliveryCallback;

constexpr dtn_status_t DTN_OK = dtn::ErrorCode::Ok;
constexpr dtn_status_t DTN_ERR_INVALID_ARGUMENT = dtn::ErrorCode::InvalidArgument;
constexpr dtn_status_t DTN_ERR_TRANSPORT = dtn::ErrorCode::Transport;
constexpr dtn_status_t DTN_ERR_TIMEOUT = dtn::ErrorCode::Timeout;
constexpr dtn_status_t DTN_ERR_REJECTED = dtn::ErrorCode::Rejected;
constexpr dtn_status_t DTN_ERR_PROTOCOL = dtn::ErrorCode::Protocol;
constexpr dtn_status_t DTN_ERR_NOT_FOUND = dtn::ErrorCode::NotFound;
constexpr dtn_status_t DTN_ERR_STORAGE = dtn::ErrorCode::Storage;
constexpr dtn_status_t DTN_ERR_UNSUPPORTED = dtn::ErrorCode::Unsupported;

// Creates/destroys a client handle. dtn_client_close() accepts nullptr.
dtn_client_t* dtn_client_open(const dtn_config_t& config = {});
void dtn_client_close(dtn_client_t* client);

// Sends one message. OK means the daemon committed it to the spool.
dtn_submit_result_t dtn_send(
    dtn_client_t* client,
    std::string_view payload,
    const dtn_submit_options_t& options = {}
);

// Protocol v2 queries: delivery state, health, and spool counters.
dtn_status_result_t dtn_get_status(
    dtn_client_t* client,
    const dtn_submission_t& submission,
    std::chrono::milliseconds timeout = {}
);

dtn_health_result_t dtn_get_health(
    dtn_client_t* client,
    std::chrono::milliseconds timeout = {}
);

dtn_stats_result_t dtn_get_stats(
    dtn_client_t* client,
    std::chrono::milliseconds timeout = {}
);

dtn_status_t dtn_wait_delivery(
    dtn_client_t* client,
    const dtn_submission_t& submission,
    std::chrono::milliseconds timeout,
    dtn_message_state_t* final_state = nullptr
);

void dtn_set_delivery_callback(
    dtn_client_t* client,
    dtn_delivery_callback_t callback,
    std::chrono::milliseconds poll_interval = std::chrono::milliseconds{1000}
);

// Reads the daemon's configured upstream protocol from the environment.
std::string dtn_upstream_protocol(const dtn_client_t* client);

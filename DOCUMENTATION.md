# libdtn — API Reference

`libdtn` is the client library for **DTN-Edge**, a store-and-forward gateway for
intermittently connected edge devices. It gives an application a single,
blocking C++ API to hand messages to the local daemon and to observe their
delivery state. The application never opens the database, never speaks the
upstream protocol (MQTT/HTTP/TCP), and never manages retries or backoff — the
daemon owns all of that.

- **Header:** `#include <dtn/client.hpp>`
- **Library:** `dtn` (static, C++17, links `Threads::Threads`)
- **Transport:** local Unix stream socket
- **Protocol:** DTN-Edge protocol v2 (JSON), with v1 rejection safety

This document is the normative reference for every public symbol. For a short
overview and build instructions see [`libdtn/README.md`](libdtn/README.md).

---

## Table of contents

1. [Installation and linking](#1-installation-and-linking)
2. [Quick start](#2-quick-start)
3. [Core concepts](#3-core-concepts)
4. [Configuration](#4-configuration)
5. [Data types](#5-data-types)
6. [Class `dtn::Client`](#6-class-dtnclient)
7. [Free functions and constants](#7-free-functions-and-constants)
8. [Flat C-style API](#8-flat-c-style-api)
9. [Error handling](#9-error-handling)
10. [Threading model](#10-threading-model)
11. [Timeouts and retries](#11-timeouts-and-retries)
12. [Validation rules](#12-validation-rules)
13. [Wire protocol](#13-wire-protocol)
14. [Complete example](#14-complete-example)
15. [Notes and limitations](#15-notes-and-limitations)

---

## 1. Installation and linking

### 1.1 From the source tree (CMake)

```cmake
add_subdirectory(path/to/DTN-Edge)
target_link_libraries(my_app PRIVATE dtn)
```

The `dtn` target exports its public include directory, so `#include
<dtn/client.hpp>` then works without extra `include_directories()`.

### 1.2 Installed system-wide

```sh
cmake -S . -B build \
    -DDTN_BUILD_DAEMON=OFF \
    -DDTN_BUILD_EXAMPLES=OFF \
    -DDTN_BUILD_TESTS=OFF \
    -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build
sudo cmake --install build
```

This installs `libdtn.a` and `include/dtn/client.hpp`. A daemon, SQLite, or
libcurl installation is **not** required to build or link `libdtn`.

### 1.3 Compile flags

C++17 or newer is required. The library uses `<thread>`, `<chrono>`, and
`AF_UNIX` sockets, so it targets POSIX systems (Linux, and other Unix-like
platforms with `poll(2)`).

---

## 2. Quick start

### 2.1 C++ class API

```cpp
#include <dtn/client.hpp>

#include <chrono>
#include <iostream>

int main() {
    dtn::Client client;                 // socket from DTN_EDGE_SOCKET or /tmp/dtn_edge.sock

    dtn::SubmitOptions options;
    options.client_id = "reading-42";   // idempotency key (optional)
    options.priority  = 5;              // higher value is forwarded first

    dtn::SubmitResult result = client.submit("temperature=21.5", options);
    if (!result) {
        std::cerr << dtn::describe(result.error) << ": " << result.detail << '\n';
        return 1;
    }

    // A successful submit means the message is already committed to disk.
    std::cout << "stored as " << result.submission.local_id << '\n';

    dtn::MessageState state = dtn::MessageState::Unknown;
    if (client.wait_for_delivery(result.submission, std::chrono::seconds(30), &state)
        == dtn::ErrorCode::Ok) {
        std::cout << "final state: " << static_cast<int>(state) << '\n';
    }
}
```

### 2.2 Flat C-style API

```cpp
#include <dtn/client.hpp>

dtn_client_t* client = dtn_client_open();

dtn_submit_options_t options;
options.client_id = "reading-42";

dtn_submit_result_t result = dtn_send(client, "temperature=21.5", options);
if (result.error == DTN_OK) {
    // committed to disk
}

dtn_client_close(client);
```

Both styles call the same implementation. Use whichever fits the codebase.

---

## 3. Core concepts

### 3.1 Store-and-forward in one paragraph

`submit()` writes the message to the daemon's durable spool **before** it
returns. The daemon then forwards the message in the background, over the first
configured upstream transport that acknowledges it. If the upstream is
unreachable, the message stays in the spool and is retried with exponential
backoff. The application does not have to keep the process alive, hold a
connection, or re-send on failure.

### 3.2 Submission identity

Every message has an id. That id is the **idempotency key**:

- Supply `SubmitOptions::client_id` to choose it yourself.
- Leave it empty and the library generates a random 128-bit hex id with
  `make_local_id()`.
- Re-submitting the same id returns `SubmitResult::duplicate == true` and does
  **not** create a second row.
- The same `Submission` handle is valid for `status()`, `wait_for_delivery()`,
  and the delivery callback.

### 3.3 Message lifecycle

```
                 submit()
                    │
                    ▼
              ┌──────────┐   transport ACK   ┌────────┐   application ack   ┌───────────┐
              │ PENDING  │ ────────────────► │  SENT  │ ──────────────────► │ DELIVERED │
              └──────────┘                   └────────┘                     └───────────┘
                    │
                    │ retries exhausted
                    ▼
              ┌──────────┐
              │  FAILED  │
              └──────────┘
```

| State | `MessageState` | Meaning |
| --- | --- | --- |
| `PENDING` | `Pending` | Persisted and waiting for the first successful transport exchange |
| `SENT` | `Sent` | An upstream transport acknowledged the handoff (terminal for `libdtn`) |
| `DELIVERED` | `Delivered` | An application/consumer confirmed end-to-end delivery via the daemon's `ack` command |
| `FAILED` | `Failed` | Retry budget exhausted; kept in the spool as a dead letter |

`libdtn` treats `Sent`, `Delivered`, and `Failed` as **final** states.
`Delivered` is only observed if some component calls the daemon's v2 `ack`
command; the library itself has no `acknowledge()` method (see
[§15](#15-notes-and-limitations)).

### 3.4 Delivery semantics

DTN-Edge is **at-least-once**:

- A successful `submit()` guarantees the message is durable (SQLite commit with
  `synchronous=FULL`).
- A crash between the upstream ACK and the daemon marking the row `SENT` can
  cause one duplicate forward.
- The client-supplied id lets an upstream consumer deduplicate.

`submit()` never returns `Ok` for a message it did not persist.

---

## 4. Configuration

### 4.1 `struct dtn::Config`

```cpp
struct Config {
    std::string socket_path;
    std::chrono::milliseconds default_timeout{5000};
};
```

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `socket_path` | `std::string` | empty | Path to the daemon's Unix socket. When empty, the constructor reads `DTN_EDGE_SOCKET`, then falls back to `/tmp/dtn_edge.sock`. |
| `default_timeout` | `std::chrono::milliseconds` | `5000` | Timeout used by every operation whose per-call timeout is zero. Values `<= 0` are replaced by `5000` in the constructor. |

### 4.2 Resolution order for the socket path

1. `Config::socket_path` (explicit).
2. `DTN_EDGE_SOCKET` environment variable.
3. `/tmp/dtn_edge.sock`.

Read the resolved value back with `client.socket_path()`.

### 4.3 Environment variables

| Variable | Read by | Purpose |
| --- | --- | --- |
| `DTN_EDGE_SOCKET` | `Client` constructor | Default daemon socket path |
| `DTN_EDGE_PROTOCOLS` | `upstream_protocol()` | Comma/space-separated transport priority list; the first entry is returned |
| `DTN_EDGE_PROTOCOL` | `upstream_protocol()` | Legacy single-transport override, used when `DTN_EDGE_PROTOCOLS` is unset |

`upstream_protocol()` only mirrors configuration; it does not contact the daemon
and does not select the transport.

---

## 5. Data types

### 5.1 `enum class dtn::ErrorCode`

Returned by every operation. See [§9](#9-error-handling).

```cpp
enum class ErrorCode {
    Ok,
    InvalidArgument,
    Transport,
    Timeout,
    Rejected,
    Protocol,
    NotFound,
    Storage,
    Unsupported,
};
```

### 5.2 `struct dtn::Config`

See [§4.1](#41-struct-dtnconfig).

### 5.3 `struct dtn::Submission`

```cpp
struct Submission {
    std::string local_id;
};
```

A correlation handle. With protocol v2, `local_id` is the daemon's primary key,
so it can be reused across `status()`, `wait_for_delivery()`, and the callback.

### 5.4 `struct dtn::SubmitOptions`

```cpp
struct SubmitOptions {
    std::string client_id;
    int priority{0};
    std::chrono::milliseconds timeout{0};
};
```

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `client_id` | `std::string` | empty | Idempotency key. Empty means "generate a random id". Must be 1–256 bytes with no `\n`, `\r`, or `\0`. |
| `priority` | `int` | `0` | Higher values are forwarded first. The daemon orders by priority, then fewest retries, then oldest. |
| `timeout` | `std::chrono::milliseconds` | `0` | Per-call timeout. `0` means `Config::default_timeout`. |

### 5.5 `struct dtn::SubmitResult`

```cpp
struct SubmitResult {
    ErrorCode error{ErrorCode::Ok};
    Submission submission;
    bool duplicate{false};
    std::string detail;
    explicit operator bool() const noexcept;
};
```

| Field | Description |
| --- | --- |
| `error` | `Ok` on success (message persisted). |
| `submission` | Handle for later queries. Cleared on failure. |
| `duplicate` | `true` when the daemon already had this id and did not insert a copy. |
| `detail` | Human-readable failure reason (or empty). |
| `operator bool()` | `true` when `error == ErrorCode::Ok`. |

### 5.6 `enum class dtn::MessageState`

```cpp
enum class MessageState {
    Unknown,
    Pending,
    Sent,
    Delivered,
    Failed,
};
```

| Value | Wire value | Meaning |
| --- | --- | --- |
| `Unknown` | *(unrecognised)* | The daemon reported a status this library does not know. |
| `Pending` | `PENDING` | Persisted, waiting to be forwarded. |
| `Sent` | `SENT` | Transport handoff acknowledged. |
| `Delivered` | `DELIVERED` | Application-level delivery confirmed. |
| `Failed` | `FAILED` | Dead-letter after the retry budget was exhausted. |

### 5.7 `struct dtn::MessageStatus`

```cpp
struct MessageStatus {
    MessageState state{MessageState::Unknown};
    int retry_count{0};
    std::string last_error;
};
```

| Field | Description |
| --- | --- |
| `state` | Current lifecycle state. |
| `retry_count` | Number of failed forwarding attempts observed by the daemon. |
| `last_error` | Most recent forwarding error recorded by the daemon (may be empty). |

### 5.8 `struct dtn::StatusResult`

```cpp
struct StatusResult {
    ErrorCode error{ErrorCode::Unsupported};
    MessageStatus status;
    std::string detail;
};
```

| Field | Description |
| --- | --- |
| `error` | `Ok`, `InvalidArgument`, `Transport`, `Timeout`, `NotFound`, `Protocol`, or `Rejected`. |
| `status` | Populated when `error == Ok`. |
| `detail` | Failure reason, or the daemon's error detail. |

### 5.9 `struct dtn::Health`

```cpp
struct Health {
    bool daemon_reachable{false};
    std::optional<bool> storage_ok;
    std::optional<bool> link_ok;
    std::vector<std::string> links;
};
```

| Field | Description |
| --- | --- |
| `daemon_reachable` | `true` once the daemon answered the socket request. |
| `storage_ok` | Result of the daemon's SQLite health check, when reported. |
| `link_ok` | `true` when at least one upstream transport is configured. **This is a configuration check, not a live connectivity probe.** |
| `links` | Configured upstream transports, in daemon priority order (for example `["mqtt","http","tcp"]`). |

### 5.10 `struct dtn::HealthResult`

```cpp
struct HealthResult {
    ErrorCode error{ErrorCode::Unsupported};
    Health health;
    std::string detail;
};
```

`error` is `Ok`, `Transport`, `Timeout`, `Unsupported` (v1-only daemon),
`Protocol` (malformed reply), or `Rejected`.

### 5.11 `struct dtn::Stats`

```cpp
struct Stats {
    long long total{0};
    long long pending{0};
    long long sent{0};
    long long delivered{0};
    long long failed{0};
    long long retries{0};
};
```

Aggregated spool counters: total rows, rows per state, and the sum of retry
counts. Counters are read atomically from the daemon's `stats` command; they are
a snapshot, not a transactional view of a single message.

### 5.12 `struct dtn::StatsResult`

```cpp
struct StatsResult {
    ErrorCode error{ErrorCode::Unsupported};
    Stats stats;
    std::string detail;
};
```

`error` is `Ok`, `Transport`, `Timeout`, `Unsupported`, `Protocol`, or
`Rejected`.

### 5.13 `using dtn::DeliveryCallback`

```cpp
using DeliveryCallback = std::function<void(
    const Submission& submission,
    MessageState state,
    std::string_view detail
)>;
```

Invoked **once** per tracked submission when it reaches `Sent`, `Delivered`, or
`Failed`. A submission that is reported `NotFound` is silently dropped from the
tracked set without invoking the callback.

| Parameter | Description |
| --- | --- |
| `submission` | The handle that reached a final state. |
| `state` | One of `Sent`, `Delivered`, `Failed` (never `Pending`/`Unknown`). |
| `detail` | The daemon's `last_error` string (may be empty). |

The callback runs on the client's internal polling thread; see
[§10](#10-threading-model).

---

## 6. Class `dtn::Client`

```cpp
class Client {
public:
    explicit Client(Config config = {});
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;
    Client(Client&&) = delete;
    Client& operator=(Client&&) = delete;

    SubmitResult submit(std::string_view payload,
                        const SubmitOptions& options = {});
    StatusResult status(const Submission& submission,
                        std::chrono::milliseconds timeout = {});
    HealthResult health(std::chrono::milliseconds timeout = {});
    StatsResult  stats(std::chrono::milliseconds timeout = {});
    ErrorCode wait_for_delivery(const Submission& submission,
                                std::chrono::milliseconds timeout,
                                MessageState* final_state = nullptr);
    void set_delivery_callback(DeliveryCallback callback,
                               std::chrono::milliseconds poll_interval =
                                   std::chrono::milliseconds{1000});
    std::string upstream_protocol() const;
    const std::string& socket_path() const noexcept;
};
```

`Client` is **non-copyable and non-movable**. Keep one long-lived instance (or
one per thread) and share it.

### 6.1 `Client(Config config = {})`

Constructs a client and resolves the socket path.

- **Parameters:** `config` — optional; see [§4](#4-configuration).
- **Side effects:** resolves `socket_path` (`Config` → `DTN_EDGE_SOCKET` →
  `/tmp/dtn_edge.sock`) and normalises `default_timeout` to 5000 ms if it is
  `<= 0`. No connection is opened.
- **Throws:** nothing in normal use.

```cpp
dtn::Config cfg;
cfg.socket_path = "/run/dtn-edge.sock";
cfg.default_timeout = std::chrono::seconds(2);
dtn::Client client(cfg);
```

### 6.2 `~Client()`

Stops the background polling thread (if started), wakes it, and joins it.
Any in-flight callback finishes before the destructor returns.

### 6.3 `SubmitResult submit(std::string_view payload, const SubmitOptions& options = {})`

Persists a message in the daemon's spool.

**Behaviour**

1. Validates the payload and the id locally.
2. Chooses `options.client_id`, or generates one with `make_local_id()`.
3. Sends `DTN/2 {"cmd":"submit",...}` and waits for the reply.
4. On success, records the submission for the delivery callback.

**Parameters**

| Name | Description |
| --- | --- |
| `payload` | Message bytes. Must be non-empty, contain no `\n`, and be at most `kMaxPayloadSize` (1 MiB − 1). |
| `options` | Optional id, priority, and timeout. |

**Returns** a `SubmitResult`. `Ok` means the message is **already committed to
disk**. `duplicate == true` means the id already existed and nothing was
inserted.

**Local failures** (no socket I/O): `InvalidArgument` for an empty payload, an
oversized payload, or an invalid id.

**Remote failures:** `InvalidArgument`, `Storage`, `NotFound`, `Rejected`, or
`Protocol` mapped from the daemon; `Transport`/`Timeout` for socket problems.
A bare `OK` reply from a v1-only daemon returns `Unsupported` and clears
`submission` rather than reporting a false success.

```cpp
dtn::SubmitOptions opts;
opts.client_id = "sensor/7/reading/2026-12-07T10:00:00Z";
opts.priority  = 10;
opts.timeout   = std::chrono::milliseconds(1500);

auto result = client.submit(payload, opts);
if (!result) {
    // Not stored. Safe to retry the same client_id later.
}
```

> **Idempotency:** retrying a `submit()` that timed out is safe when you reuse
> the same `client_id`; the daemon returns `duplicate == true` instead of
> creating a second copy.

### 6.4 `StatusResult status(const Submission& submission, std::chrono::milliseconds timeout = {})`

Queries the persisted state of one message.

**Parameters**

| Name | Description |
| --- | --- |
| `submission` | Handle returned by `submit()`. `local_id` must be valid. |
| `timeout` | Per-call timeout. `0` means `Config::default_timeout`. |

**Returns** `StatusResult`:

- `Ok` with `status.state`, `status.retry_count`, `status.last_error`.
- `InvalidArgument` if `submission.local_id` is empty, longer than 256 bytes,
  or contains `\n`, `\r`, or `\0`.
- `NotFound` if the daemon has no such row (for example after pruning).
- `Timeout`/`Transport` for socket failures.
- `Protocol` if the daemon is not v2.

```cpp
auto s = client.status(result.submission);
if (s.error == dtn::ErrorCode::Ok) {
    std::cout << "retries=" << s.status.retry_count << '\n';
}
```

### 6.5 `HealthResult health(std::chrono::milliseconds timeout = {})`

Asks the daemon whether its storage is usable and which upstreams are
configured.

**Parameters:** `timeout` — per-call timeout (`0` = default).

**Returns** `HealthResult`:

- `Ok` and `health.daemon_reachable == true` once the daemon answered.
- `health.storage_ok` — optional SQLite health result.
- `health.link_ok` — `true` when at least one transport is configured. This is
  **not** a live upstream probe.
- `health.links` — configured transports in priority order.
- `Unsupported` if the daemon only speaks v1.

```cpp
auto h = client.health(std::chrono::seconds(2));
if (h.error == dtn::ErrorCode::Ok && h.health.storage_ok.value_or(false)) {
    // spool is writable
}
```

### 6.6 `StatsResult stats(std::chrono::milliseconds timeout = {})`

Returns aggregated spool counters.

**Parameters:** `timeout` — per-call timeout (`0` = default).

**Returns** `StatsResult` with `total`, `pending`, `sent`, `delivered`, `failed`,
and `retries`. Useful for dashboards and evaluation harnesses.

```cpp
auto st = client.stats();
if (st.error == dtn::ErrorCode::Ok) {
    std::cout << "queued=" << st.stats.pending
              << " delivered=" << st.stats.delivered << '\n';
}
```

### 6.7 `ErrorCode wait_for_delivery(const Submission& submission, std::chrono::milliseconds timeout, MessageState* final_state = nullptr)`

Blocking wait for a final state. Polls `status()` every `min(remaining, 100 ms)`
until the message reaches `Sent`, `Delivered`, or `Failed`, or until the timeout
expires.

**Parameters**

| Name | Description |
| --- | --- |
| `submission` | Handle returned by `submit()`. |
| `timeout` | Total wait budget. `0` means `Config::default_timeout` (usually too short for a real outage). |
| `final_state` | Optional out-parameter. Written only on `Ok`. |

**Returns**

| Value | Meaning |
| --- | --- |
| `Ok` | Reached a final state; `*final_state` is set. |
| `Timeout` | Deadline expired while still pending. The message remains queued. |
| `InvalidArgument` | The submission id is invalid. |
| `NotFound` | The message disappeared (for example, pruned). |
| `Transport`/`Protocol` | Socket or protocol failure. |

```cpp
dtn::MessageState state = dtn::MessageState::Unknown;
auto rc = client.wait_for_delivery(result.submission,
                                   std::chrono::minutes(5), &state);
if (rc == dtn::ErrorCode::Timeout) {
    // Still PENDING; it will keep retrying in the daemon.
}
```

> `Sent` is returned as soon as the transport handshake succeeds. To observe
> `Delivered`, a consumer must call the daemon's v2 `ack` command.

### 6.8 `void set_delivery_callback(DeliveryCallback callback, std::chrono::milliseconds poll_interval = 1000ms)`

Registers (or replaces) the asynchronous delivery callback and starts one
background polling thread the first time a non-empty callback is set.

**Parameters**

| Name | Description |
| --- | --- |
| `callback` | Function invoked once per tracked submission on a final state. Pass an empty function to stop delivering notifications. |
| `poll_interval` | Poll period; only applied when `> 0`. Default 1000 ms. |

**Behaviour**

- Tracks every successful `submit()` (including duplicates).
- Drops a submission from tracking when it is `NotFound`.
- Removes a submission from tracking **before** invoking its callback, so each
  handle fires at most once.
- Ignores transient `status()` errors and retries on the next poll.
- Runs the callback on the internal worker thread.

```cpp
client.set_delivery_callback(
    [](const dtn::Submission& s, dtn::MessageState state, std::string_view detail) {
        // Runs on the libdtn polling thread. Return promptly.
        std::cout << s.local_id << " -> " << static_cast<int>(state) << '\n';
    },
    std::chrono::milliseconds(500)
);
```

### 6.9 `std::string upstream_protocol() const`

Mirrors the daemon's configured transport preference from the environment:

1. First entry of `DTN_EDGE_PROTOCOLS` (split on `,`, space, or tab).
2. Otherwise `DTN_EDGE_PROTOCOL`.
3. Otherwise `"mqtt"`.

This is informational only. The application cannot select or speak the upstream
protocol; the daemon owns that decision.

### 6.10 `const std::string& socket_path() const noexcept`

Returns the resolved socket path used by this client.

---

## 7. Free functions and constants

### 7.1 `const char* dtn::describe(ErrorCode code) noexcept`

Returns a short, human-readable, static string for an error code. Never returns
`nullptr`.

| Code | String |
| --- | --- |
| `Ok` | `"ok"` |
| `InvalidArgument` | `"invalid argument"` |
| `Transport` | `"transport error"` |
| `Timeout` | `"timeout"` |
| `Rejected` | `"rejected by daemon"` |
| `Protocol` | `"unexpected daemon reply"` |
| `NotFound` | `"message not found"` |
| `Storage` | `"storage error"` |
| `Unsupported` | `"not supported by the daemon"` |

### 7.2 `std::string dtn::make_local_id()`

Generates a random 128-bit correlation id as a lowercase hex string (two
64-bit values from a `std::mt19937_64` seeded by `std::random_device`). Used
automatically when `SubmitOptions::client_id` is empty. Not cryptographically
secure, but collision-resistant enough for idempotency keys.

### 7.3 `constexpr std::size_t dtn::kMaxPayloadSize`

```cpp
constexpr std::size_t kMaxPayloadSize = 1024 * 1024 - 1; // 1 MiB - 1
```

Maximum application payload. One extra byte is reserved for the wire newline.

---

## 8. Flat C-style API

The same header exposes a handle-based API for codebases that prefer free
functions (for example FreeRTOS-style firmware). Every function forwards to the
equivalent `dtn::Client` method.

### 8.1 Type aliases

| Alias | Underlying type |
| --- | --- |
| `dtn_client_t` | `dtn::Client` |
| `dtn_config_t` | `dtn::Config` |
| `dtn_submission_t` | `dtn::Submission` |
| `dtn_submit_options_t` | `dtn::SubmitOptions` |
| `dtn_submit_result_t` | `dtn::SubmitResult` |
| `dtn_status_t` | `dtn::ErrorCode` |
| `dtn_status_result_t` | `dtn::StatusResult` |
| `dtn_health_result_t` | `dtn::HealthResult` |
| `dtn_stats_result_t` | `dtn::StatsResult` |
| `dtn_message_state_t` | `dtn::MessageState` |
| `dtn_delivery_callback_t` | `dtn::DeliveryCallback` |

### 8.2 Status constants

| Constant | Value |
| --- | --- |
| `DTN_OK` | `dtn::ErrorCode::Ok` |
| `DTN_ERR_INVALID_ARGUMENT` | `dtn::ErrorCode::InvalidArgument` |
| `DTN_ERR_TRANSPORT` | `dtn::ErrorCode::Transport` |
| `DTN_ERR_TIMEOUT` | `dtn::ErrorCode::Timeout` |
| `DTN_ERR_REJECTED` | `dtn::ErrorCode::Rejected` |
| `DTN_ERR_PROTOCOL` | `dtn::ErrorCode::Protocol` |
| `DTN_ERR_NOT_FOUND` | `dtn::ErrorCode::NotFound` |
| `DTN_ERR_STORAGE` | `dtn::ErrorCode::Storage` |
| `DTN_ERR_UNSUPPORTED` | `dtn::ErrorCode::Unsupported` |

### 8.3 Function reference

#### `dtn_client_t* dtn_client_open(const dtn_config_t& config = {})`

Allocates a client on the heap. The caller owns it and must release it with
`dtn_client_close()`. Returns a non-null pointer.

```cpp
dtn_config_t cfg;
cfg.socket_path = "/run/dtn-edge.sock";
dtn_client_t* client = dtn_client_open(cfg);
```

#### `void dtn_client_close(dtn_client_t* client)`

Destroys a handle. Passing `nullptr` is safe and does nothing.

```cpp
dtn_client_close(client);
client = nullptr;
```

#### `dtn_submit_result_t dtn_send(dtn_client_t* client, std::string_view payload, const dtn_submit_options_t& options = {})`

Equivalent to `client->submit(payload, options)`.

- **Null handle:** returns `error = DTN_ERR_INVALID_ARGUMENT`,
  `detail = "client handle is null"`.

#### `dtn_status_result_t dtn_get_status(dtn_client_t* client, const dtn_submission_t& submission, std::chrono::milliseconds timeout = {})`

Equivalent to `client->status(submission, timeout)`. Null handle returns
`DTN_ERR_INVALID_ARGUMENT`.

#### `dtn_health_result_t dtn_get_health(dtn_client_t* client, std::chrono::milliseconds timeout = {})`

Equivalent to `client->health(timeout)`. Null handle returns
`DTN_ERR_INVALID_ARGUMENT`.

#### `dtn_stats_result_t dtn_get_stats(dtn_client_t* client, std::chrono::milliseconds timeout = {})`

Equivalent to `client->stats(timeout)`. Null handle returns
`DTN_ERR_INVALID_ARGUMENT`.

#### `dtn_status_t dtn_wait_delivery(dtn_client_t* client, const dtn_submission_t& submission, std::chrono::milliseconds timeout, dtn_message_state_t* final_state = nullptr)`

Equivalent to `client->wait_for_delivery(...)`. Null handle returns
`DTN_ERR_INVALID_ARGUMENT`.

#### `void dtn_set_delivery_callback(dtn_client_t* client, dtn_delivery_callback_t callback, std::chrono::milliseconds poll_interval = 1000ms)`

Equivalent to `client->set_delivery_callback(...)`. A null handle is ignored.

#### `std::string dtn_upstream_protocol(const dtn_client_t* client)`

Equivalent to `client->upstream_protocol()`. A null handle returns an empty
string.

---

## 9. Error handling

Every operation reports failure through `ErrorCode` plus a `detail` string; no
exception is thrown for expected runtime failures.

| Code | Typical cause | Recommended handling |
| --- | --- | --- |
| `Ok` | Success | Continue. For `submit`, the message is durable. |
| `InvalidArgument` | Empty/oversized payload, invalid id, null handle | Fix the call; do not retry unchanged. |
| `Transport` | Socket missing, connection refused, I/O error | Back off and retry; the daemon may be starting. |
| `Timeout` | The daemon did not answer within the deadline | For `submit`, retry with the **same** `client_id` (idempotent). |
| `Rejected` | The daemon answered `ERROR` or a generic v2 error | Inspect `detail`; often a storage problem. |
| `Protocol` | Malformed reply or unexpected wire value | Version mismatch or corruption; do not blindly retry. |
| `NotFound` | Unknown message id | The id was never stored, or the row was pruned. |
| `Storage` | The daemon could not persist the message | Retry later; check daemon disk/health. |
| `Unsupported` | A v1-only daemon, or a command it lacks | Upgrade the daemon to protocol v2. |

**Retry matrix for `submit()`**

| Result | Safe to retry? |
| --- | --- |
| `Ok` | No need (already stored). |
| `Timeout` | Yes, with the same `client_id`. |
| `Transport` | Yes, with the same `client_id`. |
| `Storage` | Yes, later, with the same `client_id`. |
| `InvalidArgument` | No; fix the input first. |
| `Rejected`/`Protocol` | Investigate first. |

---

## 10. Threading model

- **`Client` is non-copyable and non-movable.** Create it once and share it.
- **API calls are safe to make concurrently from multiple threads.** Every call
  opens its own socket connection; there is no shared request/response buffer.
  The tracked-submission map and callback are guarded internally by a mutex.
- **Only one background polling thread exists per client.** It starts lazily on
  the first non-empty `set_delivery_callback()`.
- **The delivery callback runs on that worker thread.** It must return promptly
  and must not destroy the `Client`. It may call `submit()`/`status()`/`stats()`
  (those open separate connections), but avoid long blocking work there.
- **Destruction joins the worker.** `~Client()` waits for any in-flight callback
  to finish before returning.
- Flat API handles are not thread-safe as *pointers* (do not `close()` while
  another thread uses the handle); the underlying `Client` calls are safe.

---

## 11. Timeouts and retries

### 11.1 Timeout selection

```
per-call timeout > 0  -> use it
per-call timeout == 0 -> Config::default_timeout (default 5000 ms)
```

`Config::default_timeout <= 0` is normalised to 5000 ms in the constructor.

`wait_for_delivery()` interprets its timeout as the **total** wait budget, not a
per-poll timeout, and polls every `min(remaining, 100 ms)`.

### 11.2 Where retries happen

`libdtn` does **not** retry in the background. Retries belong to the daemon:

- The daemon retries `PENDING` messages with exponential backoff (2 s → 60 s),
  up to `DTN_EDGE_MAX_RETRIES`.
- After that a message becomes `FAILED` and stays in the spool as a dead letter
  until an operator requeues or prunes it.
- `libdtn` only reports state; it never re-sends a message that was successfully
  stored.

This separation means an application can `submit()` and exit; delivery continues
as long as the daemon runs.

---

## 12. Validation rules

`submit()` and `status()` validate locally before touching the socket:

| Rule | Limit | Violation |
| --- | --- | --- |
| Payload non-empty | — | `InvalidArgument`, `"payload is empty"` |
| Payload size | `kMaxPayloadSize` = 1 MiB − 1 | `InvalidArgument`, `"payload exceeds the 1 MiB protocol limit"` |
| Payload framing | newlines are escaped | Payload bytes are JSON-escaped on the wire, so `\n` is preserved; the raw payload is what counts against the size limit |
| Id non-empty | — | `InvalidArgument`, `"invalid submission id"` / `"invalid client id"` |
| Id length | ≤ 256 bytes | same |
| Id characters | no `\n`, `\r`, `\0` | same |

The daemon applies the same limits independently; the client checks are a fast
fail, not the security boundary.

---

## 13. Wire protocol

`libdtn` speaks DTN-Edge protocol v2 over a `AF_UNIX` / `SOCK_STREAM` socket. One
request per connection, newline-terminated.

```text
C: DTN/2 {"cmd":"submit","id":"reading-42","priority":3,"payload":"..."}
S: DTN/2 {"ok":true,"id":"reading-42","status":"PENDING","duplicate":false}

C: DTN/2 {"cmd":"status","id":"reading-42"}
S: DTN/2 {"ok":true,"id":"reading-42","status":"SENT","retry_count":0,
          "priority":3,"created_at":"2026-12-07T10:00:00",
          "next_attempt_at":0,"failed_at":0,"last_error":"","retry_history":""}

C: DTN/2 {"cmd":"health"}
S: DTN/2 {"ok":true,"storage":true,"links":["mqtt","http","tcp"],
          "queue":{"total":1,"pending":0,"sent":1,"delivered":0,"failed":0}}

C: DTN/2 {"cmd":"stats"}
S: DTN/2 {"ok":true,"total":1,"pending":0,"sent":1,"delivered":0,
          "failed":0,"retries":0}
```

Errors are `DTN/2 {"ok":false,"error":"<code>","detail":"..."}`. Codes map to
`ErrorCode` as follows:

| Wire `error` | `ErrorCode` |
| --- | --- |
| `invalid_argument` | `InvalidArgument` |
| `storage` | `Storage` |
| `not_found` | `NotFound` |
| `not_sent` | `Rejected` |
| `unknown_command` | `Protocol` |
| anything else | `Rejected` |

A bare `OK` reply means the peer is a v1 daemon that stored the `DTN/2` request
as a raw message; `submit()` returns `Unsupported` instead of reporting success.

The daemon's v2 command set also includes `ack`, `prune`, `failures`, and
`requeue` for application-level delivery confirmation, retention, dead-letter
inspection, and recovery; those are not wrapped by `libdtn`.
`status` additionally returns `created_at`, `next_attempt_at` (epoch
milliseconds), `failed_at`, and the newline-separated `retry_history` so
operators can see the per-message backoff schedule and failure history.

---

## 14. Complete example

A resilient producer that submits readings and reports their final state
asynchronously:

```cpp
#include <dtn/client.hpp>

#include <chrono>
#include <iostream>
#include <string>
#include <thread>

int main() {
    dtn::Config config;
    config.default_timeout = std::chrono::seconds(3);
    dtn::Client client(config);

    client.set_delivery_callback(
        [](const dtn::Submission& submission,
           dtn::MessageState state,
           std::string_view detail) {
            const char* name = "UNKNOWN";
            switch (state) {
                case dtn::MessageState::Sent:      name = "SENT"; break;
                case dtn::MessageState::Delivered: name = "DELIVERED"; break;
                case dtn::MessageState::Failed:    name = "FAILED"; break;
                default: break;
            }
            std::cout << submission.local_id << " -> " << name;
            if (!detail.empty()) {
                std::cout << " (" << detail << ')';
            }
            std::cout << '\n';
        },
        std::chrono::milliseconds(500)
    );

    dtn::SubmitOptions options;
    options.client_id = "sensor-7/2026-12-07T10:00:00Z";
    options.priority  = 5;

    auto result = client.submit("temperature=21.5", options);
    if (!result) {
        std::cerr << "submit failed: " << dtn::describe(result.error)
                  << " (" << result.detail << ")\n";
        return 1;
    }

    // Keep the process alive long enough for the callback to fire.
    std::this_thread::sleep_for(std::chrono::seconds(10));
    return 0;
}
```

Retrying a timed-out submission safely:

```cpp
dtn::SubmitOptions options;
options.client_id = "reading-42";
options.timeout   = std::chrono::milliseconds(800);

for (int attempt = 0; attempt < 3; ++attempt) {
    auto result = client.submit(payload, options);
    if (result || result.error != dtn::ErrorCode::Timeout) {
        break;                       // stored, or a non-retryable error
    }
    // Same client_id -> the daemon deduplicates if the first attempt landed.
}
```

---

## 15. Notes and limitations

- **No `acknowledge()` wrapper.** `MessageState::Delivered` is only reached when
  an external consumer calls the daemon's v2 `ack` command. `libdtn` can observe
  it via `status()`/`wait_for_delivery()`/the callback, but cannot set it.
- **`Sent` is the practical success signal** for most applications. It means the
  upstream transport accepted the message, not that an end consumer processed it.
- **`link_ok` is configuration, not liveness.** Use `stats()` and message states
  for real delivery monitoring; there is no live TCP probe in `health()`.
- **The callback is best-effort.** It polls on an interval; a very short-lived
  process may exit before a state change is observed. Use
  `wait_for_delivery()` when the caller must block.
- **At-least-once, not exactly-once.** Duplicate suppression is the consumer's
  responsibility, using the idempotency key.
- **`make_local_id()` is not cryptographically secure.** It is sufficient for
  uniqueness, not for authentication or secrets.
- **No built-in per-message authentication.** The daemon restricts the Unix
  socket by filesystem permissions and an optional `SO_PEERCRED` uid
  allow-list, but there is no per-message authorization. Deploy it inside a
  trust boundary appropriate to your application.
- **Protocol v1 is rejected, not emulated.** `libdtn` requires a v2 daemon.

---

## See also

- [`libdtn/README.md`](libdtn/README.md) — overview, build, and integration guide
- [`ARCHITECTURE.md`](ARCHITECTURE.md) — daemon modules, concurrency, and lifecycle
- [`FEATURES.md`](FEATURES.md) — engineering features and correctness guarantees
- [`docs/QEMU_TESTING.md`](docs/QEMU_TESTING.md) — two-VM QEMU/KVM end-to-end procedure
- `libdtn/include/dtn/client.hpp` — the annotated public header
- `libdtn/examples/send.cpp` — a minimal runnable example
- `libdtn/tests/client_test.cpp` — executable specification of every behaviour above

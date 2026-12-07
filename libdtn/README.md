# libdtn — application API

`libdtn` is the client-side API for applications that want to use DTN-Edge.
An application includes one header, links the `dtn` static library, and never
needs to know about SQLite, forwarding, or the upstream protocol.

> **Full API reference:** every function, type, error code, and behaviour is
> documented in [`../DOCUMENTATION.md`](../DOCUMENTATION.md).

```cpp
#include <dtn/client.hpp>

dtn::Client client;                       // DTN_EDGE_SOCKET or /tmp/dtn_edge.sock

dtn::SubmitOptions options;
options.client_id = "reading-42";         // idempotency key (optional)
options.priority = 5;                     // higher is forwarded first

dtn::SubmitResult result = client.submit("temperature=21.5", options);
if (!result) {
    std::cerr << dtn::describe(result.error) << ": " << result.detail << '\n';
}

// The daemon returns the message id, so the same handle can be queried.
dtn::StatusResult status = client.status(result.submission);
dtn::MessageState final_state;
client.wait_for_delivery(result.submission, std::chrono::seconds(10),
                         &final_state);
```

Prefer FreeRTOS-style calls? The same header also exposes flat `dtn_*`
functions with a client handle — no class methods required:

```cpp
dtn_client_t* client = dtn_client_open();

dtn_submit_options_t options;
options.client_id = "reading-42";

dtn_submit_result_t result = dtn_send(client, "temperature=21.5", options);
if (result.error == DTN_OK) {
    // committed to disk
} else {
    std::cerr << dtn::describe(result.error) << ": " << result.detail << '\n';
}

dtn_client_close(client);
```

Flat calls: `dtn_client_open`, `dtn_client_close`, `dtn_send`, `dtn_get_status`,
`dtn_get_health`, `dtn_get_stats`, `dtn_wait_delivery`,
`dtn_set_delivery_callback`, `dtn_upstream_protocol`. Statuses are `DTN_OK`,
`DTN_ERR_TIMEOUT`, `DTN_ERR_REJECTED`, `DTN_ERR_UNSUPPORTED`, etc. Both styles
call exactly the same implementation; use whichever your application prefers.

Build and test from the `DTN-Edge/` source tree:

```sh
cmake -S . -B build
cmake --build build --target dtn dtn_send_example test_libdtn
ctest --test-dir build --output-on-failure
```

For an embedded/Buildroot image, build only the library and install it into
the sysroot:

```sh
cmake -S . -B build-lib \
    -DDTN_BUILD_DAEMON=OFF \
    -DDTN_BUILD_EXAMPLES=OFF \
    -DDTN_BUILD_TESTS=OFF \
    -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build-lib
cmake --install build-lib
```

This installs `libdtn.a` and `include/dtn/client.hpp`, with no SQLite, curl, or
daemon sources required.

## Contract

### Transport (protocol v2, v1 compatible)

| Rule | Value |
| --- | --- |
| Transport | Unix stream socket (`AF_UNIX`, `SOCK_STREAM`) |
| Path | `Config::socket_path`, else `DTN_EDGE_SOCKET`, else `/tmp/dtn_edge.sock` |
| Framing | One request per connection, terminated by `\n` |
| Payload | Non-empty, no embedded `\n`, at most 1 MiB − 1 byte |
| v1 reply | `OK\n` only after SQLite commit, otherwise `ERROR\n` (for legacy line clients) |
| v2 reply | `DTN/2 {json}\n` with `ok`, `id`, `status`, `duplicate`, or `error` |
| Timeouts | `Config::default_timeout` (5 s) or per-call override |

`submit()` uses protocol v2. If a bare `OK` comes back, the peer is a v1 daemon
that stored the `DTN/2` request itself; the call returns `Unsupported` instead
of reporting a false success. A v2 error maps to `InvalidArgument`, `Storage`,
`NotFound`, `Protocol`, or `Rejected`; socket/connect/read failures map to
`Transport` or `Timeout`.

### Public operations

| Operation | Status | Notes |
| --- | --- | --- |
| `submit(payload, options)` | Implemented | Sends `client_id` (idempotency key) and `priority`; reports `duplicate`. |
| `status(submission)` | Implemented | Queries `{"cmd":"status"}`; returns `PENDING`/`SENT`/`DELIVERED`/`FAILED`, retries, last error. |
| `health(timeout)` | Implemented | Reports daemon reachability, SQLite health, and configured links. |
| `stats(timeout)` | Implemented | Aggregated spool counters (`total`, `pending`, `sent`, `delivered`, `failed`, `retries`). |
| `wait_for_delivery(submission, timeout)` | Implemented | Polls `status()` until `SENT`/`DELIVERED`/`FAILED` or timeout. |
| `set_delivery_callback(callback, interval)` | Implemented | A background thread polls tracked submissions and invokes the callback once on a final state (`SENT`, `DELIVERED`, or `FAILED`). |
| `upstream_protocol()` | Implemented | Mirrors the first entry of `DTN_EDGE_PROTOCOLS`, then `DTN_EDGE_PROTOCOL` (default `mqtt`). The app never selects or speaks the protocol. |

### Error codes

`Ok`, `InvalidArgument`, `Transport`, `Timeout`, `Rejected`, `Protocol`,
`NotFound`, `Storage`, `Unsupported`. Use `dtn::describe(error)` for a short
human-readable string.

## Identity and delivery tracking

`Submission::local_id` is the idempotency key. The caller may set it through
`SubmitOptions::client_id`; otherwise the library generates one. With protocol
v2 the daemon stores that id as the primary key, so:

- submitting the same id twice stores one row and sets `SubmitResult::duplicate`;
- the same `Submission` handle works with `status()`, `wait_for_delivery()` and
  the delivery callback.

The callback fires once when a tracked message reaches `SENT` or `FAILED`.
Messages that are not found are dropped from the tracked set.

## Protocol v2

The v1 reply is a bare word, so v2 adds a versioned JSON command form while
keeping the v1 one-line form:

```text
C: DTN/2 {"cmd":"submit","id":"reading-42","priority":3,"payload":"..."}
S: DTN/2 {"ok":true,"id":"reading-42","status":"PENDING","duplicate":false}

C: DTN/2 {"cmd":"status","id":"reading-42"}
S: DTN/2 {"ok":true,"id":"reading-42","status":"SENT","retry_count":0,
          "priority":3,"last_error":""}

C: DTN/2 {"cmd":"health"}
S: DTN/2 {"ok":true,"storage":true,"links":["mqtt","http","tcp"],
          "queue":{"total":1,"pending":0,"sent":1,"failed":0}}

C: DTN/2 {"cmd":"stats"}
S: DTN/2 {"ok":true,"total":1,"pending":0,"sent":1,"failed":0,"retries":0}
```

Errors are `{"ok":false,"error":"<code>","detail":"..."}`. The daemon detects v2
by the `DTN/2 ` prefix and continues to accept v1 line clients unchanged.

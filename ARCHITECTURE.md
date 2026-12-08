# DTN-Edge Architecture

This document describes how the `dtn_edge` daemon is structured, how data
flows through it, and which concurrency, durability, and security properties
each component provides. It complements [`README.md`](README.md) (usage),
[`FEATURES.md`](FEATURES.md) (guarantees and evidence), and
[`DOCUMENTATION.md`](DOCUMENTATION.md) (the `libdtn` client API).

---

## 1. Goals and constraints

DTN-Edge targets Raspberry-Pi-class Linux edge devices that are intermittently
connected. The design goal is a small, dependency-light daemon that:

- **never acknowledges data it has not durably stored**;
- **survives crash, power loss, and network outages** without losing pending
  work;
- **serves many local application processes concurrently** without one slow
  client blocking the rest;
- **retries with bounded, per-message backoff** and never lets a poison
  message starve fresh work;
- **exposes terminal failures** for operator inspection and recovery;
- **is configurable and observable** in production (YAML, structured logs,
  systemd).

Non-goals: replacing a full MQTT broker, multi-node replication, or a
distributed DTN bundle protocol stack.

---

## 2. Component overview

```
                  Unix socket (epoll, non-blocking)
 app A ─┐
 app B ─┼──────────────► DataAcquisition ──► handlers ──┐
 app C ─┘   v1 lines /       │                          │
            v2 DTN/2         │ per-client buffers       ▼
                             │                    MessageManager (ids)
                             │                          │
                             │                          ▼
                             │                 Storage (SQLite + mutex)
                             │                    │        ▲
                             │                    │        │ due rows
                             │                    ▼        │
                             └────────────►  Forwarder ────┘
                                                │
                                                ▼
                                  TransportManager (mqtt → http → tcp)
                                                │
                                                ▼ upstream ACK
```

| Component | Files | Role |
| --- | --- | --- |
| Config | `include/dtn_edge/config.hpp`, `src/config.cpp` | YAML-subset parse, defaults, env overrides, validation, redacted summary |
| Logging | `include/dtn_edge/log.hpp`, `src/log.cpp` | Thread-safe levelled structured logging |
| Acquisition | `include/dtn_edge/data_acquisition.hpp`, `src/data_acquisition.cpp` | epoll server, framing, limits, `SO_PEERCRED`, v1/v2 dispatch |
| Messages | `include/dtn_edge/message.hpp`, `message_manager.*` | Message model, unique ids, timestamps, JSON escaping, v2 responses |
| Storage | `include/dtn_edge/storage.hpp`, `src/storage.cpp` | Durable spool and all state transitions |
| Transports | `network_manager.*`, `http_manager.*`, `mqtt_manager.*`, `transport.*` | Per-protocol delivery with strict ACK validation |
| Daemon loop | `src/main.cpp` | Wiring, forwarder, retention scheduler, signal handling |
| Client library | `libdtn/` | `dtn::Client` v2 protocol implementation |

---

## 3. Concurrency model

The daemon uses exactly two long-lived threads and no per-connection threads:

1. **Acquisition thread** (`DataAcquisition::run`)
   - One `epoll` instance plus an `eventfd` used to wake and stop the loop.
   - The listening socket and every client socket are non-blocking.
   - Each client owns an input buffer and an output buffer with write offsets,
     so partial reads and partial writes are first-class.
   - A level-triggered loop drains each readable socket up to a bounded read
     budget per event. Complete lines are dispatched and replied to; leftover
     bytes stay buffered for the next event.
   - Idle clients, oversized lines, and output backpressure are handled inside
     the loop without blocking other clients.
2. **Forwarding thread** (`main`)
   - Repeatedly selects due `PENDING` rows, attempts delivery, and updates
     state.
   - Sleeps in short interruptible slices (200 ms) so new submissions are
     picked up quickly and `SIGTERM` is honoured promptly.

**Shared state.** `Storage` owns one `sqlite3*` guarded by a `std::mutex`.
All reads and writes — from the acquisition handlers and the forwarder — are
serialized through that mutex. This is deliberately simple: SQLite is fast for
this workload, and a single writer avoids `SQLITE_BUSY` retry logic and
transaction interleaving bugs. The mutex is never held across a network call:
the forwarder copies a `Message`, releases storage, performs the transport
attempt, then re-acquires storage to record the result.

**Why not a worker pool?** A pool would add leases, atomic claim/steal
transitions, and more failure modes on a device with a handful of interfaces.
The single forwarder already overlaps poorly-performing upstreams through
per-message `next_attempt_at`: a message awaiting backoff does not occupy the
forwarder, because it is not selected again until due.

---

## 4. Acquisition protocol and framing

- Transport: `AF_UNIX` / `SOCK_STREAM`.
- Framing: one `\n`-terminated line per request. A trailing `\r` is stripped.
- **v1**: any line not starting with `DTN/2 ` is treated as a raw payload and
  answered with `OK` or `ERROR ...`.
- **v2**: `DTN/2 <json>` commands (`submit`, `status`, `ack`, `health`,
  `stats`, `prune`, `failures`, `requeue`), answered with `DTN/2 <json>`.

Limits (configurable):

| Limit | Default | Enforced where |
| --- | --- | --- |
| Concurrent clients | 64 | accept path; excess connections get `server_busy` and are closed |
| Idle timeout | 5 s | `epoll_wait` timeout + `last_activity_ms` |
| Max request line | 2 MiB | input buffer check before dispatch |
| Max queued response | 1 MiB | output buffer check; client is dropped on overflow |
| Payload | 1 MiB | v2 submit handler |
| Backlog | 64 | `listen()` |

Security on the socket:

- The socket is created under a restrictive `umask(0077)` and then `chmod`ed
  to the configured mode (default `0660`).
- Parent directories such as `/run/dtn-edge` are created if missing.
- If `socket.allowed_uids` is non-empty, `SO_PEERCRED` is checked on accept and
  unauthorized peers are closed.
- A stale socket path is unlinked before bind; the path is removed on stop.

---

## 5. Message model and identifiers

A message (`include/dtn_edge/message.hpp`) carries:

| Field | Meaning |
| --- | --- |
| `id` | Primary key; client-supplied or daemon-generated |
| `created_at` | UTC ISO-8601 timestamp |
| `payload` | Opaque application bytes |
| `priority` | Higher is forwarded first |
| `status` | `PENDING`, `SENT`, `DELIVERED`, `FAILED` |
| `retry_count` | Failed attempts so far |
| `last_error` | Most recent failure reason |
| `next_attempt_at` | Epoch milliseconds; earliest eligible retry |
| `retry_history` | Newline-separated timestamped failure entries |
| `terminal_at` | Epoch seconds when the row reached a terminal state |
| `failed_at` | Epoch seconds when the row became `FAILED` |

Generated ids are `<nonce>-<pid>-<monotonic_ns>-<atomic_counter>`:

- the process nonce randomizes across restarts;
- the PID separates processes that start together;
- the monotonic clock separates calls within a process;
- the atomic counter is thread-safe and guarantees uniqueness under
  concurrent handlers.

For v2 `submit`, a client-supplied id becomes the primary key, so re-submission
is idempotent (`INSERT OR IGNORE` + a follow-up read).

---

## 6. Durable storage

`Storage` uses SQLite in WAL mode with `PRAGMA synchronous=FULL`:

- Each message is committed before the client receives success.
- The schema is created if absent and **migrated in place**: newer columns
  (`next_attempt_at`, `retry_history`, `terminal_at`, `failed_at`) are added
  with `ALTER TABLE` and safe defaults, so an old spool opens without data
  loss.
- All state transitions are **conditional** SQL updates (`WHERE id=? AND
  status=?`). A transition that races a terminal state changes zero rows and
  returns false instead of corrupting state.

Selection for forwarding:

```sql
SELECT ... FROM messages
WHERE status = 'PENDING' AND next_attempt_at <= <now_ms>
ORDER BY priority DESC, retry_count ASC, created_at ASC, rowid ASC
LIMIT ?
```

The `retry_count ASC` term is the anti-famine rule: among equal priorities,
fresh work goes before repeatedly-failed work.

State machine:

```
            submit
              │
              ▼
          ┌─────────┐  valid transport ACK   ┌──────┐  app ack   ┌───────────┐
          │ PENDING │ ─────────────────────► │ SENT │ ─────────► │ DELIVERED │
          └─────────┘                        └──────┘            └───────────┘
              │                                  
              │ retry exhausted                  
              ▼                                  
          ┌────────┐  requeue                  
          │ FAILED │ ─────────► PENDING        
          └────────┘                           
```

`prune` deletes only terminal rows whose `terminal_at` (falling back to
`created_at` for legacy rows) is older than the configured age. `PENDING` rows
are excluded unconditionally.

---

## 7. Retry and scheduling

The forwarder computes, for failed attempt `n` (1-based):

```
delay = min(initial_backoff_ms * 2^(n-1), max_backoff_ms)
delay += random(0, jitter * delay)        # optional
```

It stores `now_ms + delay` in `next_attempt_at` and appends a timestamped entry
to `retry_history`. When `n >= max_attempts`, it calls `mark_failed`, which sets
`status='FAILED'`, `terminal_at`, `failed_at`, and a final history entry.

Because `next_attempt_at` is per row and excludes the row from selection, a
failing message does not consume forwarder time and does not delay other
messages. Short backoffs (milliseconds) work because scheduling is in
milliseconds.

---

## 8. Transports and ACK semantics

`TransportManager` holds transports in the configured priority order and tries
each until one returns success. A transport reports success only on a valid,
matching ACK:

| Transport | ACK rule |
| --- | --- |
| TCP | line `ACK <id>` with the exact id |
| HTTP | HTTP 2xx **and** JSON body containing `ACK <id>` / matching id |
| MQTT | `PUBACK` with the matching packet id |

`SENT` therefore means "the upstream accepted the message" (transport-level
handoff). `DELIVERED` is separate and only set by the application/consumer via
the v2 `ack` command. This distinction is intentional: a broker acknowledging a
publish is not the same as a downstream application consuming it.

TLS:

- **HTTP** uses libcurl with `CURLOPT_SSL_VERIFYPEER`, CA file or system store,
  optional client certificate/key, and hostname verification.
- **MQTT** uses OpenSSL directly: CA loading, `SSL_set_verify(SSL_VERIFY_PEER)`,
  and `SSL_set1_host` for hostname checks, with optional mutual TLS. Packets
  and connect timeouts are bounded.

---

## 9. Lifecycle, shutdown, and durability

Startup:

1. Parse `--config` / `DTN_EDGE_CONFIG`, then `/etc/dtn-edge/config.yaml` if
   present, then environment overrides.
2. Validate the merged config; refuse to start on error.
3. Configure logging from config.
4. Open/migrate SQLite; build transports from config.
5. Bind the Unix socket and start the acquisition thread.
6. Enter the forwarder loop.

Shutdown (`SIGINT`/`SIGTERM`):

1. The signal handler sets an async-signal-safe stop flag.
2. The forwarder breaks out, stops acquisition (writes the `eventfd`, joins the
   thread), and lets the current attempt finish recording.
3. `~Storage` checkpoints/ closes SQLite.
4. Pending rows are untouched, so the next start resumes them.

Under systemd, `KillSignal=SIGTERM`, `TimeoutStopSec=30`, and
`Restart=on-failure` provide graceful stop plus crash recovery; `RuntimeDirectory`
and `StateDirectory` create `/run/dtn-edge` and `/var/lib/dtn-edge` with the
right ownership.

---

## 10. Error handling and observability

- Acquisition errors (bad JSON, unknown command, invalid arguments) are
  reported as structured v2 errors and never crash the loop.
- Storage failures are logged and surface as `{"ok":false,"error":"storage"}`
  for interactive commands; the forwarder leaves the row `PENDING`.
- Transport failures are ordinary events: they schedule a retry.
- Logging is levelled (`error`, `warn`, `info`, `debug`), timestamped, and
  thread-safe. Secrets are never logged; the config summary prints
  `auth=set/none`.
- Operational commands: `health`, `stats`, `status`, `failures`, `prune`,
  `requeue`.

---

## 11. Testing strategy

| Layer | Tests |
| --- | --- |
| Config | `tests/test_config.cpp` — parsing, unknown keys, types, env, validation, redaction |
| Acquisition | `tests/test_acquisition.cpp` — concurrency, partial reads, v2 framing, idle isolation, oversized lines, max clients |
| Storage | `tests/test_storage.cpp` — ordering, transitions, scheduling, history, dead letters, prune, concurrent writers, migration |
| Transports | `tests/test_*_transport.cpp` — embedded fake upstreams, ACK validation, timeouts |
| End to end | `tests/test_guarantees.py` — real daemon + fake upstream for all reliability guarantees |

CI installs the real development libraries and runs `cmake`, the build, and the
full `ctest` suite, plus an ASan/UBSan pass. QEMU/KVM validation is documented in
[`docs/QEMU_TESTING.md`](docs/QEMU_TESTING.md); a three-guest run on 2026-12-08
passed 33/33 scenario checks (see that document's last-execution section).

---

## 12. Known limitations

- Single forwarder: throughput is bounded by upstream round-trip time for the
  messages attempted in a batch; there is no parallel attempt fan-out.
- SQLite is single-writer through one mutex; acceptable for edge-scale volume.
- Raw TCP is unencrypted.
- MQTT uses one connection per publish, not a persistent session.
- TLS is implemented and unit-tested structurally, but the raw MQTT client has
  not been validated against a public broker in automated tests.
- The YAML parser supports the documented schema, not the full YAML language.

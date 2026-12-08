# DTN-Edge — Engineering Features

This document explains **what makes DTN-Edge an engineering-grade system**, not
just a working demo: the critical design decisions, the correctness properties
they protect, and the tests that prove them. It is written for reviewers,
thesis/defense committees, and new team members who need to trust the system
before deploying or extending it.

For the client API, see [`DOCUMENTATION.md`](DOCUMENTATION.md). For build, run,
and configuration, see [`README.md`](README.md).

---

## At a glance

| Area | Status | Evidence |
| --- | --- | --- |
| Durable persistence before acknowledgement | Implemented | `src/storage.cpp`, `tests/test_guarantees.py` |
| Crash-safe restart and resume | Implemented | `synchronous=FULL`, `PENDING` rows survive; restart test |
| Idempotent intake (no duplicate rows) | Implemented | `INSERT OR IGNORE`, client-supplied ids |
| Two-stage delivery (`SENT` → `DELIVERED`) | Implemented | v2 `ack`, `Storage::acknowledge` |
| Bounded, automatic retention | Implemented | `prune`, `prune_interval_seconds`, `Storage::prune` |
| Ordered transport fallback | Implemented | `src/transport.cpp`, per-transport tests |
| Strict, per-transport ACK validation | Implemented | No false `SENT` on bad ACK |
| Bounded connect timeouts | Implemented | Non-blocking MQTT connect + `poll()` |
| Overflow-safe protocol parsing | Implemented | Numeric bounds checks in daemon + client |
| Concurrent epoll acquisition | Implemented | `src/data_acquisition.cpp`, `tests/test_acquisition.cpp` |
| Per-message exponential backoff | Implemented | `next_attempt_at`, `retry_history`, guarantee test |
| Dead-letter inspection + recovery | Implemented | v2 `failures` / `requeue` |
| YAML configuration + validation | Implemented | `src/config.cpp`, `tests/test_config.cpp` |
| TLS verification + optional mTLS | Implemented (structurally tested) | libcurl + OpenSSL in HTTP/MQTT |
| systemd service + graceful shutdown | Implemented | `packaging/dtn-edge.service` |
| End-to-end guarantee suite | Implemented | 12 real-daemon tests, no mocks |
| Sanitizer CI (ASan/UBSan) | Implemented | `.github/workflows/ci.yml` |
| Reproducible evaluation harness | Implemented | `scripts/experiment.py` → CSV → SVG |
| QEMU/KVM three-node validation | Implemented and executed | 33/33 scenario checks passed on 3 Ubuntu 24.04 guests; `qemu/`, `docs/QEMU_TESTING.md` |
| Honest, documented limitations | Implemented | `README.md` limitations section |

> The project states its delivery contract precisely as **at-least-once**. It
> does not claim exactly-once, because it cannot honestly guarantee it across a
> crash between the upstream ACK and the local state update. This honesty is
> itself an engineering feature.

---

## 1. Durable store-and-forward core

### 1.1 Persist before ACK

**Why it matters.** A client must never receive success for a message that is
not on disk. Otherwise a power cut silently loses acknowledged data.

**How it is implemented.**
- The daemon replies `OK` (v1) or `DTN/2 {"ok":true,...}` (v2) only **after**
  the SQLite transaction commits (`src/main.cpp`, `Storage::insert`).
- SQLite runs in WAL mode **with `PRAGMA synchronous=FULL`** (`src/storage.cpp`),
  so the commit is fsynced and survives power loss, not just process crashes.
- The trade-off is explicit: one fsync per message, acceptable for a
  store-and-forward spool.

**Verified by.** `test_persist_then_retry_after_outage` submits while the
upstream is down and asserts the message is durably `PENDING`.

### 1.2 Atomic, conditional state transitions

**Why it matters.** State must not move backwards. A late ACK must not overwrite
a message that already reached a terminal state.

**How it is implemented.**
- `PENDING → SENT` only with `WHERE id=? AND status='PENDING'`.
- `SENT → DELIVERED` only with `WHERE id=? AND status='SENT'`.
- `mark_retry` / `mark_failed` also filter on `status='PENDING'`.
- Each transition returns whether a row actually changed, so callers can detect
  races instead of assuming success.

**Verified by.** `tests/test_storage.cpp` (conditional transition cases) and the
end-to-end ACK test.

### 1.3 Idempotent intake

**Why it matters.** Networks fail between "stored" and "reply received". A
retrying client must not create duplicates.

**How it is implemented.**
- The client-supplied id is the SQLite primary key.
- v2 submit uses `INSERT OR IGNORE` and reports `duplicate:true` when the row
  already existed (`Storage::insert_unique`).
- `libdtn` reuses the same id across timeout retries, making retry safe.

**Verified by.** `test_idempotent_submission` and the `libdtn` duplicate test.

### 1.4 Priority with per-message anti-famine scheduling

**Why it matters.** Urgent messages should go first, but a chronically failing
message must not starve fresh ones or delay them during a long backoff.

**How it is implemented.** `Storage::pending` selects only due rows and orders
by:

```sql
WHERE status='PENDING' AND next_attempt_at <= :now_ms
ORDER BY priority DESC, retry_count ASC, created_at ASC
```

Higher priority wins; among equals, less-retried messages are preferred; then
oldest first. Because every row stores its own `next_attempt_at`, a row in
backoff is simply not selected, so it cannot delay fresh work.

**Verified by.** `tests/test_storage.cpp` (priority, anti-famine, scheduling
cases), `test_bad_message_does_not_block_others`, and
`test_per_message_backoff_isolation`.

### 1.5 Per-message exponential backoff, dead letters, and recovery

**Why it matters.** Transient outages deserve cheap fast retries then slower
ones; permanently bad messages must stop retrying and be visible.

**How it is implemented.**
- On attempt `n`, the delay is
  `min(initial_backoff_ms · 2^(n-1), max_backoff_ms)` plus optional jitter and
  is stored in `next_attempt_at` (epoch **milliseconds**).
- Each failure appends a timestamped entry to `retry_history` and updates
  `last_error`.
- After `max_attempts`, the row becomes `FAILED` with `failed_at` and
  `terminal_at`; it is retained as a dead letter.
- v2 `failures` lists dead letters with history; `requeue` (one id or
  `all:true`) restores a fresh retry budget.

**Verified by.** `tests/test_storage.cpp` (scheduling, history, failures,
requeue), `test_per_message_backoff_isolation`, and
`test_max_attempts_dead_letter`.

---

## 2. Transport abstraction and resilience

### 2.1 Uniform transport interface

All upstreams implement one `ITransport` contract:

```cpp
bool send_and_wait_ack(const Message& message);
```

MQTT, HTTP, and raw TCP are interchangeable. The core loop does not know which
transport it is using, so new transports do not touch reliability logic.

### 2.2 Ordered fallback

**Why it matters.** An edge box may have MQTT to a local broker, an HTTP relay,
and a raw TCP collector. One dead path should not stop delivery.

**How it is implemented.** `TransportManager` holds an ordered list. For each
message it tries transports in order and stops at the first valid ACK
(`src/transport.cpp`, `src/main.cpp`).

**Verified by.** `test_no_sent_without_valid_ack`, `test_bad_message_does_not_block_others`,
and the per-transport tests.

### 2.3 Strict ACK validation

**Why it matters.** Reporting success on a malformed or wrong-id reply is a
data-loss bug.

**How it is implemented.** Each transport validates the exact handshake:

| Transport | Accepted proof of handoff |
| --- | --- |
| MQTT | `PUBACK` with the matching packet id |
| HTTP | HTTP 200 with JSON `{"status":"ACK","id":<exact id>}` |
| TCP | `ACK <exact id>` line |

Anything else counts as failure and the message stays `PENDING`.

**Verified by.** `tests/test_tcp_transport.cpp`, `tests/test_http_transport.cpp`,
`tests/test_mqtt_transport.cpp`.

### 2.4 Bounded connect timeouts

**Why it matters.** A black-holed broker must not stall the forwarding thread
for the kernel's multi-minute TCP timeout.

**How it is implemented.** The MQTT transport uses a non-blocking `connect()` +
`poll()` bounded by the configured timeout, then restores blocking mode
(`src/mqtt_manager.cpp`).

**Verified by.** `test_connect_timeout` against a reserved, blackholed address.

### 2.5 No head-of-line blocking

**Why it matters.** One rejected message must not hold up the queue behind it.

**How it is implemented.** A failure schedules the row's next attempt with
exponential backoff and leaves it out of the due set until then. Among equal
priorities, fresh work also sorts ahead of repeatedly-failed work
(`retry_count ASC`). The forwarder keeps serving other rows.

**Verified by.** `test_bad_message_does_not_block_others` and
`test_per_message_backoff_isolation`.

---

## 3. Two-stage delivery lifecycle

### 3.1 `SENT` is not `DELIVERED`

- `SENT` means the upstream transport accepted the handoff.
- `DELIVERED` means an application/consumer explicitly confirmed it via the v2
  `ack` command.

Keeping these separate prevents the system from conflating "the broker got it"
with "the consumer processed it".

### 3.2 Idempotent application ACK

`ack` moves `SENT → DELIVERED` transactionally, refuses messages without a
transport ACK (`not_sent`), returns `not_found` for unknown ids, and is
idempotent (`duplicate:true` on repeat).

**Verified by.** `test_application_ack_and_prune` and storage unit tests.

### 3.3 Bounded retention

`prune` deletes only terminal rows older than a configured age:

- `success_age` applies to `SENT` and `DELIVERED`,
- `failed_age` applies to `FAILED`,
- `PENDING` is never deleted,
- `vacuum:true` optionally reclaims space.

**Verified by.** `test_application_ack_and_prune` (including the "PENDING
survives prune" assertion) and the storage test.

### 3.4 Operator visibility

- `health` reports SQLite health and configured links.
- `stats` reports `total`, `pending`, `sent`, `delivered`, `failed`, `retries`.
- `libdtn` exposes both, so dashboards and scripts do not parse logs.

**Verified by.** `test_health_and_stats` and the `libdtn` tests.

---

## 4. Versioned protocol and client SDK

### 4.1 Protocol v2 without breaking v1

The wire protocol is versioned with a `DTN/2 ` prefix. The daemon still accepts
legacy one-line v1 clients. `libdtn` uses v2 and **rejects a bare `OK`** reply:
that would mean a v1 daemon stored the `DTN/2` request itself as a raw message,
which is a false success.

### 4.2 A real client library

`libdtn` provides:

- RAII `dtn::Client` (non-copyable),
- a flat `dtn_*` handle API for embedded-style code,
- per-call timeouts, structured errors, and `describe()`,
- asynchronous delivery callbacks on a background polling thread,
- idempotency-aware `submit()` that is safe to retry after a timeout,
- a `Delivered` state that is treated as final.

**Verified by.** `libdtn/tests/client_test.cpp` against a fake v2 daemon.

---

## 5. Robust input handling

### 5.1 Explicit size limits

- Payload capped at 1 MiB − 1 (`dtn::kMaxPayloadSize`).
- Message ids capped at 256 bytes.
- Line framing rejects embedded newlines and oversized lines.
- The acquisition server enforces max clients, idle timeout, max line length,
  and max queued output.

### 5.2 Overflow-safe numeric parsing

**Why it matters.** A hostile or buggy peer can send a 20-digit number. A naive
`value * 10 + digit` overflows a signed integer — undefined behaviour and a
potential crash.

**How it is implemented.** Both the daemon parser and the `libdtn` parser
accumulate in `unsigned long long` with an overflow predicate and reject
out-of-range values instead of invoking UB (`src/main.cpp`,
`libdtn/src/client.cpp`).

### 5.3 Correct JSON escaping

Ids, payloads, and error details are escaped before being embedded in v2 JSON,
so quotes, control characters, and newlines cannot break framing.

### 5.4 Transport and socket security

- **Unix socket:** created under `umask(0077)`, `chmod`ed to the configured
  mode (default `0660`), optional `SO_PEERCRED` uid allow-list, bounded
  requests/responses.
- **HTTP:** libcurl peer/host verification, CA file or system store, optional
  client certificate/key, no redirects, bounded response.
- **MQTT:** OpenSSL peer verification, CA loading, `SSL_set1_host` hostname
  checks, optional mTLS, bounded connect and packet size.
- **Secrets:** never logged; the config summary prints `auth=set/none`.

**Tested:** config redaction and validation, request limits. **Structurally
implemented but not exercised against public endpoints in CI:** TLS handshakes
to real MQTT brokers and HTTP relays. This is stated as a limitation rather
than claimed as verified.

---

## 6. Verification strategy (the strongest feature)

The project does not rely on "it worked once". It has four layers of tests.

### 6.1 Unit tests per module

| Test | Focus |
| --- | --- |
| `config` | YAML parsing, unknown-key/type rejection, env overrides, validation, secret redaction |
| `acquisition` | 32 concurrent clients, partial reads, v2 framing, slow/idle isolation, oversized lines, max clients |
| `storage` | ordering, retries, conditional transitions, scheduling/history, dead letters/requeue, `prune`, concurrent writers, migration |
| `tcp_transport` | strict `ACK <id>` validation |
| `http_transport` | strict JSON ACK, HTTP 500 rejection |
| `mqtt_transport` | CONNECT/PUBLISH/PUBACK, fallback, bounded connect timeout |
| `libdtn_client` | submit/status/health/stats, duplicates, timeout, callbacks, `Delivered`, flat API |
| `metrics_plot` | spool sampling and SVG rendering |

### 6.2 End-to-end guarantee suite

`tests/test_guarantees.py` starts the **real daemon binary** with a temporary
SQLite spool and a controllable fake TCP upstream. It asserts, end to end:

1. persist-before-ACK and retry after an outage,
2. no `SENT` without a valid ACK,
3. a bad message cannot block the others,
4. restart/resume without re-sending `SENT` rows,
5. idempotent submission (same id stored once),
6. shutdown does not hang behind an idle acquisition client,
7. health/stats reporting,
8. application ACK (`SENT → DELIVERED`) and terminal pruning,
9. per-message backoff, history, and isolation of fresh work,
10. max attempts → `FAILED`, `failures` inspection, and `requeue` recovery,
11. concurrent submissions from many clients with unique ids,
12. slow/idle clients not blocking other clients.

These are **behavioural** tests: they use the wire protocol and SQLite, not
internal mocks. They run under CTest and in CI.

### 6.3 Sanitizer builds

CI runs the entire suite a second time with **AddressSanitizer + UBSan**
(`-DDTN_SANITIZE=address,undefined`), turning memory errors and undefined
behaviour into hard failures. Leak detection is intentionally disabled in that
job because the long-lived fake servers keep allocations reachable.

### 6.4 Reproducible evaluation

`scripts/experiment.py` runs a scripted outage: it submits messages at a fixed
rate while the upstream is down, brings it back, samples the spool into CSV,
waits for the queue to drain, and renders an SVG. `scripts/metrics.py`,
`plot.py`, and `report.py` provide the report statistics. This makes the
evaluation section reproducible from raw data rather than screenshots.

---

## 7. Operational quality

| Capability | Implementation |
| --- | --- |
| Configuration | YAML at `/etc/dtn-edge/config.yaml`, validated at startup, env overrides, `--check-config` |
| Structured logging | Levelled, timestamped, thread-safe; journald-friendly |
| Graceful shutdown | `SIGINT`/`SIGTERM` stop the loop, wake epoll, join the acquisition thread, close SQLite, remove the socket; pending rows preserved |
| Crash recovery | systemd `Restart=on-failure`; `synchronous=FULL` spool |
| Service hardening | `packaging/dtn-edge.service` with `RuntimeDirectory`, `StateDirectory`, `UMask`, `ProtectSystem=strict`, etc. |
| Stale socket cleanup | The daemon removes a stale socket file on startup |
| Dead-letter recovery | v2 `failures` / `requeue`, plus `scripts/requeue.py` |
| Automatic retention | `prune_interval_seconds`; never touches `PENDING` |
| Spool reporting | `scripts/report.py` summarises delivery ratio and retries |
| Time-series metrics | `scripts/metrics.py` + `scripts/plot.py` |
| Demo | `scripts/demo.sh [mqtt|http|tcp]` runs a full local pipeline |
| Health/readiness signal | v2 `health` and `stats` |

---

## 8. Build and CI engineering

- CMake options isolate components: `DTN_BUILD_DAEMON`, `DTN_BUILD_LIBDTN`,
  `DTN_BUILD_EXAMPLES`, `DTN_BUILD_TESTS`, `DTN_SANITIZE`.
- `libdtn` builds and installs **without** SQLite or libcurl, so it can be
  cross-compiled for embedded targets independently of the daemon.
- Warnings are enabled globally (`-Wall -Wextra`) for GCC/Clang.
- Every test is registered with CTest, so `ctest` is the single entry point.
- CI builds on a clean Ubuntu runner and runs the full suite.
- The test harness uses only the Python standard library — no pytest, no
  third-party fixtures.

---

## 9. Documentation as an engineering artifact

- `README.md` — architecture, data path, protocol, configuration, guarantees,
  limitations, build/run/test commands.
- `ARCHITECTURE.md` — module responsibilities, concurrency model, storage
  state machine, lifecycle, security, testing strategy.
- `DOCUMENTATION.md` — complete `libdtn` API reference.
- `libdtn/README.md` — integration guide and build instructions.
- `docs/QEMU_TESTING.md` — two-VM QEMU/KVM end-to-end validation procedure.
- This file — the engineering rationale and correctness evidence.

The documentation distinguishes **implemented**, **tested**, and **unverified**
features. For example, TLS is implemented and structurally covered but not
validated against public endpoints in CI. QEMU/KVM validation was executed on a
KVM-capable host and is recorded in `docs/QEMU_TESTING.md`; it is not part of
CI. Explicitly recording what the system does *not* prove is part of being
production-minded.

---

## 10. What is intentionally not claimed

Being precise about non-goals protects the project from overclaiming:

- **At-least-once, not exactly-once.** A crash between the upstream ACK and
  `mark_sent` can duplicate one message. The idempotency key lets the consumer
  suppress it.
- **TLS is implemented, not live-validated in CI.** Peer and hostname
  verification are configured, but the automated suite does not handshake with
  public MQTT brokers or HTTP relays.
- **`link_ok` is configuration, not liveness.** `health` does not probe the
  upstream.
- **Single forwarder.** Messages are attempted sequentially; per-message
  scheduling prevents starvation, but there is no parallel attempt fan-out.
- **MQTT uses one connection per message**, not a persistent session.
- **QEMU/KVM validation is an external, host-dependent step**: it passed on a
  KVM host on 2026-12-08, but it is not part of CI and must be re-run after
  daemon changes rather than assumed.
- **The YAML parser is a subset** of YAML, not a general implementation.

These are the natural next engineering milestones; naming them is deliberate.

---

## 11. Guarantee → implementation → test map

| Guarantee | Implementation | Test |
| --- | --- | --- |
| Persist before ACK | Commit before reply; `synchronous=FULL` | `test_persist_then_retry_after_outage` |
| No false success | Strict per-transport ACK checks | `test_no_sent_without_valid_ack` |
| Bad message does not block | Per-message `next_attempt_at` + `retry_count ASC` | `test_bad_message_does_not_block_others`, `test_per_message_backoff_isolation` |
| Safe restart | `PENDING` rows survive; resume on boot | `test_restart_resume_exactly_once` |
| Idempotent intake | Primary-key id + `INSERT OR IGNORE` | `test_idempotent_submission` |
| Clean shutdown | `stop()` wakes epoll and joins | `test_shutdown_with_idle_client` |
| Operational visibility | `health`, `stats`, `status` | `test_health_and_stats` |
| End-to-end ACK + retention | v2 `ack`, `prune` | `test_application_ack_and_prune` |
| Per-message backoff + history | `next_attempt_at`, `retry_history` | `test_per_message_backoff_isolation` |
| Dead-letter + recovery | `max_attempts`→`FAILED`, `failures`, `requeue` | `test_max_attempts_dead_letter` |
| Concurrent submissions | epoll + atomic ids + serialized storage | `test_concurrent_submissions`, `test_acquisition` |
| Slow client isolation | non-blocking per-client buffers | `test_slow_client_isolation`, `test_acquisition` |
| Config correctness | parser + validation + redaction | `test_config` |
| No signed overflow | Bounds-checked numeric parsing | storage/daemon parser paths |
| Bounded MQTT connect | Non-blocking connect + `poll()` | `test_connect_timeout` |
| Memory/UB safety | ASan + UBSan CI job | `.github/workflows/ci.yml` |

---

## 12. Verify it yourself

```sh
# Full build + all tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure

# Validate the shipped example configuration
./build/dtn_edge --check-config --config etc/dtn-edge/config.yaml.example

# End-to-end guarantees directly
python3 tests/test_guarantees.py --daemon build/dtn_edge --root .

# Sanitizer pass
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug \
      -DDTN_SANITIZE=address,undefined
cmake --build build-san -j
ASAN_OPTIONS=detect_leaks=0 ctest --test-dir build-san --output-on-failure

# Reproducible outage experiment (CSV + SVG)
python3 scripts/experiment.py --daemon build/dtn_edge \
    --messages 50 --outage 5 --rate 20 --csv metrics.csv
```

For QEMU/KVM validation, follow [`docs/QEMU_TESTING.md`](docs/QEMU_TESTING.md).
The recorded 2026-12-08 run passed 33/33 checks across three guests; re-run the
procedure after daemon changes before making a new claim.

If all of the above passes, the core reliability claims in this document are
reproduced on that machine.

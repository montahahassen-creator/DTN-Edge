# DTN-Edge

A store-and-forward **Delay/Disruption-Tolerant Networking (DTN)** edge node
written in C++17. Applications submit data locally; the node persists it,
then forwards it upstream over **MQTT**, **HTTP**, or raw **TCP**, retrying
until the upstream confirms reception.

The project is split into two deliverables:

- **`dtn_edge`** — the daemon (ingestion + SQLite spool + forwarding).
- **`libdtn`** — a small client library applications link against to use the
  node without knowing about SQLite, transports, or retries.

---

## Architecture

```
  application                dtn_edge daemon                     upstream
 +-------------+         +--------------------------+        +-------------+
 |  libdtn     |  Unix   | DataAcquisition          |        |  MQTT       |
 |  (in-process| socket  |      |                   |  MQTT  |  broker     |
 |   C++ API)  |-------->|      v                   |------->|             |
 +-------------+         | MessageManager           |        +-------------+
                         |      |                   |        +-------------+
                         |      v                   |  HTTP  |  HTTP       |
                         | Storage (SQLite, WAL)    |------->|  server     |
                         |      |                   |        +-------------+
                         |      v                   |        +-------------+
                         | QueueManager             |  TCP   |  ACK server |
                         |      |                   |------->|             |
                         |      v                   |        +-------------+
                         | TransportManager         |
                         |  mqtt -> http -> tcp     |
                         +--------------------------+
```

Data path:

1. An application calls `dtn::Client::submit()` (or writes a line to the Unix
   socket directly).
2. `DataAcquisition` reads one `\n`-terminated request per connection. Lines
   starting with `DTN/2 ` are protocol-v2 commands; anything else is a v1
   payload.
3. `MessageManager` assigns an id + UTC timestamp (v2 can supply its own id)
   and serialises JSON.
4. `Storage` commits the message as `PENDING` in SQLite (WAL mode) and the
   daemon replies `OK` / `DTN/2 {"ok":true,...}` **only after the commit**.
   A repeated v2 id is deduplicated (`duplicate:true`).
5. The forwarding loop pulls a batch, tries each transport in priority order,
   and marks the message `SENT` on the first valid ACK.
6. On failure the message stays `PENDING` with `retry_count + 1`; after
   `DTN_EDGE_MAX_RETRIES` attempts it becomes `FAILED` (dead-letter).

---

## Modules

| Module | Responsibility |
| --- | --- |
| `data_acquisition` | Unix-socket server, newline framing, 1 MiB limit, idle timeout, v1 `OK`/`ERROR` and v2 command dispatch |
| `message_manager` | Message creation, ids, timestamps, JSON escaping |
| `storage` | SQLite spool (WAL), `PENDING`/`SENT`/`FAILED`, retries, idempotent insert, stats, index, requeue |
| `queue_manager` | Batch selection (priority, then fewest retries, then oldest) |
| `network_manager` | Raw TCP transport (`ACK <id>`) |
| `http_manager` | HTTP POST transport with strict JSON ACK validation |
| `mqtt_manager` | Raw MQTT 3.1.1 transport (CONNECT/PUBLISH QoS1/PUBACK), no extra deps |
| `transport` | `ITransport` interface + priority-with-fallback `TransportManager` |
| `libdtn` | Client API (`dtn::Client` + flat `dtn_*` calls), tests |

---

## Build

Dependencies for the daemon: **CMake ≥ 3.16**, a C++17 compiler, SQLite3,
libcurl, pthreads.

```sh
# Debian/Ubuntu
sudo apt install build-essential cmake libsqlite3-dev libcurl4-openssl-dev

# Build everything from the repository root
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure

# Same suite with AddressSanitizer + UndefinedBehaviorSanitizer
cmake -S . -B build-san -DCMAKE_BUILD_TYPE=Debug \
    -DDTN_SANITIZE=address,undefined
cmake --build build-san -j
ctest --test-dir build-san --output-on-failure
```

Build only the client library (embedded / no SQLite or curl needed):

```sh
cmake -S . -B build-lib \
    -DDTN_BUILD_DAEMON=OFF \
    -DDTN_BUILD_EXAMPLES=OFF \
    -DDTN_BUILD_TESTS=OFF
cmake --build build-lib
cmake --install build-lib --prefix /usr/local
```

This installs `libdtn.a` and `include/dtn/client.hpp`.

---

## Run

```sh
# default priority: mqtt, http, tcp
./build/dtn_edge

# choose a different order / single transport
DTN_EDGE_PROTOCOLS=http,mqtt ./build/dtn_edge
./build/dtn_edge tcp
```

Inject a message:

```sh
python3 scripts/send_message.py "temperature=21.5"
```

Or use the library:

```cpp
#include <dtn/client.hpp>

dtn::Client client;                       // DTN_EDGE_SOCKET or /tmp/dtn_edge.sock
dtn::SubmitResult r = client.submit("temperature=21.5");
if (!r) std::cerr << dtn::describe(r.error) << ": " << r.detail << "\n";

// Protocol v2: the returned handle can be queried for delivery state.
dtn::StatusResult s = client.status(r.submission);
dtn::MessageState final_state;
client.wait_for_delivery(r.submission, std::chrono::seconds(10), &final_state);
```

Use the same `client_id` twice to make submission idempotent:

```cpp
dtn::SubmitOptions options;
options.client_id = "reading-42";        // idempotency key
options.priority = 5;                    // higher is forwarded first
auto first = client.submit("temperature=21.5", options);
auto again = client.submit("temperature=21.5", options);
// again.duplicate == true; the spool still holds one row.
```

`scripts/send_message.py` still speaks the v1 line protocol. For v2 commands:

```sh
python3 - <<'PY'
import json, socket
with socket.socket(socket.AF_UNIX) as s:
    s.connect("/tmp/dtn_edge.sock")
    s.sendall(b"DTN/2 " + json.dumps({"cmd": "stats"}).encode() + b"\n")
    print(s.recv(4096).decode().strip())
PY
```

### One-command demo

```sh
./scripts/demo.sh        # MQTT
./scripts/demo.sh http
./scripts/demo.sh tcp
```

It builds, starts a fake upstream, runs the daemon, injects two messages, and
prints a delivery report.

---

## Protocol v2

v1 stays available: a bare line is stored and answered with `OK`/`ERROR`.
Requests starting with `DTN/2 ` are JSON commands answered on one line. This
adds delivery status, health, metrics and idempotent submissions without
breaking old clients.

```text
C: DTN/2 {"cmd":"submit","id":"reading-42","priority":3,"payload":"temp=21.5"}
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

- `submit` accepts a client-supplied `id`; inserting the same id again returns
  `duplicate:true` and leaves the stored message untouched.
- `status` returns the persisted state (`PENDING`, `SENT`, `FAILED`).
- `health` checks SQLite and lists the configured transports.
- `stats` reports spool counters for dashboards and the evaluation.
- Errors use `{"ok":false,"error":"invalid_argument|storage|not_found|..."}`.

`libdtn` uses v2 automatically. A bare v1 `OK` is rejected with `Unsupported`:
it would mean the daemon stored the `DTN/2` request itself as a raw message, so
claiming success would be wrong. Plain v1 line clients remain supported.

---

## Configuration

| Variable | Default | Meaning |
| --- | --- | --- |
| `DTN_EDGE_SOCKET` | `/tmp/dtn_edge.sock` | Unix socket path (daemon + libdtn) |
| `DTN_EDGE_DB_PATH` | `dtn_edge.db` | SQLite spool path |
| `DTN_EDGE_PROTOCOLS` | `mqtt,http,tcp` | Transport priority order |
| `DTN_EDGE_MAX_RETRIES` | `10` | Attempts before `FAILED` |
| `DTN_EDGE_BACKOFF_MS` | `2000` | Base retry delay (doubles up to 60 s) |
| `DTN_EDGE_MQTT_HOST` / `_PORT` | `127.0.0.1` / `1883` | MQTT broker |
| `DTN_EDGE_MQTT_TOPIC` | `dtn/edge/messages` | MQTT topic |
| `DTN_EDGE_MQTT_CLIENT_ID` | random | MQTT client id |
| `DTN_EDGE_HTTP_HOST` / `_PORT` / `_ENDPOINT` | `127.0.0.1` / `8000` / `/messages` | HTTP upstream |
| `DTN_EDGE_TCP_HOST` / `_PORT` | `127.0.0.1` / `9000` | Raw TCP upstream |

Signal handling: `SIGINT`/`SIGTERM` stop the loop, close the socket, join the
acquisition thread, and close the database cleanly.

---

## Tests

All transport tests are **self-contained**: each embeds its fake upstream in a
thread, so no external server is required. The `guarantees` test starts the
real daemon and a fake TCP upstream and checks the six requirements end to end.

```sh
ctest --test-dir build --output-on-failure
```

| Test | What it proves |
| --- | --- |
| `storage` | insert, priority ordering, retry counter, `SENT`, `FAILED`, persistence, idempotent insert, stats |
| `tcp_transport` | accepts a valid `ACK <id>`, rejects a bad reply |
| `http_transport` | strict JSON ACK accepted, HTTP 500 rejected |
| `mqtt_transport` | CONNECT/PUBLISH/PUBACK, fallback on unreachable broker |
| `libdtn_client` | v2 submit/status/health/stats, duplicates, timeout, callbacks, flat API |
| `guarantees` | persist-before-ACK, outage retry, strict ACK, no head-of-line blocking, restart/resume, idempotency, shutdown with an idle client |
| `metrics_plot` | spool counters and CSV→SVG rendering for the evaluation figures |

`.github/workflows/ci.yml` builds and runs the whole suite on a clean Ubuntu
runner, plus a second pass under AddressSanitizer and UndefinedBehaviorSanitizer
(`-DDTN_SANITIZE=address,undefined`).

---

## Evaluation (for the report)

`scripts/report.py` reads the spool and prints delivery statistics:

```sh
python3 scripts/report.py dtn_edge.db
```

It reports total / `SENT` / `PENDING` / `FAILED`, delivery ratio, max retries,
and per-status averages.

For time-series figures, sample the spool while a run is in progress and render
a dependency-free SVG:

```sh
# terminal 1: sampler
python3 scripts/metrics.py dtn_edge.db --duration 30 --interval 0.5 \
    --output metrics.csv

# terminal 2: draw the chart
python3 scripts/plot.py metrics.csv --output metrics.svg
```

`scripts/experiment.py` automates the classic outage experiment: it starts the
real daemon with an empty spool, keeps the TCP upstream down for N seconds while
messages arrive, then restores it, samples the queue, prints delivery/retry
counters and writes both `metrics.csv` and `metrics.svg`.

```sh
python3 scripts/experiment.py --daemon build/dtn_edge \
    --messages 30 --rate 20 --outage 2
```

All three scripts use only the Python standard library, so the figures can be
regenerated on any machine (and committed to the report).

After a long outage some messages may have exhausted `DTN_EDGE_MAX_RETRIES`.
They are **kept** in SQLite as `FAILED`, never deleted. Requeue them with:

```sh
python3 scripts/requeue.py dtn_edge.db --dry-run
python3 scripts/requeue.py dtn_edge.db
```

Run it while the daemon is stopped, or before restarting it.

Suggested experiments:

1. **Delivery ratio vs. outage duration** — run `scripts/experiment.py` with
   `--outage 0, 2, 10`; confirm that every message is eventually `SENT` and
   compare the queue-drain curves.
2. **Retry / backoff behaviour** — observe `retry_count` growth and the
   exponential delay (base → 2× → … → 60 s) in the daemon log and CSV.
3. **Transport fallback** — run with `DTN_EDGE_PROTOCOLS=http,mqtt` and stop
   HTTP; verify MQTT takes over for the same message.
4. **Dead-lettering** — set `DTN_EDGE_MAX_RETRIES=3` with no upstream and
   confirm messages move to `FAILED`, then requeue them.
5. **Throughput / latency** — inject K messages and compare time-to-`SENT`
   across MQTT, HTTP, and TCP using the metrics CSV.
6. **Duplicate suppression** — submit the same `client_id` twice and show that
   `stats.total` stays at one.

---

## Design decisions

- **Persist before ACK.** The daemon replies `OK` / a v2 success only after
  SQLite commits, so a client success means the message is durable. WAL protects
  against power loss.
- **Idempotent intake (v2).** The client-supplied id is the primary key, so a
  timeout/retry after a lost reply cannot create a second copy.
- **Priority with fallback.** A single ordered list of transports; the first
  valid ACK wins. This tolerates one upstream being unavailable.
- **Bounded retries + anti-starvation.** A poison message is retried a bounded
  number of times before `FAILED`; at equal priority, already-retried messages
  move behind fresh ones so they cannot block the queue.
- **Transport-agnostic core.** `ITransport` keeps the spool/queue independent
  of MQTT/HTTP/TCP.
- **No heavy dependencies for MQTT.** The raw 3.1.1 client avoids an extra
  library; only the daemon's HTTP path needs libcurl.

## Guarantees

| Requirement | Status | How |
| --- | --- | --- |
| Store before send | Yes | `Storage` commits (`WAL`) before the forwarding loop can see the row; `OK` / v2 success is sent only after the commit |
| No loss when the network is down | Yes | Messages stay `PENDING`; after the retry budget they become `FAILED` but are **retained**, and `scripts/requeue.py` restores them |
| Automatic retry | Yes | Failed sends call `mark_retry`; the loop retries with exponential backoff (2 s → 60 s), counting failed rounds rather than messages |
| A bad message must not block others | Yes | At equal priority, `retry_count ASC` moves retried messages behind fresh ones; backoff is per failed round, not per message |
| No delivery before ACK | Yes | `mark_sent` runs only when the transport returns a valid ACK (MQTT `PUBACK` with matching id, HTTP JSON `ACK` + exact id, TCP `ACK <id>`) |
| Safe restart | Yes | SQLite WAL + `PENDING` rows survive crashes; the daemon resumes them on restart, removes stale sockets, and `stop()` unblocks idle acquisition clients |
| Idempotent submission | Yes (v2) | A client-supplied id is a primary key; `INSERT OR IGNORE` reports `duplicate:true` and keeps one row |
| Observable | Yes (v2) | `status`, `health` and `stats` commands; `scripts/metrics.py` → `scripts/plot.py` for time-series figures |

**Boundary:** these are **transport-level handoff ACKs** (broker/server accepted
the message), not an end-to-end consumer ACK. Delivery is **at-least-once**: a
crash between the upstream ACK and `mark_sent` can cause one duplicate; the v2
idempotency key lets an application suppress that duplicate at intake.

## Limitations / future work

- ACK semantics differ per transport: MQTT `PUBACK` is broker-level and HTTP
  200 is server-level; true end-to-end delivery still needs an application ACK
  (the v2 `status` state is the daemon's persisted state).
- No TLS or authentication on any transport or on the Unix socket.
- MQTT uses one connection per message (simple, matches HTTP/TCP), not a
  persistent session.
- The spool grows without pruning; archive or `VACUUM` it periodically for
  long-running deployments.
- `SENT` is terminal; there is no separate `DELIVERED`/consumer-ack state yet.

---

## Repository layout

```
CMakeLists.txt              top-level build (daemon + libdtn + tests)
include/dtn_edge/           daemon headers
src/                        daemon sources
libdtn/                     client library + example + tests
tests/                      daemon unit + end-to-end guarantee tests
scripts/                    fake upstreams, demo, metrics, plots, experiment
legacy/transformation/      old standalone experiments (not built)
.github/workflows/          CI
```

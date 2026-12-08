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
 |  libdtn     |  Unix   | DataAcquisition (epoll)  |        |  MQTT       |
 |  (in-process| socket  |      |                   |  MQTT  |  broker     |
 |   C++ API)  |-------->|      v                   |------->|             |
 +-------------+         | MessageManager           |        +-------------+
                         |      |                   |        +-------------+
                         |      v                   |  HTTP  |  HTTP       |
                         | Storage (SQLite, WAL)    |------->|  server     |
                         |      |                   |        +-------------+
                         |      v                   |        +-------------+
                         | Forwarder                |  TCP   |  ACK server |
                         |  per-message backoff     |------->|             |
                         |      |                   |        +-------------+
                         |      v                   |
                         | TransportManager         |
                         |  mqtt -> http -> tcp     |
                         +--------------------------+
```

Data path:

1. An application calls `dtn::Client::submit()` (or writes a line to the Unix
   socket directly).
2. `DataAcquisition` runs a single non-blocking **epoll** loop. It accepts many
   concurrent clients, keeps a per-client input/output buffer, handles partial
   reads and writes, enforces idle/max-client/line/output limits, and enforces
   an optional `SO_PEERCRED` uid allow-list. Protocol-v2 lines start with
   `DTN/2 `; anything else is a v1 payload. A slow or idle client never blocks
   the others.
3. `MessageManager` assigns a collision-resistant id
   (`<nonce>-<pid>-<monotonic>-<counter>`) + UTC timestamp (v2 can supply its
   own id).
4. `Storage` commits the message as `PENDING` in SQLite (WAL mode,
   `synchronous=FULL`) and the daemon replies `OK` / `DTN/2 {"ok":true,...}`
   **only after the commit**. A repeated v2 id is deduplicated
   (`duplicate:true`).
5. The forwarding loop pulls only due `PENDING` rows (priority, then fewest
   retries, then oldest) and tries each transport in priority order. Each
   message carries its own `next_attempt_at`, so one failing message never
   delays fresh work.
6. On failure the message stays `PENDING` with an exponential per-message
   backoff (`initial_backoff_ms` doubling to `max_backoff_ms`, optional
   jitter) and an appended `retry_history` entry. After `max_attempts` it
   becomes `FAILED` (dead-letter) with a failure reason and timestamps.
7. The consumer can confirm end-to-end delivery with the v2 `ack` command
   (`SENT -> DELIVERED`). Operators can inspect `failures` and `requeue` them.
   Automatic retention (`prune`) removes only terminal rows older than the
   configured ages and never touches `PENDING` work.

---

## Modules

| Module | Responsibility |
| --- | --- |
| `config` | YAML-subset config parser, defaults, env overrides, validation, secret-free summary |
| `log` | Thread-safe structured logger (error/warn/info/debug) to stderr/stdout/file |
| `data_acquisition` | Non-blocking epoll Unix-socket server, per-client buffering, framing, idle/max-client/line limits, `SO_PEERCRED`, v1/v2 dispatch |
| `message_manager` | Message creation, collision-resistant ids, timestamps, JSON escaping |
| `storage` | SQLite spool (WAL, `synchronous=FULL`, one mutex), `PENDING`/`SENT`/`DELIVERED`/`FAILED`, due-time scheduling, retry history, idempotent insert, stats, application ACK, retention prune, failures/requeue, migration-safe columns |
| `network_manager` | Raw TCP transport (`ACK <id>`) with bounded timeouts |
| `http_manager` | HTTP POST transport with TLS verification, basic auth, strict JSON ACK validation, bounded response |
| `mqtt_manager` | MQTT 3.1.1 transport (CONNECT/PUBLISH QoS1/PUBACK) with OpenSSL TLS, hostname/CA verification, optional mTLS, bounded connect/packet size |
| `transport` | `ITransport` interface + priority-with-fallback `TransportManager` |
| `libdtn` | Client API (`dtn::Client` + flat `dtn_*` calls), tests |

---

## Build

Dependencies for the daemon: **CMake ≥ 3.16**, a C++17 compiler, SQLite3,
libcurl, OpenSSL, pthreads.

```sh
# Debian/Ubuntu
sudo apt install build-essential cmake libsqlite3-dev libcurl4-openssl-dev libssl-dev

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

The complete client API reference (every method, type, error code, and
behaviour) is in [`DOCUMENTATION.md`](DOCUMENTATION.md). The module and
concurrency design is in [`ARCHITECTURE.md`](ARCHITECTURE.md), and the
engineering features and correctness guarantees are summarised in
[`FEATURES.md`](FEATURES.md).

---

## Run

```sh
# Development: no config file, env/defaults, example config
./build/dtn_edge --config etc/dtn-edge/config.yaml.example
DTN_EDGE_PROTOCOLS=http,mqtt ./build/dtn_edge
./build/dtn_edge tcp
./build/dtn_edge --check-config --config /etc/dtn-edge/config.yaml

# Production: install binary, config, and systemd unit, then start it
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDTN_INSTALL_SYSTEMD=ON
cmake --build build -j
sudo cmake --install build --prefix /usr
sudo install -d -m 0750 -o dtn-edge -g dtn-edge /etc/dtn-edge
sudo install -m 0640 -o root -g dtn-edge \
    etc/dtn-edge/config.yaml.example /etc/dtn-edge/config.yaml
sudo useradd --system --home /var/lib/dtn-edge --shell /usr/sbin/nologin \
    dtn-edge 2>/dev/null || true
sudo dtn_edge --check-config --config /etc/dtn-edge/config.yaml
sudo systemctl daemon-reload
sudo systemctl enable --now dtn-edge
```

The systemd unit creates `/run/dtn-edge` and `/var/lib/dtn-edge`, runs as the
`dtn-edge` user, and uses `Restart=on-failure`. Create that user (and the
`/etc/dtn-edge/config.yaml` file) before enabling the unit; the snippet above
does both.

The daemon loads, in order: `--config PATH` (or `DTN_EDGE_CONFIG`), then
`/etc/dtn-edge/config.yaml` if it exists, then `DTN_EDGE_*` environment
overrides, then built-in development defaults. An explicit config path that
cannot be read is a startup error; validation never silently falls back.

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
          "priority":3,"created_at":"2026-12-07T10:00:00",
          "next_attempt_at":0,"failed_at":0,"last_error":"","retry_history":""}

C: DTN/2 {"cmd":"health"}
S: DTN/2 {"ok":true,"storage":true,"links":["mqtt","http","tcp"],
          "queue":{"total":1,"pending":0,"sent":1,"delivered":0,"failed":0}}

C: DTN/2 {"cmd":"stats"}
S: DTN/2 {"ok":true,"total":1,"pending":0,"sent":0,"delivered":1,"failed":0,
          "retries":0}

C: DTN/2 {"cmd":"ack","id":"reading-42"}
S: DTN/2 {"ok":true,"id":"reading-42","status":"DELIVERED","duplicate":false}

C: DTN/2 {"cmd":"failures","limit":100}
S: DTN/2 {"ok":true,"failures":[{"id":"dead-1","status":"FAILED",
          "retry_count":10,"failed_at":1765000000,"last_error":"...",
          "retry_history":"..."}],"count":1}

C: DTN/2 {"cmd":"requeue","id":"dead-1"}
S: DTN/2 {"ok":true,"id":"dead-1","status":"PENDING"}

C: DTN/2 {"cmd":"requeue","all":true}
S: DTN/2 {"ok":true,"requeued":3}

C: DTN/2 {"cmd":"prune","success_age":86400,"failed_age":604800}
S: DTN/2 {"ok":true,"deleted":12,"sent":8,"delivered":4,"failed":0,
          "vacuumed":false}
```

- `submit` accepts a client-supplied `id`; inserting the same id again returns
  `duplicate:true` and leaves the stored message untouched.
- `status` returns the persisted state (`PENDING`, `SENT`, `DELIVERED`,
  `FAILED`), the retry count, the per-message `next_attempt_at` (epoch ms),
  `failed_at`, `last_error`, and the newline-separated `retry_history`.
- `ack` is the application/consumer ACK: it moves a `SENT` row to `DELIVERED`.
  It is idempotent (`duplicate:true` when already delivered) and refuses a
  message that has not received a transport ACK yet (`error:"not_sent"`).
- `failures` lists dead-letter rows (`FAILED`), newest first, with failure
  reasons and history for inspection.
- `requeue` restores one `FAILED` id (or all with `all:true`) to `PENDING`
  with a fresh retry budget. It refuses non-`FAILED` rows (`not_failed`).
- `prune` deletes terminal rows older than the given age in seconds
  (`success_age` for `SENT`/`DELIVERED`, `failed_age` for `FAILED`) and never
  touches `PENDING`. `vacuum:true` also runs `VACUUM`. At least one age must be
  positive.
- `health` checks SQLite and lists the configured transports.
- `stats` reports spool counters for dashboards and the evaluation.
- Errors use `{"ok":false,"error":"invalid_argument|storage|not_found|not_sent|not_failed|..."}`.

`libdtn` uses v2 automatically. A bare v1 `OK` is rejected with `Unsupported`:
it would mean the daemon stored the `DTN/2` request itself as a raw message, so
claiming success would be wrong. Plain v1 line clients remain supported.

---

## Configuration

The daemon reads an optional YAML file (copy
[`etc/dtn-edge/config.yaml.example`](etc/dtn-edge/config.yaml.example)) and
validates it at startup. Unknown keys, malformed YAML, bad types, and
cross-field mistakes are rejected with an actionable error; `--check-config`
validates without starting. Secrets are never printed: logs and
`--check-config` show `auth=set/none`, not the credential.

```yaml
socket:
  path: /run/dtn-edge/dtn.sock
  mode: "0660"            # restrictive; SO_PEERCRED allow-list optional
  max_clients: 64
  idle_timeout_ms: 5000
storage:
  path: /var/lib/dtn-edge/spool.db
  retention_success_seconds: 604800
  retention_failed_seconds: 2592000
  prune_interval_seconds: 300
retry:
  max_attempts: 10
  initial_backoff_ms: 2000
  max_backoff_ms: 60000
  jitter: 0.1
transports: [mqtt, http, tcp]
mqtt:
  enabled: true
  host: broker.example.net
  port: 8883
  tls: {enabled: true, ca_file: "", verify_hostname: true}
http:
  enabled: true
  host: relay.example.net
  port: 8443
  endpoint: /messages
  tls: {enabled: true, ca_file: "", verify_hostname: true}
tcp:
  enabled: false
  host: 127.0.0.1
  port: 9000
log:
  level: info
  output: stderr
```

Every field can be overridden by a `DTN_EDGE_*` environment variable (used by
the test suite and development). The historical variables keep working:

| Variable | Default | Meaning |
| --- | --- | --- |
| `DTN_EDGE_CONFIG` | — | Config file path (same as `--config`) |
| `DTN_EDGE_SOCKET` | `/tmp/dtn_edge.sock` | Unix socket path (daemon + libdtn) |
| `DTN_EDGE_SOCKET_MODE` | `0660` | Octal socket permissions |
| `DTN_EDGE_MAX_CLIENTS` | `64` | Concurrent acquisition clients |
| `DTN_EDGE_IDLE_TIMEOUT_MS` | `5000` | Disconnect an idle client after this |
| `DTN_EDGE_DB_PATH` | `dtn_edge.db` | SQLite spool path |
| `DTN_EDGE_PROTOCOLS` | `mqtt,http,tcp` | Transport priority order |
| `DTN_EDGE_MAX_RETRIES` | `10` | Attempts before `FAILED` |
| `DTN_EDGE_BACKOFF_MS` | `2000` | Initial per-message retry delay |
| `DTN_EDGE_MAX_BACKOFF_MS` | `60000` | Maximum per-message retry delay |
| `DTN_EDGE_RETRY_JITTER` | `0` | Jitter fraction in `[0,1]` |
| `DTN_EDGE_RETENTION_SUCCESS_SECONDS` | `0` | SENT/DELIVERED retention (0 = off) |
| `DTN_EDGE_RETENTION_FAILED_SECONDS` | `0` | FAILED retention (0 = off) |
| `DTN_EDGE_MQTT_HOST` / `_PORT` | `127.0.0.1` / `1883` | MQTT broker |
| `DTN_EDGE_MQTT_TOPIC` | `dtn/edge/messages` | MQTT topic |
| `DTN_EDGE_MQTT_CLIENT_ID` | generated | MQTT client id |
| `DTN_EDGE_MQTT_USERNAME` / `_PASSWORD` | empty | MQTT credentials |
| `DTN_EDGE_MQTT_TLS` / `_CA_FILE` / `_CERT_FILE` / `_KEY_FILE` | off / empty | MQTT TLS |
| `DTN_EDGE_HTTP_HOST` / `_PORT` / `_ENDPOINT` | `127.0.0.1` / `8000` / `/messages` | HTTP upstream |
| `DTN_EDGE_HTTP_USERNAME` / `_PASSWORD` | empty | HTTP basic auth |
| `DTN_EDGE_HTTP_TLS` / `_CA_FILE` / `_CERT_FILE` / `_KEY_FILE` | off / empty | HTTP TLS |
| `DTN_EDGE_TCP_HOST` / `_PORT` | `127.0.0.1` / `9000` | Raw TCP upstream |
| `DTN_EDGE_LOG_LEVEL` / `_OUTPUT` | `info` / `stderr` | Logging |

Signal handling: `SIGINT`/`SIGTERM` stop the acquisition loop, stop forwarding
after the current attempt, join threads, checkpoint the database, and exit 0.
Every `PENDING` row is preserved for the next start.

The production [`packaging/dtn-edge.service`](packaging/dtn-edge.service) unit
starts on boot, runs as the `dtn-edge` user, creates `/run/dtn-edge` and
`/var/lib/dtn-edge`, sends `SIGTERM` for graceful shutdown, restarts on crash,
and logs to journald.

---

## Tests

All transport tests are **self-contained**: each embeds its fake upstream in a
thread, so no external server is required. The `guarantees` test starts the
real daemon and a fake TCP upstream and checks the reliability guarantees end
to end.

```sh
ctest --test-dir build --output-on-failure
```

| Test | What it proves |
| --- | --- |
| `storage` | insert, priority ordering, retry counter, `SENT`, `FAILED`, persistence, idempotent insert, stats; conditional transitions; `DELIVERED` application ACK; per-message scheduling/history; dead-letter inspection/requeue; concurrent writers; terminal prune; legacy-schema migration |
| `config` | YAML parsing, unknown-key/type rejection, env overrides, cross-field validation, secret redaction |
| `acquisition` | 32 simultaneous clients, split/partial reads, v2 framing, slow/idle isolation, oversized-line rejection, `max_clients` bound |
| `tcp_transport` | accepts a valid `ACK <id>`, rejects a bad reply |
| `http_transport` | strict JSON ACK accepted, HTTP 500 rejected |
| `mqtt_transport` | CONNECT/PUBLISH/PUBACK, fallback on unreachable broker, bounded connect timeout |
| `libdtn_client` | v2 submit/status/health/stats, duplicates, timeout, callbacks, flat API |
| `guarantees` | persist-before-ACK, outage retry, strict ACK, no head-of-line blocking, restart/resume, idempotency, shutdown with an idle client, application ACK + prune, per-message backoff isolation, max-attempts→FAILED + failures/requeue, concurrent submissions, slow-client isolation |
| `metrics_plot` | spool counters and CSV→SVG rendering for the evaluation figures |

`.github/workflows/ci.yml` installs `libsqlite3-dev libcurl4-openssl-dev
libssl-dev python3`, validates the example config, then builds and runs the
whole suite on a clean Ubuntu runner, plus a second pass under AddressSanitizer
and UndefinedBehaviorSanitizer (`-DDTN_SANITIZE=address,undefined`).

### Two-VM QEMU/KVM end-to-end test

The suite above runs on the build host with embedded fake upstreams. The
`qemu/` harness goes further: it boots a real **edge** VM and a real **backend**
VM on libvirt's `default` NAT network, builds the daemon inside the edge guest,
and exercises delivery over an actual network. Everything is driven by scripts;
no manual VM setup is required.

**Validation result (2026-12-08):** three Ubuntu 24.04 x86_64 guests
(`dtn-edge-01`, `dtn-backend-01`, `dtn-edge-02`) ran the full harness. In-guest
builds passed `9/9` CTest and `12/12` guarantee tests on both edge nodes, the
ASan/UBSan suite passed `9/9`, and `33/33` scenario checks passed with zero
failures. Evidence: `qemu/.work/evidence/20261208-015244/`.

| Node | Address | Role |
| --- | --- | --- |
| `dtn-edge-01` | `192.168.122.101` | runs `dtn_edge`; local apps submit over the Unix socket |
| `dtn-backend-01` | `192.168.122.102` | HTTP receiver on `:8080`, Mosquitto on `:1883` |
| `dtn-edge-02` | `192.168.122.103` | optional second edge node with its own spool |

No `sudo` is needed to run the VMs: libvirt group access is enough. Installing the
host packages does require `sudo`.

#### Prerequisites (once)

```sh
sudo apt install -y qemu-system-x86 qemu-utils virt-manager \
    libvirt-daemon-system libvirt-clients xorriso openssh-client rsync python3

# The invoking user must be in the libvirt group (re-login after adding it).
groups | grep -q libvirt && echo "libvirt ok"

# KVM and the default NAT network must be available.
test -r /dev/kvm && echo "KVM ok"
virsh net-info default | grep -E 'Active|Autostart'
```

#### Run

From the repository root:

```sh
# 1. Create the base/overlay disks, cloud-init seeds and two VMs.
#    First boot installs compilers/libs, so allow ~2-4 minutes.
qemu/scripts/create-vms.sh

# 2. Sync this tree into the edge VM, build, run CTest + the 12 guarantee
#    tests, build ASan/UBSan, install the backend fixtures, render configs.
qemu/scripts/deploy.sh

# 3. Run the scenarios and collect evidence. Exits non-zero on any failure.
qemu/scripts/run-scenarios.sh
```

A successful run ends with a summary like:

```text
[..] PASS: normal HTTP: 5 HTTP messages reached SENT
...
[..] scenarios passed: 25, failed: 0
[..] evidence: /home/ahmed/DTN-Edge/qemu/.work/evidence/<timestamp>
```

`run-scenarios.sh` exits non-zero if any assertion fails, so `echo $?` is a
quick check.

#### What it tests

1. normal HTTP delivery (`PENDING -> SENT` only after a valid ACK);
2. backend outage → pending/retry with backoff → recovery;
3. `SIGTERM` restart, socket removal, pending-row recovery, and no re-send of
   already-`SENT` messages;
4. `iptables` network cut and recovery;
5. MQTT QoS 1 delivery (`PUBACK`);
6. transport fallback in both directions (MQTT down → HTTP, HTTP down → MQTT);
7. the full CTest suite under ASan/UBSan in the edge VM;
8. optionally, a second edge node delivering to the same backend.

#### Inspect the evidence

Each run gets its own directory:

```sh
ls -R qemu/.work/evidence/<timestamp>
cat qemu/.work/evidence/<timestamp>/scenarios.log
cat qemu/.work/evidence/<timestamp>/spool-*.txt
cat qemu/.work/evidence/<timestamp>/messages-*.txt
tail -n 40 qemu/.work/evidence/<timestamp>/daemon-*.log
```

Build and sanitizer logs are written one level up as
`build-192.168.122.101.log` and `sanitizers-192.168.122.101.log`. The
daemon logs, spool snapshots, message rows, receiver/MQTT logs, `virsh` state and
the PASS/FAIL summary all live under `qemu/.work/evidence/`.

#### Try a message by hand

```sh
ssh -i qemu/.work/id_ed25519 dtn@192.168.122.101
cd ~/DTN-Edge

# Terminal 1: run the daemon with the HTTP scenario config
./build/dtn_edge --config ~/dtn-http.yaml

# Terminal 2
python3 qemu/edge/dtnctl.py --socket ~/run/dtn.sock submit --id manual-1 --payload hello
python3 qemu/edge/dtnctl.py --socket ~/run/dtn.sock status --id manual-1
python3 qemu/edge/dtnctl.py --socket ~/run/dtn.sock stats
```

The backend side:

```sh
ssh -i qemu/.work/id_ed25519 dtn@192.168.122.102
sudo systemctl status dtn-receiver --no-pager
tail -n 20 ~/dtn-backend/receiver.log
```

The HTTP fixture follows the daemon's real contract: a delivery is accepted only
when the response is `200`/`201` with exactly
`{"status":"ACK","id":"<same id>"}`. Anything else leaves the row `PENDING` and
retries forever. MQTT success is a matching QoS 1 `PUBACK`; TCP expects
`ACK <id>`. The rendered configs disable TLS for the isolated NAT test; that is a
fixture choice, not a production default.

#### Optional third edge node

```sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/create-vms.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/deploy.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/run-scenarios.sh
```

This adds `dtn-edge-02` at `192.168.122.103` with its own SQLite spool.

#### Clean up / start over

```sh
# Remove domains and overlay/seed volumes; keeps the 600 MB base image.
qemu/scripts/teardown.sh

# Also remove the base image.
DTN_QEMU_REMOVE_BASE=1 qemu/scripts/teardown.sh
```

`create-vms.sh` and `deploy.sh` are idempotent, so you can re-run them instead of
tearing down.

#### Troubleshooting

```sh
virsh list --all
virsh console dtn-edge-01          # Ctrl-] to leave
ssh -i qemu/.work/id_ed25519 dtn@192.168.122.101 \
  'cloud-init status; tail -n 50 ~/daemon.log'
```

When backgrounding a process over SSH, redirect stdin as well as stdout/stderr
(`... >/dev/null 2>&1 </dev/null &`) and background only the final command, not
the whole `cd … && … && nohup …` list. Otherwise the remote subshell keeps the
SSH channel open and the harness appears to hang. The shipped `run-daemon.sh`
does `exec </dev/null` for the same reason.

See [`qemu/README.md`](qemu/README.md) and
[`docs/QEMU_TESTING.md`](docs/QEMU_TESTING.md) for the full procedure and manual
checks.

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
  SQLite commits, so a client success means the message is durable. WAL with
  `synchronous=FULL` fsyncs each commit, so the guarantee holds across power
  loss, not just process crashes; the cost is one fsync per message.
- **Concurrent intake, serialized state.** One non-blocking epoll loop serves
  all clients with per-client buffers, so slow/idle clients cannot block
  others. Storage access is serialized by one mutex around SQLite, which is
  the simplest correct model for a Pi-class spool.
- **Two-stage delivery state.** `SENT` records the transport handoff;
  `DELIVERED` is an explicit, idempotent application ACK. Retention (`prune`)
  only ever removes terminal rows, never work still in the spool.
- **Idempotent intake (v2).** The client-supplied id is the primary key, so a
  timeout/retry after a lost reply cannot create a second copy. Generated ids
  combine a process nonce, pid, monotonic clock, and atomic counter.
- **Per-message scheduling.** Each row stores `next_attempt_at`; the forwarder
  only picks due rows and polls briefly (200 ms), so a message in a long
  backoff never delays fresh work. Priority ordering keeps the queue fair.
- **Bounded retries + dead letters.** Failures append to `retry_history`; after
  `max_attempts` the row becomes `FAILED` with `failed_at`/`terminal_at`.
  Operators inspect with `failures` and recover with `requeue`.
- **Transport-agnostic core.** `ITransport` keeps the spool/queue independent
  of MQTT/HTTP/TCP. TLS verification is always on when TLS is enabled.
- **No YAML dependency.** A small in-tree YAML-subset parser keeps the
  dependency surface small while still validating strictly.

## Guarantees

| Requirement | Status | How |
| --- | --- | --- |
| Store before send | Yes | `Storage` commits (`WAL`, `synchronous=FULL`) before the forwarding loop can see the row; `OK` / v2 success is sent only after the commit |
| No loss when the network is down | Yes | Messages stay `PENDING`; after the retry budget they become `FAILED` but are **retained**, and `requeue` (or `scripts/requeue.py`) restores them |
| Automatic retry | Yes | Failed sends call `mark_retry`; each message gets exponential backoff (`initial → 2× → … → max`, optional jitter) stored in `next_attempt_at` |
| A bad message must not block others | Yes | Per-message due times plus `retry_count ASC` for equal priority; a backed-off poison message never delays fresh work |
| No delivery before ACK | Yes | `mark_sent` runs only when the transport returns a valid ACK (MQTT `PUBACK` with matching id, HTTP JSON `ACK` + exact id, TCP `ACK <id>`) |
| Application-level ACK | Yes (v2) | `ack` moves `SENT -> DELIVERED` idempotently; a message without a transport ACK is refused (`not_sent`) |
| Dead-letter visibility/recovery | Yes (v2) | `failures` lists `FAILED` rows with reasons/history; `requeue` restores one or all with a fresh budget |
| Bounded retention | Yes | Automatic (`prune_interval_seconds`) and on-demand `prune` delete only terminal rows older than the configured ages; `PENDING` is never deleted |
| Safe restart | Yes | SQLite WAL + `synchronous=FULL` + `PENDING` rows survive crashes; the daemon resumes them on restart, removes stale sockets, and `stop()` unblocks idle acquisition clients |
| Concurrent clients | Yes | epoll + non-blocking sockets + per-client buffers; max-client, idle, line, and output limits |
| Idempotent submission | Yes (v2) | A client-supplied id is a primary key; `INSERT OR IGNORE` reports `duplicate:true` and keeps one row |
| Security | Partial | Restrictive socket mode, optional `SO_PEERCRED` allow-list, bounded messages, TLS verification + mTLS for HTTP/MQTT, secrets kept out of logs. See limitations |
| Observable | Yes (v2) | `status`, `health`, `stats`, `ack`, `prune`, `failures`, `requeue`; structured logs; `scripts/metrics.py` → `scripts/plot.py` |

**Boundary:** `SENT` is a **transport-level handoff ACK** (broker/server accepted
the message). `DELIVERED` is set only when the application/consumer explicitly
calls the v2 `ack` command; there is no automatic end-to-end ACK. Forwarding is
**at-least-once**: a crash between the upstream ACK and `mark_sent` can cause one
duplicate; the v2 idempotency key lets an application suppress that duplicate at
intake, and `ack` is idempotent on the delivery side.

## Limitations / future work

- ACK semantics differ per transport: MQTT `PUBACK` is broker-level and HTTP
  200 is server-level; `DELIVERED` still requires the application to call the
  v2 `ack` command.
- Raw TCP has no transport encryption; use MQTT/HTTP with TLS, or a tunnel.
  TLS *verification* is implemented but the in-tree raw MQTT client has not
  been exercised against a public broker in this repository's automated tests.
- The Unix socket relies on filesystem permissions and optional `SO_PEERCRED`;
  there is no per-message authentication or authorization beyond the uid
  allow-list.
- MQTT uses one connection per message (simple, matches HTTP/TCP), not a
  persistent session.
- The YAML subset supports the shipped schema only (no anchors, multi-line
  scalars, or nested flow maps beyond the documented forms).

---

## Repository layout

```
CMakeLists.txt              top-level build (daemon + libdtn + tests)
ARCHITECTURE.md             module, data-flow, concurrency, and lifecycle design
DOCUMENTATION.md            full libdtn API reference
FEATURES.md                 engineering features and correctness guarantees
etc/dtn-edge/               example daemon configuration
packaging/                  systemd unit
qemu/                       two-VM QEMU/KVM end-to-end harness and fixtures
docs/QEMU_TESTING.md        two-VM QEMU/KVM validation procedure
include/dtn_edge/           daemon headers
src/                        daemon sources
libdtn/                     client library + example + tests
tests/                      daemon unit + end-to-end guarantee tests
scripts/                    fake upstreams, demo, metrics, plots, experiment
legacy/transformation/      old standalone experiments (not built)
.github/workflows/          CI
```

# QEMU End-to-End Validation Procedure

> **Status: executed and passing (2026-12-08).**
> Three Ubuntu 24.04 x86_64 guests ran on the host's libvirt NAT network:
> `dtn-edge-01`, `dtn-backend-01`, and the optional `dtn-edge-02`. In-guest
> builds passed `9/9` CTest and `12/12` guarantee tests on both edge nodes,
> the ASan/UBSan suite passed `9/9`, and `33/33` scenario checks passed with
> zero failures. Evidence is under `qemu/.work/evidence/20261208-015244/`
> (excluded from Git by `.gitignore`). See section 10.

The goal is to validate the daemon across two real Linux guests on a private
network, not just on the build host:

1. daemon startup with a validated YAML configuration;
2. **multiple application processes** submitting concurrently over the Unix
   socket;
3. a **backend outage** and a **network interruption** while messages are
   pending;
4. a **graceful daemon restart** and **pending recovery**;
5. **graceful shutdown** with `SIGTERM` and preservation of pending work;
6. **MQTT** delivery and **transport fallback**;
7. the full test suite under **ASan/UBSan**;
8. optionally a **second edge node** with its own spool.

The runnable harness lives in [`../qemu/`](../qemu/README.md). This document
describes the topology, what each scenario proves, and how to reproduce it
manually.

---

## 1. Topology

| Node | Address | Role |
| --- | --- | --- |
| `dtn-edge-01` | `192.168.122.101` | runs `dtn_edge`; applications submit over `/home/dtn/run/dtn.sock` |
| `dtn-backend-01` | `192.168.122.102` | HTTP receiver on `:8080`, Mosquitto on `:1883` |
| `dtn-edge-02` | `192.168.122.103` | optional second edge node (`DTN_WITH_SECOND_EDGE=1`) |

Host and guests are x86_64. The guests are Ubuntu 24.04 cloud images (2 vCPU,
2 GiB RAM, 15 GiB qcow2 overlay) attached to libvirt's `default` NAT network.
Each guest gets a static address through cloud-init, so no DHCP lease lookup is
needed. SQLite spools are per-guest and never shared.

```
 dtn-edge-01 (.101)                 dtn-backend-01 (.102)
 ┌────────────────────┐   HTTP 8080  ┌──────────────────────┐
 │ apps ──unix socket─▶│─────────────▶│ receiver.py (ACK/id) │
 │      dtn_edge      │   MQTT 1883  │ mosquitto            │
 │   /home/dtn/spool  │─────────────▶│ mosquitto_sub        │
 └────────────────────┘              └──────────────────────┘
```

## 2. Host prerequisites

```sh
sudo apt install -y qemu-system-x86 qemu-utils virt-manager \
    libvirt-daemon-system libvirt-clients xorriso openssh-client \
    rsync python3
```

- The invoking user must be in the `libvirt` group and able to use
  `qemu:///system`.
- `/dev/kvm` must exist and be accessible. Without it the guests still boot but
  every phase is dramatically slower.
- The libvirt `default` network must exist, be active, and autostart.
- `xorriso` builds the NoCloud seed ISO; `cloud-localds` is not required.

Check:

```sh
qemu-system-x86_64 --version
virsh list --all
virsh net-info default
test -r /dev/kvm && echo KVM ok
```

## 3. Automated run

```sh
# Create the base/overlay volumes, seed ISOs and domains; wait for SSH and
# cloud-init (the first boot installs build dependencies).
qemu/scripts/create-vms.sh

# Sync the tree, build, run CTest + the guarantee tests, build the sanitizer
# variant, install the backend fixtures, render and validate the configs.
qemu/scripts/deploy.sh

# Execute all scenarios; evidence goes to qemu/.work/evidence/<timestamp>/.
qemu/scripts/run-scenarios.sh

# Optional third node.
DTN_WITH_SECOND_EDGE=1 qemu/scripts/create-vms.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/deploy.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/run-scenarios.sh

# Remove domains and overlay/seed volumes (the shared base image is kept).
qemu/scripts/teardown.sh
```

`deploy.sh` writes `build-<ip>.log` and `sanitizers-<ip>.log` into the evidence
directory. `run-scenarios.sh` writes per-scenario daemon logs, spool snapshots,
message rows, receiver/MQTT logs, and host `virsh` state, and exits non-zero if
any assertion fails.

### Environment overrides

| Variable | Meaning |
| --- | --- |
| `DTN_QEMU_WORK` | work directory (default `qemu/.work`) |
| `DTN_QEMU_KEY` | SSH private key (default `<work>/id_ed25519`) |
| `DTN_QEMU_POOL` | libvirt storage pool (default `default`) |
| `DTN_IMAGE_URL` | cloud image URL |
| `DTN_IMAGE_PATH` | use an already-downloaded image instead of downloading |
| `DTN_WITH_SECOND_EDGE=1` | provision and test `dtn-edge-02` |
| `DTN_SKIP_SANITIZERS=1` | skip the sanitizer build in `deploy.sh` |
| `DTN_QEMU_REMOVE_BASE=1` | also delete the shared base image in teardown |

## 4. Scenario details

### 4.1 Normal HTTP delivery

The daemon runs with the HTTP-only configuration, the backend receiver is up,
and five messages are submitted. Expected:

- all five rows are `SENT`;
- the backend log contains exactly five `RECEIVED id=...` lines;
- each row's `retry_count` is `0` or small and `last_error` is empty.

### 4.2 Backend outage and recovery

The receiver is stopped before submission. Expected:

- rows remain `PENDING`, never `SENT`;
- `retry_count` grows and `next_attempt_at` moves forward with exponential
  backoff;
- after the receiver restarts, all rows drain to `SENT` and the backend sees
  each id exactly once.

### 4.3 Graceful restart and pending recovery

One message is delivered, the receiver is stopped, two more are submitted, then
the daemon receives `SIGTERM`. Expected:

- exit status `0` and the Unix socket is removed;
- the two pending rows are still present in SQLite;
- after restart (receiver still down) they stay `PENDING`, proving recovery from
  the spool rather than process memory;
- after the receiver returns they become `SENT` exactly once;
- the already-`SENT` message is **not** re-sent.

### 4.4 Network interruption

An `iptables` rule on the edge drops outbound TCP to the backend port.
Expected: submissions stay `PENDING` while the rule exists, then drain once it
is removed. This differs from 4.2 because the receiver is still running; only
the path is blocked.

### 4.5 MQTT

Mosquitto and a subscriber run on the backend. Expected: messages reach `SENT`
only after a QoS 1 `PUBACK`, and the subscriber log contains the payloads.

### 4.6 Transport fallback

With both transports enabled and MQTT preferred, stopping Mosquitto must make
the daemon deliver over HTTP. With the priority reversed (`http,mqtt` positional
override) and the receiver stopped, delivery must fall back to MQTT. Both
directions are asserted against the backend logs.

### 4.7 Sanitizers

The full CTest suite runs in a Debug build with
`-DDTN_SANITIZE=address,undefined`. Any sanitizer report fails the scenario.
`ASAN_OPTIONS=detect_leaks=0` is used because the harness intentionally leaves
short-lived sockets and SQLite handles to process exit.

### 4.8 Second edge node (optional)

Two independent edge spools submit to the same backend. Expected: each node
delivers its own ids exactly once and neither touches the other's spool.

## 5. Manual spot checks

Inside the edge guest:

```sh
# Protocol v2 over the Unix socket.
python3 qemu/edge/dtnctl.py --socket "$HOME/run/dtn.sock" stats
python3 qemu/edge/dtnctl.py --socket "$HOME/run/dtn.sock" status --id m1
python3 qemu/edge/dtnctl.py --socket "$HOME/run/dtn.sock" failures --limit 10
python3 qemu/edge/dtnctl.py --socket "$HOME/run/dtn.sock" requeue --id m1

# Raw spool state.
python3 qemu/edge/dtn-sql.py \
  "SELECT status, COUNT(*) FROM messages GROUP BY status"
```

Inside the backend guest:

```sh
sudo systemctl status dtn-receiver --no-pager
tail -n 20 "$HOME/dtn-backend/receiver.log"
journalctl -u dtn-receiver -n 20 --no-pager
```

## 6. The ACK contract

The HTTP transport accepts a delivery only when the response is HTTP `200` or
`201` **and** the body is exactly:

```json
{"status": "ACK", "id": "<the id that was sent>"}
```

The fixture in `qemu/backend/receiver.py` implements this. A backend returning
`{"status": "received"}` is rejected, so messages stay `PENDING` and retry
forever. MQTT success is a matching QoS 1 `PUBACK`; TCP expects `ACK <id>`.

## 7. Crash recovery (manual extension)

The automated run covers graceful shutdown. To check power-loss behaviour,
`kill -9` the daemon while rows are pending, restart it, and confirm:

- every acknowledged submission is still in the spool (`synchronous=FULL`, WAL);
- forwarding resumes without duplicate intake;
- no row is lost.

Because delivery is at-least-once, a crash between a backend ACK and the local
`SENT` commit can cause one duplicate on the wire. That residual limitation is
documented in `README.md`.

## 8. Evidence to keep with the report

- host: `qemu-system-x86_64 --version`, `virsh version`, `uname -a`, `/dev/kvm`;
- guests: `uname -a`, `nproc`, `free -h`;
- build logs with the complete CTest summary and guarantee-test output;
- sanitizer CTest log;
- per-scenario daemon log, spool snapshot and message rows;
- backend receiver and MQTT subscriber logs;
- scenario PASS/FAIL summary.

## 9. Security notes for the fixture

The backend uses `allow_anonymous true` with TLS disabled so the scenarios stay
small. That is safe only inside the isolated libvirt NAT network. Production
deployments must enable TLS with certificate verification, use credentials, and
keep the Unix socket mode restrictive. See `README.md`.

---

## 10. Last execution result

**2026-12-08 — passed.**

- Host: QEMU 10.2.1, libvirt 12.0.0, Ubuntu 24.04 kernel, `/dev/kvm` available.
- Guests: Ubuntu 24.04 x86_64 cloud images, 2 vCPU / 2 GiB / 15 GiB overlay
  each: `dtn-edge-01` (`.101`), `dtn-backend-01` (`.102`), and
  `dtn-edge-02` (`.103`).
- In-guest build, both edge nodes: CMake Release, `9/9` CTest passed,
  `12/12` guarantee tests passed, and `--check-config` accepted every rendered
  configuration.
- Sanitizers: Debug build with `-DDTN_SANITIZE=address,undefined`, `9/9` CTest
  passed.
- Scenarios: **33 passed, 0 failed** — the seven two-VM scenarios plus the
  optional second edge node.
- Behaviour observed in the evidence:
  - messages stayed `PENDING` with retries during the receiver outage and the
    `iptables` cut, then drained to `SENT` after recovery;
  - `SIGTERM` exited `0`, removed the socket, and preserved pending rows;
  - after restart the pending rows resumed and already-`SENT` rows were not
    re-sent;
  - MQTT completed only after `PUBACK`;
  - fallback worked MQTT→HTTP and HTTP→MQTT;
  - both edge nodes delivered their own ids exactly once.
- Evidence directory: `qemu/.work/evidence/20261208-015244/`.

Re-run the same commands after changing the daemon; these results apply to the
working tree as of the date above, not to future revisions automatically.

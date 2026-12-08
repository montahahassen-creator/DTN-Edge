# Two-VM QEMU/KVM end-to-end test

This directory contains a reproducible, self-contained harness that runs the
DTN-Edge daemon on an **edge** VM and delivers messages to an **HTTP/MQTT
backend** VM over a real network. It is a test fixture, not production code.

The procedure is also summarised in [`../docs/QEMU_TESTING.md`](../docs/QEMU_TESTING.md).

**Last run:** 2026-12-08, three Ubuntu 24.04 guests, `33/33` scenario checks
passed (in-guest `9/9` CTest and `12/12` guarantees on both edge nodes,
ASan/UBSan `9/9`). Evidence was written to
`qemu/.work/evidence/20261208-015244/`.

## Prerequisites

On the host:

- `qemu-system-x86_64`, `qemu-img`, `virt-install`, `virsh` (libvirt)
- `xorriso` (used to build the cloud-init NoCloud seed ISO)
- `ssh`, `rsync`, `python3`
- the user must be in the `libvirt` group and the `default` NAT network must
  exist (it is created by the default libvirt install)
- `/dev/kvm` must be available for hardware acceleration

No `sudo` is required: storage volumes and domains are created through
`qemu:///system` with the invoking user's libvirt access.

## Network and nodes

| Node | Address | Role |
| --- | --- | --- |
| `dtn-edge-01` | `192.168.122.101` | runs `dtn_edge`, local app clients submit over the Unix socket |
| `dtn-backend-01` | `192.168.122.102` | HTTP receiver on `:8080`, Mosquitto on `:1883` |
| `dtn-edge-02` | `192.168.122.103` | optional second edge node (`DTN_WITH_SECOND_EDGE=1`) |

All nodes are Ubuntu 24.04 cloud images (2 vCPU, 2 GiB, 15 GiB disk) with
static addresses on libvirt's `default` NAT network. Each node has its own
SQLite spool; spools are never shared between hosts.

## Run

```bash
# 1. Download the cloud image (once), define and boot the VMs, wait for
#    cloud-init to install the build dependencies.
qemu/scripts/create-vms.sh

# 2. Sync the tree, build, run CTest + guarantees, build the sanitizer variant,
#    install the backend fixtures, render and validate configurations.
qemu/scripts/deploy.sh

# 3. Run the reliability scenarios and save evidence.
qemu/scripts/run-scenarios.sh

# 4. Optional: add and exercise a second edge node.
DTN_WITH_SECOND_EDGE=1 qemu/scripts/create-vms.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/deploy.sh
DTN_WITH_SECOND_EDGE=1 qemu/scripts/run-scenarios.sh

# 5. Remove domains and overlays (the shared base image is kept).
qemu/scripts/teardown.sh
```

First boot is slow because cloud-init upgrades the package index and installs
the compiler, CMake, SQLite, libcurl, OpenSSL, Python and the test tools.

## What the scenarios assert

`run-scenarios.sh` writes per-scenario evidence (daemon log, spool state,
message rows, receiver/MQTT logs, `virsh` state) under
`qemu/.work/evidence/<timestamp>/` and prints a PASS/FAIL summary.

1. **Normal HTTP** — 5 messages are accepted on the Unix socket, acknowledged
   by the backend, and transition `PENDING → SENT`.
2. **Backend outage and recovery** — with the receiver stopped, submissions stay
   `PENDING` and are retried with exponential backoff; they all drain after the
   receiver returns.
3. **Graceful restart** — `SIGTERM` exits 0, the socket is removed, unacknowledged
   rows survive in SQLite, and the restarted daemon delivers them exactly once
   without re-sending already-`SENT` messages.
4. **Network cut** — an `iptables` DROP rule on the edge blocks the backend port;
   messages stay `PENDING`, then drain when the rule is removed.
5. **MQTT** — 3 messages are delivered and acknowledged with QoS 1 `PUBACK`, and
   the backend subscriber observes the payloads.
6. **Transport fallback** — with MQTT down, HTTP takes over; with HTTP down (and
   priority reversed), MQTT takes over.
7. **Sanitizers** — the full CTest suite passes under ASan/UBSan in the edge VM.
8. **Second edge node** (optional) — two independent edge spools deliver to the
   same backend without sharing state.

## The ACK contract

The daemon only accepts an HTTP acknowledgement when the response is `200` or
`201` **and** the JSON body is exactly:

```json
{"status": "ACK", "id": "<the message id that was sent>"}
```

`qemu/backend/receiver.py` implements this contract. A receiver that returns
`{"status": "received"}` will leave every message `PENDING` and retry forever.
MQTT success is a matching QoS 1 `PUBACK`; TCP expects the line `ACK <id>`.

## Environment overrides

- `DTN_QEMU_WORK` — work directory (default `qemu/.work`)
- `DTN_QEMU_KEY` — SSH private key (default `<work>/id_ed25519`)
- `DTN_QEMU_POOL` — libvirt storage pool (default `default`)
- `DTN_IMAGE_URL` — cloud image URL
- `DTN_WITH_SECOND_EDGE=1` — provision and test `dtn-edge-02`
- `DTN_SKIP_SANITIZERS=1` — skip the sanitizer build in `deploy.sh`
- `DTN_QEMU_REMOVE_BASE=1` — also delete the shared base image in teardown

## Security notes for the fixture

- Mosquitto runs with `allow_anonymous true` on all interfaces and TLS is off in
  the rendered configurations. This is only acceptable inside the isolated
  libvirt NAT network used for the demonstration.
- The cloud-init users have passwordless `sudo`; the VMs are throwaway.
- The backend receiver is a test double, not a hardened service.

Production deployments must enable TLS, verify certificates, use credentials,
and keep the Unix socket mode restrictive (see the main `README.md`).

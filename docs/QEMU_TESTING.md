# QEMU End-to-End Validation Procedure

> **Status: documented, not executed in this environment.** The development
> container used to build and test this repository has no QEMU, no nested
> virtualization, and no Docker daemon. Everything below is the procedure to
> run on a Linux host that has `qemu-system-aarch64`, `cloud-init`, and
> internet access. Do **not** claim QEMU validation until this procedure has
> actually completed and its transcript is attached to the report.

The goal is to validate the daemon on an **aarch64 (Raspberry-Pi-class) Linux
guest**, not just on the build host, covering:

1. daemon boot/startup with a real config;
2. **multiple application processes** submitting concurrently;
3. a **network interruption** while messages are pending;
4. a **daemon restart** (graceful and crash) and **pending recovery**;
5. **graceful shutdown** with `SIGTERM` and preservation of pending work.

---

## 1. Host prerequisites

On the x86_64 host (Debian/Ubuntu):

```sh
sudo apt install -y qemu-system-arm qemu-utils cloud-image-utils \
    genisoimage openssh-client python3
```

Verify:

```sh
qemu-system-aarch64 --version
```

You also need an aarch64 Ubuntu/Debian cloud image. The examples below use the
Ubuntu 24.04 arm64 cloud image.

---

## 2. Build the aarch64 guest artifacts

The repository is built **inside the guest** so the binaries match the guest
architecture. Cross-compiling is possible but not required.

### 2.1 Create the cloud-init seed

`user-data.yaml`:

```yaml
#cloud-config
hostname: dtn-edge-qemu
users:
  - name: dtn
    sudo: ALL=(ALL) NOPASSWD:ALL
    shell: /bin/bash
    ssh_authorized_keys:
      - <PASTE-YOUR-PUBLIC-KEY>
package_update: true
packages:
  - build-essential
  - cmake
  - git
  - python3
  - libsqlite3-dev
  - libcurl4-openssl-dev
  - libssl-dev
  - rsync
runcmd:
  - systemctl enable --now ssh
```

Build the seed ISO:

```sh
cloud-localds seed.iso user-data.yaml
```

### 2.2 Launch the guest

```sh
# Download once (≈600 MB)
curl -LO https://cloud-images.ubuntu.com/noble/current/noble-server-cloudimg-arm64.img

# Work on a copy so the pristine image is reused between runs
cp noble-server-cloudimg-arm64.img dtn-guest.img
qemu-img resize dtn-guest.img 8G

qemu-system-aarch64 \
  -machine virt -cpu cortex-a72 -smp 2 -m 2048 \
  -nographic \
  -drive if=virtio,file=dtn-guest.img,format=qcow2 \
  -drive if=virtio,file=seed.iso,format=raw \
  -nic user,model=virtio-net-pci,hostfwd=tcp::2222-:22
```

Notes:

- `-nic user` gives the guest **SLIRP** networking: guest address
  `10.0.2.15`, host reachable at `10.0.2.2`, gateway/DNS at `10.0.2.3`.
- Because the host is `10.0.2.2` from inside the guest, a host-side fake
  upstream **must bind `0.0.0.0`** (or `10.0.2.2`), not only `127.0.0.1`, or
  the guest cannot reach it.
- Wait for cloud-init to finish, then SSH in:

```sh
ssh -p 2222 dtn@127.0.0.1
```

---

## 3. Transfer and build the repository in the guest

From the host, copy the working tree (respecting `.gitignore`-style excludes):

```sh
rsync -az --delete -e 'ssh -p 2222' \
  --exclude build --exclude .git \
  ./ dtn@127.0.0.1:/home/dtn/DTN-Edge/
```

In the guest:

```sh
cd /home/dtn/DTN-Edge
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
```

All tests must pass on aarch64 before the manual scenario. Record the CTest
summary in the report.

---

## 4. Configuration used for the scenario

Create `/home/dtn/dtn-test.yaml`:

```yaml
socket:
  path: /home/dtn/run/dtn.sock
  mode: "0660"
  max_clients: 64
  idle_timeout_ms: 5000
storage:
  path: /home/dtn/dtn-spool.db
  retention_success_seconds: 0
  retention_failed_seconds: 0
retry:
  max_attempts: 20
  initial_backoff_ms: 500
  max_backoff_ms: 5000
  jitter: 0.1
transports: [tcp]
tcp:
  enabled: true
  host: 10.0.2.2        # SLIRP host alias
  port: 19000
  timeout_seconds: 2
log:
  level: info
  output: stderr
```

Validate it:

```sh
./build/dtn_edge --check-config --config /home/dtn/dtn-test.yaml
```

---

## 5. Host-side fake upstream

Run this **on the host**, bound to all interfaces so the SLIRP guest can reach
it:

```python
# host_upstream.py
import json, socket, threading

HOST, PORT = "0.0.0.0", 19000
received = []

def handle(conn):
    with conn:
        buf = b""
        while True:
            chunk = conn.recv(4096)
            if not chunk:
                return
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                try:
                    msg = json.loads(line)
                except json.JSONDecodeError:
                    conn.sendall(b"ERR\n")
                    continue
                received.append(msg["id"])
                print("received", msg["id"], flush=True)
                conn.sendall(f"ACK {msg['id']}\n".encode())

srv = socket.socket()
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind((HOST, PORT))
srv.listen(64)
print(f"upstream on {HOST}:{PORT}", flush=True)
while True:
    conn, _ = srv.accept()
    threading.Thread(target=handle, args=(conn,), daemon=True).start()
```

```sh
python3 host_upstream.py | tee upstream.log
```

For the **network interruption** phase, stop this process (Ctrl-C) to simulate
the upstream disappearing, then restart it to simulate recovery.

---

## 6. Scenario A — startup and multiple concurrent applications

In the guest:

```sh
mkdir -p /home/dtn/run
./build/dtn_edge --config /home/dtn/dtn-test.yaml 2>daemon.log &
echo $! > daemon.pid

# Wait for the socket
for i in $(seq 1 50); do [ -S /home/dtn/run/dtn.sock ] && break; sleep 0.1; done
```

Start **multiple independent application processes** (use the shipped client
library or raw v2 lines). Example with 8 concurrent processes, 25 messages
each:

```sh
for proc in $(seq 1 8); do
  (
    python3 - "$proc" <<'PY' &
import json, socket, sys
proc = sys.argv[1]
sock = "/home/dtn/run/dtn.sock"
for i in range(25):
    mid = f"p{proc}-{i}"
    line = "DTN/2 " + json.dumps(
        {"cmd": "submit", "id": mid, "payload": f"reading-{mid}"}
    ) + "\n"
    with socket.socket(socket.AF_UNIX) as s:
        s.connect(sock)
        s.sendall(line.encode())
        reply = s.recv(4096).decode()
    assert '"ok":true' in reply, reply
print(f"process {proc} done")
PY
  )
done
wait
```

Record on the host (`upstream.log`) that all `8 × 25 = 200` ids arrive exactly
once. In the guest:

```sh
python3 - <<'PY'
import json, socket
def cmd(body):
    with socket.socket(socket.AF_UNIX) as s:
        s.connect("/home/dtn/run/dtn.sock")
        s.sendall(("DTN/2 " + json.dumps(body) + "\n").encode())
        return json.loads(s.recv(65536).decode()[len("DTN/2 "):])
print(cmd({"cmd": "stats"}))
PY
```

Expected: `total=200`, `sent=200`, `pending=0`, `failed=0` once drained.

---

## 7. Scenario B — network interruption and pending accumulation

1. Stop the host upstream (Ctrl-C). Confirm the guest sees a refused/unreachable
   TCP connection.
2. Submit another batch of messages, e.g. ids `outage-0..outage-49`.
3. Observe that they stay `PENDING` with growing `retry_count`:

```sh
python3 - <<'PY'
import json, socket, time
def cmd(body):
    with socket.socket(socket.AF_UNIX) as s:
        s.connect("/home/dtn/run/dtn.sock")
        s.sendall(("DTN/2 " + json.dumps(body) + "\n").encode())
        return json.loads(s.recv(65536).decode()[len("DTN/2 "):])
print(cmd({"cmd": "stats"}))
print(cmd({"cmd": "status", "id": "outage-0"}))
PY
```

Expected: `pending=50`; each status shows `retry_count` increasing and
`next_attempt_at` in the future; **no message is marked `SENT`**.

4. Restart the host upstream. Within the backoff window the 50 messages drain
   to `SENT`, each delivered exactly once.

---

## 8. Scenario C — graceful restart and pending recovery

1. While messages are still pending (upstream still down), send `SIGTERM`:

```sh
kill -TERM "$(cat daemon.pid)"
wait "$(cat daemon.pid)" 2>/dev/null
tail -n 5 daemon.log
```

Expected: the daemon logs a shutdown summary and exits `0` quickly; the socket
is removed; the spool still contains the pending rows.

2. Confirm no pending row was lost:

```sh
python3 - <<'PY'
import sqlite3
db = sqlite3.connect("/home/dtn/dtn-spool.db")
print(db.execute(
    "SELECT status, COUNT(*) FROM messages GROUP BY status").fetchall())
PY
```

3. Restart the daemon with the same config and start the upstream. The pending
   messages must be recovered and delivered exactly once; messages already
   `SENT` must **not** be re-sent. Cross-check `upstream.log`.

---

## 9. Scenario D — crash recovery

1. With pending messages and the upstream down, kill the daemon with
   `SIGKILL` (simulating power loss / `kill -9`).
2. Restart the daemon. Because commits use `synchronous=FULL` and `WAL`, all
   acknowledged submissions must still be present and must resume forwarding.
3. Confirm `retry_count` may have advanced but no message is lost or
   duplicated at intake.

---

## 10. Scenario E — dead letter and recovery

1. Run with a short budget for the test config (`max_attempts: 2`,
   `initial_backoff_ms: 200`).
2. Keep the upstream down; submit `dead-1`.
3. Wait for `FAILED`, then inspect and recover:

```sh
python3 - <<'PY'
import json, socket
def cmd(body):
    with socket.socket(socket.AF_UNIX) as s:
        s.connect("/home/dtn/run/dtn.sock")
        s.sendall(("DTN/2 " + json.dumps(body) + "\n").encode())
        return json.loads(s.recv(65536).decode()[len("DTN/2 "):])
print(cmd({"cmd": "failures", "limit": 10}))
print(cmd({"cmd": "requeue", "id": "dead-1"}))
PY
```

4. Bring the upstream back and confirm `dead-1` is delivered.

---

## 11. Scenario F — systemd unit (optional)

In the guest, install the configured binary and unit:

```sh
sudo cmake --install build --prefix /usr --strip
sudo install -d /etc/dtn-edge
sudo cp /home/dtn/dtn-test.yaml /etc/dtn-edge/config.yaml
sudo install -m644 packaging/dtn-edge.service /etc/systemd/system/
sudo useradd --system --home /var/lib/dtn-edge dtn-edge || true
sudo systemctl daemon-reload
sudo systemctl enable --now dtn-edge
systemctl status dtn-edge --no-pager
journalctl -u dtn-edge -n 30 --no-pager
```

Then repeat the graceful shutdown check:

```sh
sudo systemctl stop dtn-edge
journalctl -u dtn-edge -n 20 --no-pager
```

Expected: `SIGTERM`, clean exit, `Restart=on-failure` does not loop on a clean
stop, and pending rows survive.

---

## 12. Evidence to attach to the report

- Host: `qemu-system-aarch64 --version`, host `uname -a`.
- Guest: `uname -a`, `nproc`, `free -h`.
- Guest build: full `ctest` summary (all tests pass).
- `upstream.log` showing each batch delivered exactly once.
- `stats`/`status` snapshots during the outage and after recovery.
- `daemon.log` excerpts for graceful restart and crash recovery.
- `systemctl status`/`journalctl` excerpts if Scenario F was run.

Only after these are captured may the report state that QEMU end-to-end
validation passed.

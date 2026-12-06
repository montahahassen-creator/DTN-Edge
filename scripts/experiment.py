#!/usr/bin/env python3
"""Small repeatable outage experiment for the DTN-Edge evaluation section.

The script starts a real daemon with an empty spool, keeps the TCP upstream
down for an initial outage while messages are submitted, then brings the
upstream back. It samples the spool into a CSV file, waits until every message
is `SENT` (or `FAILED`), prints a summary and renders an SVG chart.

    python3 scripts/experiment.py --messages 30 --outage 2 --rate 20
    python3 scripts/experiment.py --daemon build/dtn_edge --keep

No third-party dependencies are required.
"""

import argparse
import csv
import json
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import metrics  # noqa: E402
import plot  # noqa: E402


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class AckUpstream:
    """TCP upstream that answers a valid `ACK <id>` for every message."""

    def __init__(self, port):
        self.port = port
        self.sock = None
        self.thread = None
        self.stop_event = threading.Event()
        self.lock = threading.Lock()
        self.received = []

    def start(self):
        self.stop_event.clear()
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", self.port))
        self.sock.listen(16)
        self.sock.settimeout(0.2)
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        self.stop_event.set()
        if self.sock is not None:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None
        if self.thread is not None:
            self.thread.join(timeout=5)
            self.thread = None

    def _serve(self):
        while not self.stop_event.is_set():
            try:
                connection, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            try:
                self._handle(connection)
            finally:
                connection.close()

    def _handle(self, connection):
        connection.settimeout(1.0)
        buffer = b""
        while not self.stop_event.is_set():
            try:
                chunk = connection.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            if not chunk:
                return

            buffer += chunk
            while b"\n" in buffer:
                line, buffer = buffer.split(b"\n", 1)
                try:
                    message = json.loads(line.decode("utf-8"))
                    message_id = message["id"]
                except (UnicodeDecodeError, json.JSONDecodeError, KeyError):
                    connection.sendall(b"ERR\n")
                    continue

                with self.lock:
                    self.received.append(message)
                connection.sendall(f"ACK {message_id}\n".encode("utf-8"))


class ExperimentDaemon:
    def __init__(self, binary, workdir, port):
        self.binary = binary
        self.workdir = workdir
        self.port = port
        self.socket_path = os.path.join(workdir, "dtn.sock")
        self.db_path = os.path.join(workdir, "spool.db")
        self.log_path = os.path.join(workdir, "daemon.log")
        self.process = None
        self.log = None

    def start(self):
        env = os.environ.copy()
        env.update({
            "DTN_EDGE_SOCKET": self.socket_path,
            "DTN_EDGE_DB_PATH": self.db_path,
            "DTN_EDGE_PROTOCOLS": "tcp",
            "DTN_EDGE_TCP_HOST": "127.0.0.1",
            "DTN_EDGE_TCP_PORT": str(self.port),
            "DTN_EDGE_MAX_RETRIES": "20",
            "DTN_EDGE_BACKOFF_MS": "250",
        })
        self.log = open(self.log_path, "wb")
        self.process = subprocess.Popen(
            [self.binary], env=env, stdout=self.log, stderr=subprocess.STDOUT
        )
        self.wait_ready()
        return self

    def wait_ready(self, timeout=10.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(
                    "daemon exited during startup; see " + self.log_path
                )
            try:
                if self.command({"cmd": "health"}, timeout=0.5).get("ok"):
                    return
            except (OSError, ValueError):
                pass
            time.sleep(0.05)
        raise RuntimeError("daemon did not become ready; see " + self.log_path)

    def command(self, body, timeout=3.0):
        request = b"DTN/2 " + json.dumps(body).encode("utf-8") + b"\n"
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(timeout)
            client.connect(self.socket_path)
            client.sendall(request)

            reply = b""
            while not reply.endswith(b"\n"):
                chunk = client.recv(4096)
                if not chunk:
                    break
                reply += chunk

        text = reply.decode("utf-8", errors="replace").strip()
        if not text.startswith("DTN/2 "):
            raise ValueError(f"unexpected reply: {text!r}")
        return json.loads(text[len("DTN/2 "):])

    def submit(self, message_id, payload, priority=0):
        reply = self.command({
            "cmd": "submit",
            "id": message_id,
            "priority": priority,
            "payload": payload,
        })
        if not reply.get("ok"):
            raise RuntimeError(f"submit failed: {reply}")

    def stop(self):
        if self.process is not None and self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        self.process = None
        if self.log is not None:
            self.log.close()
            self.log = None


def terminal_counts(db_path):
    with sqlite3.connect(db_path, timeout=5) as connection:
        return connection.execute(
            "SELECT "
            "COALESCE(SUM(status='SENT'), 0), "
            "COALESCE(SUM(status='FAILED'), 0), "
            "COALESCE(SUM(status='PENDING'), 0), "
            "COALESCE(SUM(retry_count), 0) "
            "FROM messages"
        ).fetchone()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--daemon", default="build/dtn_edge")
    parser.add_argument("--messages", type=int, default=30)
    parser.add_argument("--rate", type=float, default=20.0,
                        help="submissions per second (default: 20)")
    parser.add_argument("--outage", type=float, default=2.0,
                        help="seconds to keep the upstream down (default: 2)")
    parser.add_argument("--timeout", type=float, default=30.0,
                        help="maximum time to wait for the queue to drain")
    parser.add_argument("--interval", type=float, default=0.1,
                        help="sampling interval in seconds")
    parser.add_argument("--csv", default="metrics.csv")
    parser.add_argument("--svg", default=None,
                        help="SVG path (default: CSV name with .svg)")
    parser.add_argument("--keep", action="store_true",
                        help="keep the temporary work directory")
    parser.add_argument("--workdir", default=None,
                        help="explicit work directory (implies --keep)")
    args = parser.parse_args()

    binary = os.path.abspath(args.daemon)
    if not os.access(binary, os.X_OK):
        print(f"daemon binary is not executable: {binary}", file=sys.stderr)
        return 2
    if args.messages <= 0 or args.rate <= 0:
        print("--messages and --rate must be positive", file=sys.stderr)
        return 2

    keep = args.keep or bool(args.workdir)
    workdir = args.workdir or tempfile.mkdtemp(prefix="dtn-experiment-")
    os.makedirs(workdir, exist_ok=True)

    port = free_port()
    upstream = AckUpstream(port)
    daemon = ExperimentDaemon(binary, workdir, port)

    svg_path = args.svg or (os.path.splitext(args.csv)[0] + ".svg")
    submitted = []
    started = time.monotonic()
    outage_lifted = False

    try:
        daemon.start()
        print(
            f"daemon ready; submitting {args.messages} messages at "
            f"{args.rate:g}/s with a {args.outage:g}s outage"
        )

        with open(args.csv, "w", newline="", encoding="utf-8") as handle:
            writer = csv.writer(handle)
            writer.writerow(metrics.COLUMNS)
            last_sample = 0.0

            def maybe_sample(force=False):
                nonlocal last_sample
                now = time.monotonic()
                if force or now - last_sample >= args.interval:
                    metrics.sample(daemon.db_path, writer,
                                   started, now, now - started)
                    handle.flush()
                    last_sample = now

            maybe_sample(force=True)

            interval = 1.0 / args.rate
            for index in range(args.messages):
                message_id = f"exp-{index:04d}"
                daemon.submit(message_id, f"sensor={index}", priority=index % 3)
                submitted.append(message_id)

                elapsed = time.monotonic() - started
                if not outage_lifted and elapsed >= args.outage:
                    upstream.start()
                    outage_lifted = True
                    print(f"upstream is back after {elapsed:.2f}s")

                maybe_sample()
                next_submit = started + (index + 1) * interval
                while time.monotonic() < next_submit:
                    maybe_sample()
                    time.sleep(min(0.02, max(0.0, next_submit - time.monotonic())))

            if not outage_lifted:
                # Honour the full outage even when submissions finish early, so
                # the experiment really measures a queue draining after N s.
                while time.monotonic() - started < args.outage:
                    maybe_sample()
                    time.sleep(min(0.02, args.interval))
                upstream.start()
                outage_lifted = True
                print(f"upstream is back after {time.monotonic() - started:.2f}s")

            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                sent, failed, pending, _ = terminal_counts(daemon.db_path)
                maybe_sample()
                if sent + failed >= args.messages:
                    break
                time.sleep(0.05)
            maybe_sample(force=True)

        sent, failed, pending, retries = terminal_counts(daemon.db_path)
        elapsed = time.monotonic() - started
        ratio = 100.0 * sent / args.messages if args.messages else 0.0

        print()
        print(f"messages submitted : {args.messages}")
        print(f"SENT               : {sent}")
        print(f"FAILED             : {failed}")
        print(f"PENDING            : {pending}")
        print(f"delivery ratio     : {ratio:.1f}%")
        print(f"total retries      : {retries}")
        print(f"experiment time    : {elapsed:.2f}s")
        print(f"upstream received  : {len(upstream.received)}")
        print(f"metrics CSV        : {args.csv}")

        with open(args.csv, "r", newline="", encoding="utf-8") as handle:
            rows = plot.load_rows(args.csv)
        with open(svg_path, "w", encoding="utf-8") as handle:
            handle.write(plot.render_svg(
                rows,
                "DTN-Edge queue during a "
                f"{args.outage:g}s upstream outage",
            ))
        print(f"chart SVG          : {svg_path}")

        if keep:
            print(f"work directory     : {workdir}")
        return 0 if pending == 0 else 1
    finally:
        daemon.stop()
        upstream.stop()
        if not keep:
            shutil.rmtree(workdir, ignore_errors=True)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        raise SystemExit(130)

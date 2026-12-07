#!/usr/bin/env python3
"""End-to-end tests for the DTN-Edge reliability guarantees.

Each test starts the real daemon binary with a temporary SQLite spool and a
controllable fake TCP upstream. The tests cover:

  1. persist-before-ACK and automatic retry after an outage;
  2. no SENT before a valid ACK;
  3. a bad/rejected message cannot block the others;
  4. safe restart/resume without re-sending SENT rows;
  5. idempotent submissions (the same client id is stored once);
  6. shutdown does not hang behind an idle acquisition client;
  7. health/stats reporting for operators;
  8. application-level ACK (SENT -> DELIVERED) and terminal pruning;
  9. per-message exponential backoff and retry history;
 10. max attempts -> FAILED (dead letter), inspection, and requeue;
 11. concurrent submissions from many clients with unique ids;
 12. slow/idle clients not blocking other clients.

Run through CTest, or manually:

    python3 tests/test_guarantees.py --daemon build/dtn_edge
"""

import argparse
import json
import os
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time


class Failure(AssertionError):
    pass


def check(condition, message):
    if not condition:
        raise Failure(message)


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class FakeTcpUpstream:
    """Minimal raw-TCP upstream with reply policies for negative tests."""

    def __init__(self, port, policy="ack"):
        self.port = port
        self.policy = policy
        self.messages = []
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.sock = None
        self.thread = None

    def start(self):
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
        if self.thread is not None:
            self.thread.join(timeout=5)

    def received(self):
        with self.lock:
            return list(self.messages)

    def received_payloads(self):
        return [entry["payload"] for entry in self.received()]

    def _serve(self):
        while not self.stop_event.is_set():
            try:
                connection, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                return
            threading.Thread(
                target=self._handle, args=(connection,), daemon=True
            ).start()

    def _handle(self, connection):
        with connection:
            connection.settimeout(2.0)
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
                    self._process(connection, line)

    def _process(self, connection, line):
        try:
            message = json.loads(line.decode("utf-8"))
            message_id = message["id"]
        except (UnicodeDecodeError, json.JSONDecodeError, KeyError):
            connection.sendall(b"ERR\n")
            return

        with self.lock:
            self.messages.append(message)

        if self.policy == "wrong-ack":
            reply = f"ACK wrong-{message_id}\n"
        elif self.policy == "reject-poison" and message["payload"].startswith("poison"):
            reply = "ERR\n"
        elif self.policy == "reject":
            reply = "ERR\n"
        else:
            reply = f"ACK {message_id}\n"

        try:
            connection.sendall(reply.encode("utf-8"))
        except OSError:
            return


class Daemon:
    def __init__(self, binary, workdir, db_path, socket_path, tcp_port,
                 max_retries=5, backoff_ms=50, max_backoff_ms=None,
                 jitter=0.0, idle_timeout_ms=None, protocols="tcp"):
        self.binary = binary
        self.workdir = workdir
        self.db_path = db_path
        self.socket_path = socket_path
        self.tcp_port = tcp_port
        self.max_retries = max_retries
        self.backoff_ms = backoff_ms
        self.max_backoff_ms = max_backoff_ms
        self.jitter = jitter
        self.idle_timeout_ms = idle_timeout_ms
        self.protocols = protocols
        self.process = None
        self.log_path = os.path.join(workdir, "daemon.log")

    def env(self):
        env = os.environ.copy()
        env.update({
            "DTN_EDGE_SOCKET": self.socket_path,
            "DTN_EDGE_DB_PATH": self.db_path,
            "DTN_EDGE_PROTOCOLS": self.protocols,
            "DTN_EDGE_TCP_HOST": "127.0.0.1",
            "DTN_EDGE_TCP_PORT": str(self.tcp_port),
            "DTN_EDGE_MAX_RETRIES": str(self.max_retries),
            "DTN_EDGE_BACKOFF_MS": str(self.backoff_ms),
            "DTN_EDGE_RETRY_JITTER": str(self.jitter),
        })
        if self.max_backoff_ms is not None:
            env["DTN_EDGE_MAX_BACKOFF_MS"] = str(self.max_backoff_ms)
        if self.idle_timeout_ms is not None:
            env["DTN_EDGE_IDLE_TIMEOUT_MS"] = str(self.idle_timeout_ms)
        return env

    def start(self):
        self.log = open(self.log_path, "ab")
        self.process = subprocess.Popen(
            [self.binary],
            env=self.env(),
            stdout=self.log,
            stderr=subprocess.STDOUT,
        )
        self.wait_ready()
        return self

    def wait_ready(self, timeout=10.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise Failure(
                    "daemon exited during startup:\n" + self.logs()
                )
            if os.path.exists(self.socket_path):
                try:
                    reply = self.command({"cmd": "health"}, timeout=0.5)
                    if reply.get("ok"):
                        return
                except (OSError, Failure):
                    pass
            time.sleep(0.05)
        raise Failure("daemon did not become ready:\n" + self.logs())

    def command(self, body, timeout=3.0):
        line = b"DTN/2 " + json.dumps(body).encode("utf-8") + b"\n"

        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(timeout)
            client.connect(self.socket_path)
            client.sendall(line)

            reply = b""
            while not reply.endswith(b"\n"):
                chunk = client.recv(4096)
                if not chunk:
                    break
                reply += chunk

        text = reply.decode("utf-8", errors="replace").strip()
        if not text.startswith("DTN/2 "):
            raise Failure(f"unexpected v2 reply: {text!r}")
        return json.loads(text[len("DTN/2 "):])

    def send_raw(self, payload, timeout=3.0):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(timeout)
            client.connect(self.socket_path)
            client.sendall(payload.encode("utf-8") + b"\n")
            return client.recv(256).decode("utf-8", errors="replace").strip()

    def stop(self, timeout=5.0):
        if self.process is None:
            return
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
                raise Failure("daemon did not stop within 5 s:\n" + self.logs())
        check(self.process.returncode == 0,
              f"daemon exited with {self.process.returncode}:\n{self.logs()}")
        self.process = None
        if hasattr(self, "log"):
            self.log.close()

    def logs(self):
        try:
            with open(self.log_path, "r", encoding="utf-8", errors="replace") as f:
                return f.read()[-4000:]
        except OSError:
            return "<no daemon log>"

    def status(self, message_id):
        reply = self.command({"cmd": "status", "id": message_id})
        check(reply.get("ok"), f"status({message_id}) failed: {reply}")
        return reply["status"]

    def submit(self, payload, message_id=None, priority=0):
        body = {"cmd": "submit", "payload": payload, "priority": priority}
        if message_id is not None:
            body["id"] = message_id
        reply = self.command(body)
        check(reply.get("ok"), f"submit({message_id}) failed: {reply}")
        return reply


def db_rows(db_path):
    with sqlite3.connect(db_path, timeout=5) as db:
        db.row_factory = sqlite3.Row
        return [dict(row) for row in db.execute(
            "SELECT id, payload, status, retry_count, last_error, "
            "next_attempt_at, retry_history, terminal_at, failed_at "
            "FROM messages"
        ).fetchall()]


def db_row(db_path, message_id):
    for row in db_rows(db_path):
        if row["id"] == message_id:
            return row
    return None


def wait_until(predicate, description, timeout=15.0, interval=0.05):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = predicate()
        if last:
            return last
        time.sleep(interval)
    raise Failure(f"timed out waiting for {description} (last={last!r})")


def wait_all_status(db_path, message_ids, expected, timeout=20.0):
    def ready():
        rows = {row["id"]: row["status"] for row in db_rows(db_path)}
        return all(rows.get(mid) == expected for mid in message_ids)

    wait_until(ready, f"{message_ids} to be {expected}", timeout=timeout)


def make_workdir():
    return tempfile.mkdtemp(prefix="dtn-guarantees-")


def start_daemon(binary, workdir, tcp_port, **kwargs):
    return Daemon(
        binary=binary,
        workdir=workdir,
        db_path=os.path.join(workdir, "spool.db"),
        socket_path=os.path.join(workdir, "dtn.sock"),
        tcp_port=tcp_port,
        **kwargs,
    ).start()


# ---------------------------------------------------------------------------
# Guarantee tests
# ---------------------------------------------------------------------------

def test_persist_then_retry_after_outage(binary):
    """Stored on disk before the ACK, then forwarded once upstream returns."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=20)

    try:
        ids = []
        for index in range(3):
            message_id = f"outage-{index}"
            reply = daemon.submit(f"reading-{index}", message_id)
            check(reply["status"] == "PENDING",
                  f"message {message_id} should be PENDING at intake: {reply}")
            ids.append(message_id)

        # The ACKs were already returned, so everything must be on disk while
        # the upstream is still down.
        rows = db_rows(daemon.db_path)
        check(len(rows) == 3, f"expected 3 stored messages, got {len(rows)}")
        check(all(row["status"] == "PENDING" for row in rows),
              f"messages should be PENDING during the outage: {rows}")

        upstream = FakeTcpUpstream(port).start()
        try:
            wait_all_status(daemon.db_path, ids, "SENT")
            wait_until(lambda: len(upstream.received()) >= 3,
                       "the upstream to receive all messages")
        finally:
            upstream.stop()

        payloads = upstream.received_payloads()
        for index in range(3):
            check(payloads.count(f"reading-{index}") == 1,
                  f"reading-{index} delivered {payloads.count(f'reading-{index}')} times")
    finally:
        daemon.stop()


def test_no_sent_without_valid_ack(binary):
    """A mismatched ACK id must never move a message to SENT."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=50, backoff_ms=50)
    upstream = FakeTcpUpstream(port, policy="wrong-ack").start()

    try:
        message_id = "wrong-ack"
        daemon.submit("needs-a-real-ack", message_id)

        wait_until(
            lambda: (db_row(daemon.db_path, message_id) or {}).get("retry_count", 0) >= 1,
            "the daemon to reject the wrong ACK",
        )

        row = db_row(daemon.db_path, message_id)
        check(row is not None, "message disappeared")
        check(row["status"] == "PENDING",
              f"message became {row['status']} after a wrong ACK: {row}")
        check(upstream.received_payloads().count("needs-a-real-ack") >= 1,
              "upstream never saw the message")
    finally:
        upstream.stop()
        daemon.stop()


def test_bad_message_does_not_block_others(binary):
    """A message the upstream rejects must not stall a good neighbour."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=2, backoff_ms=50)
    upstream = FakeTcpUpstream(port, policy="reject-poison").start()

    try:
        daemon.submit("poison", "poison-1")
        daemon.submit("healthy", "healthy-1")

        wait_all_status(daemon.db_path, ["healthy-1"], "SENT", timeout=15)
        check(upstream.received_payloads().count("healthy") == 1,
              "the healthy message was not delivered once")

        poison = db_row(daemon.db_path, "poison-1")
        check(poison is not None and poison["status"] != "SENT",
              f"poison message must not be SENT: {poison}")
    finally:
        upstream.stop()
        daemon.stop()


def test_restart_resume_exactly_once(binary):
    """A graceful restart resumes pending messages without re-sending sent ones."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=20)
    ids = ["restart-0", "restart-1"]

    try:
        for index, message_id in enumerate(ids):
            daemon.submit(f"restart-payload-{index}", message_id)
        wait_all_status(daemon.db_path, ids, "PENDING", timeout=5)
    finally:
        daemon.stop()

    # Same database and socket, fresh process: the spool must survive.
    daemon = start_daemon(binary, workdir, port, max_retries=20)
    upstream = FakeTcpUpstream(port).start()

    try:
        wait_all_status(daemon.db_path, ids, "SENT", timeout=20)
        wait_until(lambda: len(upstream.received()) >= 2,
                   "the restarted daemon to forward both messages")

        payloads = upstream.received_payloads()
        for index in range(2):
            payload = f"restart-payload-{index}"
            check(payloads.count(payload) == 1,
                  f"{payload} was forwarded {payloads.count(payload)} times")
    finally:
        upstream.stop()
        daemon.stop()


def test_idempotent_submission(binary):
    """The same client id is stored once and reported as duplicate."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port)

    try:
        first = daemon.submit("same-reading", "dedup-1")
        second = daemon.submit("same-reading", "dedup-1")

        check(first["duplicate"] is False,
              f"first submission reported duplicate: {first}")
        check(second["duplicate"] is True,
              f"second submission was not deduplicated: {second}")
        check(second["id"] == "dedup-1", f"unexpected id: {second}")

        rows = [row for row in db_rows(daemon.db_path) if row["id"] == "dedup-1"]
        check(len(rows) == 1, f"expected one stored copy, got {rows}")

        stats = daemon.command({"cmd": "stats"})
        check(stats.get("ok"), f"stats failed: {stats}")
        check(stats["total"] == 1, f"stats total should be 1: {stats}")
    finally:
        daemon.stop()


def test_shutdown_with_idle_client(binary):
    """SIGTERM must interrupt a blocked client read instead of hanging."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port)

    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        client.connect(daemon.socket_path)
        # Deliberately send nothing: the daemon is blocked reading this client.
        time.sleep(0.3)

        started = time.monotonic()
        daemon.process.send_signal(signal.SIGTERM)
        try:
            daemon.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            daemon.process.kill()
            daemon.process.wait(timeout=5)
            raise Failure("daemon hung on shutdown behind an idle client")

        elapsed = time.monotonic() - started
        check(elapsed < 3.0, f"shutdown took {elapsed:.2f} s")
        check(daemon.process.returncode == 0,
              f"daemon exited with {daemon.process.returncode}")
    finally:
        client.close()
        if daemon.process is not None and daemon.process.poll() is None:
            daemon.stop()
        else:
            daemon.process = None
            if hasattr(daemon, "log"):
                daemon.log.close()


def test_health_and_stats(binary):
    """The v2 health/stats commands report the live spool counters."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port)

    try:
        daemon.submit("metric-one", "metric-1")
        daemon.submit("metric-two", "metric-2")

        health = daemon.command({"cmd": "health"})
        check(health.get("ok"), f"health failed: {health}")
        check(health.get("storage") is True, f"storage unhealthy: {health}")
        check(health.get("links") == ["tcp"], f"unexpected links: {health}")

        stats = daemon.command({"cmd": "stats"})
        check(stats.get("ok"), f"stats failed: {stats}")
        check(stats["total"] == 2, f"unexpected total: {stats}")
        check(stats["pending"] >= 0 and stats["sent"] >= 0,
              f"invalid counters: {stats}")
    finally:
        daemon.stop()


def test_application_ack_and_prune(binary):
    """v2 ack moves SENT -> DELIVERED idempotently; prune drops only terminal rows."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=20)

    try:
        # With no upstream a message stays PENDING; ack must refuse it.
        daemon.submit("ack-payload", "ack-1")

        not_sent = daemon.command({"cmd": "ack", "id": "ack-1"})
        check(not_sent.get("ok") is False and not_sent.get("error") == "not_sent",
              f"ack accepted a PENDING message: {not_sent}")

        unknown = daemon.command({"cmd": "ack", "id": "does-not-exist"})
        check(unknown.get("ok") is False and unknown.get("error") == "not_found",
              f"ack accepted an unknown id: {unknown}")

        upstream = FakeTcpUpstream(port).start()
        try:
            wait_all_status(daemon.db_path, ["ack-1"], "SENT")

            first = daemon.command({"cmd": "ack", "id": "ack-1"})
            check(first.get("ok") is True and first.get("status") == "DELIVERED",
                  f"ack did not deliver: {first}")
            check(first.get("duplicate") is False, f"first ack marked duplicate: {first}")

            second = daemon.command({"cmd": "ack", "id": "ack-1"})
            check(second.get("ok") is True and second.get("duplicate") is True,
                  f"ack is not idempotent: {second}")

            stats = daemon.command({"cmd": "stats"})
            check(stats.get("delivered") == 1, f"delivered counter wrong: {stats}")

            # success_age=1 only removes SENT/DELIVERED rows older than 1 s.
            # created_at has whole-second resolution, so wait past the boundary.
            time.sleep(2.2)
            pruned = daemon.command({"cmd": "prune", "success_age": 1})
            check(pruned.get("ok") is True, f"prune failed: {pruned}")
            check(pruned.get("delivered") == 1 and pruned.get("deleted") == 1,
                  f"prune counters wrong: {pruned}")

            check(db_row(daemon.db_path, "ack-1") is None,
                  "DELIVERED row survived prune")

            # The counters must reflect the deletion.
            after = daemon.command({"cmd": "stats"})
            check(after.get("total") == 0, f"stats not updated after prune: {after}")
        finally:
            upstream.stop()
    finally:
        daemon.stop()


def test_per_message_backoff_isolation(binary):
    """A backed-off message records a schedule/history and does not block fresh work."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(
        binary, workdir, port,
        max_retries=20, backoff_ms=400, max_backoff_ms=400,
    )
    upstream = FakeTcpUpstream(port, policy="reject-poison").start()

    try:
        daemon.submit("poison-backoff", "backoff-1")
        daemon.submit("healthy-backoff", "backoff-healthy")

        # The healthy message must be delivered even while the poison message
        # is waiting for its next scheduled attempt.
        wait_all_status(daemon.db_path, ["backoff-healthy"], "SENT", timeout=10)

        wait_until(
            lambda: (db_row(daemon.db_path, "backoff-1") or {}).get(
                "retry_count", 0) >= 1,
            "the poison message to be retried",
        )

        row = db_row(daemon.db_path, "backoff-1")
        check(row is not None, "backoff message disappeared")
        check(row["status"] == "PENDING",
              f"backed-off message is not PENDING: {row}")
        check(row["retry_history"] not in (None, ""),
              f"retry history was not recorded: {row}")
        check(row["last_error"] not in (None, ""),
              f"failure reason was not recorded: {row}")
        check(row["next_attempt_at"] > 0,
              f"next_attempt_at was not scheduled: {row}")

        # A single message's backoff must never delay independent work.
        start = time.monotonic()
        daemon.submit("fresh-while-backoff", "backoff-fresh")
        wait_all_status(daemon.db_path, ["backoff-fresh"], "SENT", timeout=5)
        elapsed = time.monotonic() - start
        check(elapsed < 5.0,
              f"fresh message was delayed by another message's backoff: {elapsed:.2f} s")
    finally:
        upstream.stop()
        daemon.stop()


def test_max_attempts_dead_letter(binary):
    """After max_attempts failures a message becomes FAILED and can be inspected."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(
        binary, workdir, port,
        max_retries=2, backoff_ms=20, max_backoff_ms=20,
    )
    upstream = FakeTcpUpstream(port, policy="reject").start()

    try:
        daemon.submit("never-accepted", "dead-1")
        wait_all_status(daemon.db_path, ["dead-1"], "FAILED", timeout=15)

        row = db_row(daemon.db_path, "dead-1")
        check(row is not None, "dead letter disappeared")
        check(row["retry_count"] == 2,
              f"expected exactly max_attempts attempts, got {row}")
        check(row["terminal_at"] > 0 and row["failed_at"] > 0,
              f"terminal timestamps missing: {row}")
        check("no transport confirmed the ACK" in (row["last_error"] or ""),
              f"last_error does not explain the failure: {row}")
        check(row["retry_history"] not in (None, ""),
              f"failure history missing: {row}")

        failures = daemon.command({"cmd": "failures"})
        check(failures.get("ok") is True, f"failures failed: {failures}")
        check(failures.get("count") == 1,
              f"dead letter not listed: {failures}")
        check(failures["failures"][0]["id"] == "dead-1",
              f"unexpected dead letter: {failures}")
        check(failures["failures"][0]["retry_history"] not in (None, ""),
              f"dead letter history missing over the wire: {failures}")

        # requeue is the operator recovery path for a dead letter.
        recovered = daemon.command({"cmd": "requeue", "id": "dead-1"})
        check(recovered.get("ok") is True,
              f"requeue failed: {recovered}")
        check(recovered.get("status") == "PENDING",
              f"requeue did not return the message to PENDING: {recovered}")

        # Requeuing a message that is not FAILED is rejected clearly.
        daemon.submit("still-pending", "pending-1")
        not_failed = daemon.command({"cmd": "requeue", "id": "pending-1"})
        check(not_failed.get("ok") is False and
              not_failed.get("error") == "not_failed",
              f"requeue accepted a pending message: {not_failed}")

        missing = daemon.command({"cmd": "requeue", "id": "nope"})
        check(missing.get("ok") is False and missing.get("error") == "not_found",
              f"requeue accepted an unknown id: {missing}")

        # requeue all is the bulk recovery path.
        daemon.submit("dead-two", "dead-2")
        wait_all_status(daemon.db_path, ["dead-2"], "FAILED", timeout=15)
        bulk = daemon.command({"cmd": "requeue", "all": True})
        check(bulk.get("ok") is True and bulk.get("requeued", 0) >= 1,
              f"requeue all failed: {bulk}")
    finally:
        upstream.stop()
        daemon.stop()


def test_concurrent_submissions(binary):
    """Many simultaneous clients store exactly one unique row each."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, max_retries=20)

    try:
        count = 32
        results = {}
        lock = threading.Lock()

        def submit(index):
            try:
                reply = daemon.command(
                    {"cmd": "submit", "payload": f"concurrent-{index}",
                     "id": f"concurrent-{index}"},
                    timeout=5.0,
                )
            except Exception as exc:  # noqa: BLE001 - reported below
                with lock:
                    results[index] = ("error", str(exc))
                return
            with lock:
                results[index] = ("ok", reply)

        threads = [
            threading.Thread(target=submit, args=(index,), daemon=True)
            for index in range(count)
        ]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=10)

        check(len(results) == count,
              f"only {len(results)}/{count} submissions completed")
        ids = set()
        for index in range(count):
            outcome, value = results[index]
            check(outcome == "ok", f"submission {index} failed: {value}")
            check(value.get("ok") is True,
                  f"submission {index} not accepted: {value}")
            check(value.get("duplicate") is False,
                  f"submission {index} reported duplicate: {value}")
            ids.add(value["id"])
        check(len(ids) == count, f"ids were not unique: {len(ids)}/{count}")

        stats = daemon.command({"cmd": "stats"})
        check(stats.get("total") == count,
              f"expected {count} stored messages, got {stats}")
    finally:
        daemon.stop()


def test_slow_client_isolation(binary):
    """An idle client is disconnected and never blocks other clients."""
    workdir = make_workdir()
    port = free_port()
    daemon = start_daemon(binary, workdir, port, idle_timeout_ms=500)

    idle = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        idle.connect(daemon.socket_path)
        # Send nothing: the daemon must time this client out, not block on it.
        time.sleep(0.2)

        for index in range(5):
            reply = daemon.command(
                {"cmd": "submit", "payload": f"while-idle-{index}",
                 "id": f"while-idle-{index}"},
                timeout=3.0,
            )
            check(reply.get("ok") is True,
                  f"submission blocked by idle client: {reply}")

        # The idle connection should be closed by the daemon.
        idle.settimeout(3.0)
        closed = False
        try:
            while True:
                chunk = idle.recv(256)
                if not chunk:
                    closed = True
                    break
        except socket.timeout:
            pass
        except OSError:
            closed = True
        check(closed, "idle client was not disconnected after the idle timeout")
    finally:
        idle.close()
        daemon.stop()


TESTS = [
    test_persist_then_retry_after_outage,
    test_no_sent_without_valid_ack,
    test_bad_message_does_not_block_others,
    test_restart_resume_exactly_once,
    test_idempotent_submission,
    test_shutdown_with_idle_client,
    test_health_and_stats,
    test_application_ack_and_prune,
    test_per_message_backoff_isolation,
    test_max_attempts_dead_letter,
    test_concurrent_submissions,
    test_slow_client_isolation,
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--daemon", required=True,
                        help="path to the dtn_edge daemon binary")
    parser.add_argument("--root", default=None,
                        help="repository root (accepted for CTest symmetry)")
    args = parser.parse_args()

    binary = os.path.abspath(args.daemon)
    if not os.access(binary, os.X_OK):
        print(f"daemon binary is not executable: {binary}", file=sys.stderr)
        return 2

    failures = 0
    for test in TESTS:
        name = test.__name__
        try:
            test(binary)
        except Failure as exc:
            failures += 1
            print(f"FAIL {name}: {exc}", file=sys.stderr)
        except Exception as exc:  # noqa: BLE001 - surface unexpected errors
            failures += 1
            print(f"ERROR {name}: {type(exc).__name__}: {exc}", file=sys.stderr)
        else:
            print(f"PASS {name}")

    if failures:
        print(f"\n{failures} guarantee test(s) failed", file=sys.stderr)
        return 1

    print(f"\nall {len(TESTS)} guarantee tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Small DTN-Edge protocol v2 client for the QEMU scenarios.

One request per Unix-socket connection, newline framed, exactly as the daemon
implements it. Examples::

    ./dtnctl.py --socket ~/run/dtn.sock submit --id m1 --payload hello
    ./dtnctl.py --socket ~/run/dtn.sock status --id m1
    ./dtnctl.py --socket ~/run/dtn.sock stats
    ./dtnctl.py --socket ~/run/dtn.sock failures --limit 10
    ./dtnctl.py --socket ~/run/dtn.sock requeue --id m1

The process exits 1 when the daemon returns ``"ok": false``.
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import sys

DEFAULT_SOCKET = "/run/dtn-edge/dtn.sock"


def rpc(socket_path: str, body: dict) -> dict:
    request = ("DTN/2 " + json.dumps(body, separators=(",", ":")) + "\n").encode()
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(20)
        sock.connect(socket_path)
        sock.sendall(request)

        chunks = []
        while True:
            chunk = sock.recv(65536)
            if not chunk:
                break
            chunks.append(chunk)
            if chunk.endswith(b"\n"):
                break

    raw = b"".join(chunks).decode("utf-8", "replace").strip()
    prefix = "DTN/2 "
    if not raw.startswith(prefix):
        raise SystemExit(f"unexpected daemon reply: {raw!r}")
    return json.loads(raw[len(prefix):])


def add_common(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--socket",
        default=os.environ.get("DTN_EDGE_SOCKET", DEFAULT_SOCKET),
        help="Unix socket path (default: %(default)s)",
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    add_common(parser)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_submit = sub.add_parser("submit")
    p_submit.add_argument("--id", required=True)
    p_submit.add_argument("--payload", required=True)
    p_submit.add_argument("--priority", type=int, default=0)

    p_status = sub.add_parser("status")
    p_status.add_argument("--id", required=True)

    p_ack = sub.add_parser("ack")
    p_ack.add_argument("--id", required=True)

    sub.add_parser("health")
    sub.add_parser("stats")

    p_failures = sub.add_parser("failures")
    p_failures.add_argument("--limit", type=int, default=100)

    p_requeue = sub.add_parser("requeue")
    p_requeue.add_argument("--id")
    p_requeue.add_argument("--all", action="store_true")

    p_prune = sub.add_parser("prune")
    p_prune.add_argument("--success-age", type=int, required=True)
    p_prune.add_argument("--failed-age", type=int, required=True)
    p_prune.add_argument("--vacuum", action="store_true")

    args = parser.parse_args()

    if args.cmd == "submit":
        body = {
            "cmd": "submit",
            "id": args.id,
            "payload": args.payload,
            "priority": args.priority,
        }
    elif args.cmd == "status":
        body = {"cmd": "status", "id": args.id}
    elif args.cmd == "ack":
        body = {"cmd": "ack", "id": args.id}
    elif args.cmd == "health":
        body = {"cmd": "health"}
    elif args.cmd == "stats":
        body = {"cmd": "stats"}
    elif args.cmd == "failures":
        body = {"cmd": "failures", "limit": args.limit}
    elif args.cmd == "requeue":
        body = {"cmd": "requeue"}
        if args.all:
            body["all"] = True
        elif args.id:
            body["id"] = args.id
        else:
            parser.error("requeue requires --id or --all")
    elif args.cmd == "prune":
        body = {
            "cmd": "prune",
            "success_age": args.success_age,
            "failed_age": args.failed_age,
            "vacuum": args.vacuum,
        }
    else:  # pragma: no cover - argparse guards this
        parser.error("unknown command")

    response = rpc(args.socket, body)
    print(json.dumps(response, indent=2, sort_keys=True))
    return 0 if response.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())

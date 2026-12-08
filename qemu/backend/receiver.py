#!/usr/bin/env python3
"""Minimal HTTP backend for the DTN-Edge two-VM test.

The daemon only accepts a transport acknowledgement when the HTTP response is
2xx *and* the body is JSON of the form::

    {"status": "ACK", "id": "<the exact message id>"}

See ``src/http_manager.cpp``. A generic ``{"status":"received"}`` response is
rejected, the message stays ``PENDING``, and the daemon retries it forever.
This fixture implements the real contract on purpose.

Run it on the backend VM:

    python3 receiver.py --host 0.0.0.0 --port 8080

It writes one line per accepted message to stdout, which under systemd goes to
``journalctl -u dtn-receiver`` or to an append log file.
"""

from __future__ import annotations

import argparse
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "DTNBackend/1.0"

    def _send_json(self, code: int, obj: dict) -> None:
        body = json.dumps(obj).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:  # noqa: N802 (http.server API)
        if self.path in ("/health", "/healthz"):
            self._send_json(200, {"status": "ok"})
        else:
            self._send_json(404, {"status": "not_found"})

    def do_POST(self) -> None:  # noqa: N802 (http.server API)
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            self._send_json(400, {"status": "invalid_length"})
            return

        raw = self.rfile.read(length)
        try:
            message = json.loads(raw)
        except json.JSONDecodeError:
            self._send_json(400, {"status": "invalid_json"})
            return

        message_id = message.get("id")
        if not isinstance(message_id, str) or not message_id:
            self._send_json(400, {"status": "missing_id"})
            return

        # Evidence line: one per successfully acknowledged transport delivery.
        print(
            "RECEIVED id={} priority={} payload={!r}".format(
                message_id, message.get("priority"), message.get("payload")
            ),
            flush=True,
        )

        # The exact ACK contract expected by src/http_manager.cpp.
        self._send_json(200, {"status": "ACK", "id": message_id})

    def log_message(self, fmt: str, *args) -> None:
        # Keep transport noise out of the evidence log.
        print("http: " + (fmt % args), flush=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8080)
    args = parser.parse_args()

    server = ThreadingHTTPServer((args.host, args.port), Handler)
    print(
        f"DTN backend listening on http://{args.host}:{args.port}",
        flush=True,
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()

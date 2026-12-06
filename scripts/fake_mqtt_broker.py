#!/usr/bin/env python3
"""Minimal MQTT 3.1.1 broker used by the DTN-Edge demo and manual tests.

Supports exactly what the DTN-Edge MQTT transport needs:
CONNECT -> CONNACK, PUBLISH (QoS 1) -> PUBACK, DISCONNECT.
"""

import argparse
import socket


def recv_exact(conn, n):
    data = b""
    while len(data) < n:
        chunk = conn.recv(n - len(data))
        if not chunk:
            return None
        data += chunk
    return data


def recv_remaining_length(conn):
    value, multiplier = 0, 1
    while True:
        raw = recv_exact(conn, 1)
        if raw is None:
            return None
        byte = raw[0]
        value += (byte & 0x7F) * multiplier
        if not (byte & 0x80):
            return value
        multiplier *= 128


def handle(conn):
    while True:
        header = recv_exact(conn, 1)
        if header is None:
            return
        ptype = header[0]
        remaining = recv_remaining_length(conn)
        if remaining is None:
            return
        body = recv_exact(conn, remaining) if remaining else b""

        if ptype == 0x10:  # CONNECT
            conn.sendall(b"\x20\x02\x00\x00")  # CONNACK accepted
            print("CONNECT -> CONNACK", flush=True)
        elif ptype == 0x32:  # PUBLISH QoS 1
            topic_length = (body[0] << 8) | body[1]
            topic = body[2:2 + topic_length].decode(errors="replace")
            packet_id = body[2 + topic_length:4 + topic_length]
            payload = body[4 + topic_length:].decode(errors="replace")
            print(f"PUBLISH topic={topic} payload={payload}", flush=True)
            conn.sendall(b"\x40\x02" + packet_id)  # PUBACK
        elif ptype == 0xE0:  # DISCONNECT
            return


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=1883)
    args = parser.parse_args()

    server = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind((args.host, args.port))
    server.listen(8)
    print(f"fake MQTT broker on {args.host}:{args.port}", flush=True)

    while True:
        conn, _ = server.accept()
        with conn:
            handle(conn)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Send one message to the DTN-Edge Unix socket and print the reply."""

import argparse
import socket


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("payload")
    parser.add_argument("--socket", default="/tmp/dtn_edge.sock")
    args = parser.parse_args()

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.connect(args.socket)
        client.sendall(args.payload.encode() + b"\n")
        reply = client.recv(64).decode(errors="replace").strip()

    print(f"reply: {reply}")
    if reply != "OK":
        raise SystemExit(1)


if __name__ == "__main__":
    main()

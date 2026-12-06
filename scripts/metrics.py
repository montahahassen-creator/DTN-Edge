#!/usr/bin/env python3
"""Sample DTN-Edge spool counters over time into a CSV file.

Use it while a demo or experiment is running to capture how the queue drains:

    python3 scripts/metrics.py dtn_edge.db --duration 30 --interval 0.5 \
        --output metrics.csv
    python3 scripts/plot.py metrics.csv --output metrics.svg

The sampler only reads SQLite (WAL mode allows concurrent readers), so it does
not disturb the daemon. It has no third-party dependencies.
"""

import argparse
import csv
import os
import sqlite3
import sys
import time

COLUMNS = ["elapsed_s", "total", "pending", "sent", "failed", "retries"]


def read_counters(db):
    with sqlite3.connect(db, timeout=5) as connection:
        row = connection.execute(
            "SELECT COUNT(*), "
            "       COALESCE(SUM(status='PENDING'), 0), "
            "       COALESCE(SUM(status='SENT'), 0), "
            "       COALESCE(SUM(status='FAILED'), 0), "
            "       COALESCE(SUM(retry_count), 0) "
            "FROM messages"
        ).fetchone()
    return [int(value) for value in row]


def sample(db, out, started, now=None, label_elapsed=None):
    """Append one counters row and return it."""
    now = time.monotonic() if now is None else now
    elapsed = label_elapsed if label_elapsed is not None else now - started
    row = [round(elapsed, 3)] + read_counters(db)
    out.writerow(row)
    return row


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("database", nargs="?", default="dtn_edge.db")
    parser.add_argument("--interval", type=float, default=1.0,
                        help="seconds between samples (default: 1.0)")
    parser.add_argument("--duration", type=float, default=0.0,
                        help="stop after N seconds (0 = run until Ctrl-C)")
    parser.add_argument("--output", "-o", default="metrics.csv")
    args = parser.parse_args()

    if not os.path.exists(args.database):
        print(f"database not found: {args.database}", file=sys.stderr)
        return 1
    if args.interval <= 0:
        print("--interval must be positive", file=sys.stderr)
        return 1

    started = time.monotonic()
    deadline = started + args.duration if args.duration > 0 else None

    with open(args.output, "w", newline="", encoding="utf-8") as handle:
        out = csv.writer(handle)
        out.writerow(COLUMNS)

        try:
            while True:
                now = time.monotonic()
                row = sample(args.database, out, started, now)
                handle.flush()

                print(
                    f"{row[0]:7.2f}s  total={row[1]:<6} "
                    f"pending={row[2]:<6} sent={row[3]:<6} "
                    f"failed={row[4]:<6} retries={row[5]}"
                )

                if deadline is not None and now >= deadline:
                    break
                time.sleep(args.interval)
        except KeyboardInterrupt:
            print("\nstopped by user")

    print(f"\nwrote {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Print delivery statistics for a DTN-Edge SQLite spool.

Useful for the evaluation section of the report: delivery ratio, retries,
and how many messages were abandoned.
"""

import argparse
import os
import sqlite3
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("database", nargs="?", default="dtn_edge.db")
    args = parser.parse_args()

    if not os.path.exists(args.database):
        print(f"database not found: {args.database}", file=sys.stderr)
        return 1

    with sqlite3.connect(args.database) as db:
        db.row_factory = sqlite3.Row

        rows = db.execute(
            "SELECT status, COUNT(*) AS n, "
            "       COALESCE(SUM(retry_count), 0) AS retries, "
            "       COALESCE(AVG(retry_count), 0) AS avg_retries "
            "FROM messages GROUP BY status ORDER BY status"
        ).fetchall()

        total = db.execute("SELECT COUNT(*) FROM messages").fetchone()[0]
        pending = db.execute(
            "SELECT COUNT(*) FROM messages WHERE status='PENDING'"
        ).fetchone()[0]
        sent = db.execute(
            "SELECT COUNT(*) FROM messages WHERE status='SENT'"
        ).fetchone()[0]
        failed = db.execute(
            "SELECT COUNT(*) FROM messages WHERE status='FAILED'"
        ).fetchone()[0]
        max_retry = db.execute(
            "SELECT COALESCE(MAX(retry_count), 0) FROM messages"
        ).fetchone()[0]

    print(f"database: {args.database}")
    print(f"total messages : {total}")
    print(f"  SENT         : {sent}")
    print(f"  PENDING      : {pending}")
    print(f"  FAILED       : {failed}")
    if total:
        print(f"  delivery %   : {100.0 * sent / total:.1f}%")
    print(f"max retries    : {max_retry}")

    if rows:
        print("\nper status:")
        print(f"  {'status':<10} {'count':>6} {'retries':>8} {'avg':>6}")
        for row in rows:
            print(
                f"  {row['status']:<10} {row['n']:>6} "
                f"{row['retries']:>8} {row['avg_retries']:>6.2f}"
            )

    return 0


if __name__ == "__main__":
    raise SystemExit(main())

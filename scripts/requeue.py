#!/usr/bin/env python3
"""Requeue dead-lettered messages after an outage.

Messages that exhaust DTN_EDGE_MAX_RETRIES are kept in SQLite with status
'FAILED' (nothing is deleted). This tool moves them back to 'PENDING' with a
fresh retry budget. Run it while the daemon is stopped, or before restarting.

    python3 scripts/requeue.py dtn_edge.db
    python3 scripts/requeue.py dtn_edge.db --id <message-id>
    python3 scripts/requeue.py dtn_edge.db --dry-run
"""

import argparse
import os
import sqlite3
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("database", nargs="?", default="dtn_edge.db")
    parser.add_argument("--id", help="only requeue this message id")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args()

    if not os.path.exists(args.database):
        print(f"database not found: {args.database}", file=sys.stderr)
        return 1

    where = "status='FAILED'"
    params = ()
    if args.id:
        where += " AND id=?"
        params = (args.id,)

    with sqlite3.connect(args.database) as db:
        count = db.execute(
            f"SELECT COUNT(*) FROM messages WHERE {where}", params
        ).fetchone()[0]

        print(f"FAILED messages to requeue: {count}")

        if args.dry_run or count == 0:
            return 0

        db.execute(
            "UPDATE messages "
            "SET status='PENDING', retry_count=0, last_error='' "
            f"WHERE {where}",
            params,
        )
        db.commit()

    print(f"requeued {count} message(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

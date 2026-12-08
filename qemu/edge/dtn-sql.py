#!/usr/bin/env python3
"""Print rows of the local DTN-Edge spool as pipe-separated values.

Usage: dtn-sql.py "SELECT status, COUNT(*) FROM messages GROUP BY status"
"""

from __future__ import annotations

import os
import sqlite3
import sys


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: dtn-sql.py SQL", file=sys.stderr)
        return 2

    database = os.path.expanduser("~/dtn-spool.db")
    with sqlite3.connect(database) as conn:
        for row in conn.execute(sys.argv[1]):
            print("|".join(str(value) for value in row))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

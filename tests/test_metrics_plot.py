#!/usr/bin/env python3
"""Unit checks for the dependency-free metrics sampler and SVG plotter."""

import argparse
import csv
import os
import sqlite3
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=None)
    args = parser.parse_args()

    root = args.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    sys.path.insert(0, os.path.join(root, "scripts"))

    import metrics  # noqa: E402
    import plot  # noqa: E402

    with tempfile.TemporaryDirectory(prefix="dtn-plot-test-") as workdir:
        db_path = os.path.join(workdir, "spool.db")
        with sqlite3.connect(db_path) as db:
            db.execute(
                "CREATE TABLE messages("
                "id TEXT PRIMARY KEY, created_at TEXT NOT NULL, "
                "payload TEXT NOT NULL, priority INTEGER NOT NULL, "
                "status TEXT NOT NULL, retry_count INTEGER NOT NULL DEFAULT 0, "
                "last_error TEXT DEFAULT '')"
            )
            db.executemany(
                "INSERT INTO messages VALUES(?,?,?,?,?,?,?)",
                [
                    ("1", "t", "a", 0, "SENT", 0, ""),
                    ("2", "t", "b", 0, "PENDING", 2, "offline"),
                    ("3", "t", "c", 0, "FAILED", 3, "max retries"),
                ],
            )

        counters = metrics.read_counters(db_path)
        assert counters == [3, 1, 1, 1, 5], counters

        csv_path = os.path.join(workdir, "metrics.csv")
        with open(csv_path, "w", newline="", encoding="utf-8") as handle:
            writer = csv.writer(handle)
            writer.writerow(metrics.COLUMNS)
            writer.writerow([0.0, 0, 0, 0, 0, 0])
            writer.writerow([0.5, 3, 2, 1, 0, 2])

        rows = plot.load_rows(csv_path)
        assert len(rows) == 2, rows

        svg = plot.render_svg(rows, "test chart")
        assert "<svg" in svg and "</svg>" in svg
        assert "PENDING" in svg and "SENT" in svg and "FAILED" in svg
        assert "<path" in svg, "no line was drawn"

        # A single sample must still render (used for very short runs).
        one_row_svg = plot.render_svg(rows[:1], "single sample")
        assert "<circle" in one_row_svg

        empty_csv = os.path.join(workdir, "empty.csv")
        with open(empty_csv, "w", newline="", encoding="utf-8") as handle:
            handle.write("elapsed_s\n")
        try:
            plot.render_svg(plot.load_rows(empty_csv))
        except ValueError:
            pass
        else:
            raise AssertionError("empty data should not render")

    print("metrics/plot tests: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

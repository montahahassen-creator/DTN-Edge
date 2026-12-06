#!/usr/bin/env python3
"""Render a DTN-Edge metrics CSV as a dependency-free SVG line chart.

    python3 scripts/metrics.py dtn_edge.db --duration 20 --output metrics.csv
    python3 scripts/plot.py metrics.csv --output metrics.svg

The CSV is expected to contain the columns written by scripts/metrics.py:
elapsed_s, total, pending, sent, failed, retries. Any of the counter columns
may be omitted; missing series are simply not drawn.
"""

import argparse
import csv
import html
import math
import os
import sys

SERIES = [
    ("total", "#2563eb", "total"),
    ("pending", "#d97706", "PENDING"),
    ("sent", "#059669", "SENT"),
    ("failed", "#dc2626", "FAILED"),
    ("retries", "#7c3aed", "retries"),
]


def load_rows(path):
    with open(path, "r", newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        if not reader.fieldnames or "elapsed_s" not in reader.fieldnames:
            raise ValueError("CSV must contain an elapsed_s column")

        rows = []
        for raw in reader:
            try:
                row = {"elapsed_s": float(raw["elapsed_s"])}
            except (TypeError, ValueError):
                continue
            for key, _, _ in SERIES:
                if key in raw and raw[key] not in (None, ""):
                    try:
                        row[key] = float(raw[key])
                    except ValueError:
                        pass
            rows.append(row)

    rows.sort(key=lambda item: item["elapsed_s"])
    return rows


def nice_step(rough):
    if rough <= 0:
        return 1.0

    magnitude = 10 ** int(math.floor(math.log10(rough)))
    for multiplier in (1, 2, 5, 10):
        candidate = multiplier * magnitude
        if candidate >= rough:
            return candidate
    return 10 * magnitude


def render_svg(rows, title="DTN-Edge spool over time",
               width=960, height=540):
    if not rows:
        raise ValueError("no data rows to plot")

    present = [
        (key, color, label)
        for key, color, label in SERIES
        if any(key in row for row in rows)
    ]
    if not present:
        raise ValueError("no counter columns found in CSV")

    left, right, top, bottom = 76, 150, 64, 62
    plot_w = width - left - right
    plot_h = height - top - bottom

    x_min = min(row["elapsed_s"] for row in rows)
    x_max = max(row["elapsed_s"] for row in rows)
    if x_max <= x_min:
        x_max = x_min + 1.0

    values = [
        row[key]
        for row in rows
        for key, _, _ in present
        if key in row
    ]
    y_max = max(values) if values else 0.0
    if y_max <= 0:
        y_max = 1.0
    step = nice_step(y_max / 5.0)
    y_max = step * math.ceil(y_max / step)

    def x_pos(value):
        return left + (value - x_min) / (x_max - x_min) * plot_w

    def y_pos(value):
        return top + plot_h - (value / y_max) * plot_h

    parts = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" '
        f'height="{height}" viewBox="0 0 {width} {height}">',
        '<rect width="100%" height="100%" fill="#ffffff"/>',
        '<style>'
        'text{font-family:ui-sans-serif,system-ui,-apple-system,Segoe UI,'
        'Roboto,Helvetica,Arial,sans-serif;fill:#111827}'
        '.axis{stroke:#9ca3af;stroke-width:1}'
        '.grid{stroke:#e5e7eb;stroke-width:1}'
        '.label{font-size:12px;fill:#4b5563}'
        '.title{font-size:18px;font-weight:600}'
        '.legend{font-size:12px}'
        '</style>',
        f'<text class="title" x="{left}" y="34">{html.escape(title)}</text>',
    ]

    # Horizontal grid + y labels.
    ticks = int(round(y_max / step))
    for index in range(ticks + 1):
        value = index * step
        y = y_pos(value)
        parts.append(
            f'<line class="grid" x1="{left}" y1="{y:.2f}" '
            f'x2="{left + plot_w}" y2="{y:.2f}"/>'
        )
        parts.append(
            f'<text class="label" x="{left - 10}" y="{y + 4:.2f}" '
            f'text-anchor="end">{value:g}</text>'
        )

    # X labels: first, middle, last (at most 6 ticks).
    tick_count = min(6, max(2, len(rows)))
    for index in range(tick_count):
        fraction = index / (tick_count - 1) if tick_count > 1 else 0
        value = x_min + fraction * (x_max - x_min)
        x = x_pos(value)
        parts.append(
            f'<line class="axis" x1="{x:.2f}" y1="{top + plot_h}" '
            f'x2="{x:.2f}" y2="{top + plot_h + 5}"/>'
        )
        parts.append(
            f'<text class="label" x="{x:.2f}" y="{top + plot_h + 22}" '
            f'text-anchor="middle">{value:.1f}s</text>'
        )

    parts.append(
        f'<line class="axis" x1="{left}" y1="{top + plot_h}" '
        f'x2="{left + plot_w}" y2="{top + plot_h}"/>'
    )
    parts.append(
        f'<line class="axis" x1="{left}" y1="{top}" '
        f'x2="{left}" y2="{top + plot_h}"/>'
    )

    # Series lines.
    for key, color, label in present:
        points = [
            (x_pos(row["elapsed_s"]), y_pos(row[key]))
            for row in rows
            if key in row
        ]
        if not points:
            continue

        if len(points) == 1:
            x, y = points[0]
            parts.append(
                f'<circle cx="{x:.2f}" cy="{y:.2f}" r="3" fill="{color}"/>'
            )
        else:
            path = " ".join(
                f"{'M' if index == 0 else 'L'}{x:.2f},{y:.2f}"
                for index, (x, y) in enumerate(points)
            )
            parts.append(
                f'<path d="{path}" fill="none" stroke="{color}" '
                f'stroke-width="2.2" stroke-linejoin="round" '
                f'stroke-linecap="round"/>'
            )

    # Legend with the final value of each series.
    legend_x = left + plot_w + 24
    legend_y = top + 6
    for index, (key, color, label) in enumerate(present):
        y = legend_y + index * 26
        final = next(
            (row[key] for row in reversed(rows) if key in row), 0
        )
        parts.append(
            f'<line x1="{legend_x}" y1="{y}" x2="{legend_x + 22}" '
            f'y2="{y}" stroke="{color}" stroke-width="3"/>'
        )
        parts.append(
            f'<text class="legend" x="{legend_x + 30}" y="{y + 4}">'
            f'{html.escape(label)}: {final:g}</text>'
        )

    parts.append(
        f'<text class="label" x="{left + plot_w / 2}" '
        f'y="{height - 16}" text-anchor="middle">elapsed time</text>'
    )
    parts.append(
        f'<text class="label" x="18" y="{top + plot_h / 2}" '
        f'transform="rotate(-90 18 {top + plot_h / 2})" '
        f'text-anchor="middle">messages</text>'
    )

    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("csv", help="metrics CSV written by scripts/metrics.py")
    parser.add_argument("--output", "-o", default=None,
                        help="SVG path (default: CSV name with .svg)")
    parser.add_argument("--title", default="DTN-Edge spool over time")
    parser.add_argument("--width", type=int, default=960)
    parser.add_argument("--height", type=int, default=540)
    args = parser.parse_args()

    if not os.path.exists(args.csv):
        print(f"CSV not found: {args.csv}", file=sys.stderr)
        return 1

    try:
        rows = load_rows(args.csv)
        svg = render_svg(rows, args.title, args.width, args.height)
    except ValueError as exc:
        print(f"cannot plot {args.csv}: {exc}", file=sys.stderr)
        return 1

    output = args.output or (os.path.splitext(args.csv)[0] + ".svg")
    with open(output, "w", encoding="utf-8") as handle:
        handle.write(svg)

    print(f"wrote {output} ({len(rows)} samples)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

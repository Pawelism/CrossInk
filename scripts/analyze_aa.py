#!/usr/bin/env python3
"""Summarize CrossInk [AA] serial logs per capture and rendering path."""

import argparse
import csv
import re
import sys
from collections import defaultdict
from pathlib import Path


TRACE = re.compile(
    r"\[AA\]\s+(\S+) us stage=(\d+) wait=(\d+) tail=(\d+) "
    r"display\+cleanup=(\d+) free=(\d+) max=(\d+)\s*$"
)


def summarize(lines):
    paths = defaultdict(list)
    skipped = 0
    for line in lines:
        if "[AA]" not in line:
            continue
        match = TRACE.search(line)
        if not match:
            skipped += 1
            continue
        mode, *fields = match.groups()
        stage, wait, tail, display, free, largest = map(int, fields)
        paths[mode].append((stage, wait, tail, display, stage + wait + tail + display, free, largest))

    rows = []
    for mode, samples in sorted(paths.items()):
        n = len(samples)
        *times, free, largest = zip(*samples)
        row = [mode, n]
        for column in times:
            ordered = sorted(column)
            # Nearest rank, including for a single observation.
            row.extend(ordered[(n * percentile - 1) // 100] for percentile in (50, 95))
        rows.append([*row, min(free), min(largest)])
    return rows, skipped


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    args = parser.parse_args()
    writer = csv.writer(sys.stdout, lineterminator="\n")
    timings = [f"{phase}_p{p}_us" for phase in ("stage", "wait", "tail", "display_cleanup", "total")
               for p in (50, 95)]
    writer.writerow(["capture", "path", "samples", *timings, "min_free_bytes", "min_largest_block_bytes"])
    status = 0
    for path in args.logs:
        try:
            with path.open(encoding="utf-8", errors="replace") as log:
                rows, skipped = summarize(log)
        except OSError as error:
            print(error, file=sys.stderr)
            status = 1
            continue
        if skipped:
            print(f"{path} skipped {skipped} malformed [AA] lines", file=sys.stderr)
        if not rows:
            print(f"{path} contains no complete [AA] samples", file=sys.stderr)
            status = 1
        for row in rows:
            writer.writerow([path, *row])
    return status


if __name__ == "__main__":
    sys.exit(main())

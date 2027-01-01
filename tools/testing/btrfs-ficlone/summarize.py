#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Summarize a complete sequence of numbered guest logs in the series directory."""

import csv
from collections import defaultdict
from pathlib import Path
from statistics import median, quantiles

COLUMNS = [
    "boot",
    "variant",
    "state",
    "n",
    "rep",
    "src_hot",
    "dst_hot",
    "clone_bytes",
    "read_bytes",
    "again_bytes",
    "clone_ns",
    "read_ns",
    "hash_ns",
    "again_ns",
    "src_left",
    "revisit_bytes",
    "revisit_ns",
]
STAGES = ("clone", "read", "hash", "again", "revisit")
GROUP_SIZE = 50


def load_boot(path: Path) -> list[dict]:
    """Keep all measured repetitions and refuse incomplete boots."""
    boot, variant = path.stem.split("-")
    lines = path.read_text().splitlines()
    if f"PASS {variant}" not in lines or any(
        message in line
        for message in ("BUG:", "WARNING:", "FAIL", "panic", "Oops:")
        for line in lines
    ):
        raise ValueError(f"Unsuccessful guest in {path}")
    rows = []
    for line in lines:
        if not line.startswith("ROW,"):
            continue
        _, label, state, *numbers = line.split(",")
        if label != variant:
            raise ValueError(f"Unexpected variant in {path}")
        if state != "warmup":
            values = [int(boot), variant, state, *map(int, numbers)]
            rows.append(dict(zip(COLUMNS, values, strict=True)))
    if len(rows) != GROUP_SIZE:
        raise ValueError(f"Unexpected row count in {path}")
    return rows


def summary(group: list[dict]) -> list[float]:
    """Sum phases within each repetition before computing quantiles."""

    def times(count: int) -> list[float]:
        """Return each trial's elapsed milliseconds for the first count stages."""
        return [sum(r[f"{s}_ns"] for s in STAGES[:count]) / 1e6 for r in group]

    total = times(3)
    q1, mid, q3 = quantiles(total, n=4, method="inclusive")
    phases = [median(r[f"{s}_ns"] for r in group) / 1e6 for s in STAGES]
    return [
        round(v, 4)
        for v in phases
        + [median(times(2)), mid, q1, q3, median(times(4)), median(times(5))]
    ]


def write_comparison(rows: list[dict]) -> None:
    """Compare equal case mixes, including all four sizes once per repetition."""
    modes = ("stock", "on", "checked", "move")
    samples = defaultdict(lambda: defaultdict(lambda: defaultdict(int)))
    for row in rows:
        if row["state"] not in {"fresh", "synced"} or row["variant"] not in modes:
            continue
        for stages in range(1, len(STAGES) + 1):
            ns = sum(row[f"{stage}_ns"] for stage in STAGES[:stages])
            for size in (str(row["n"]), "mix"):
                case = row["state"], size, "+".join(STAGES[:stages])
                samples[case][row["variant"]][row["boot"], row["rep"]] += ns
    with open("comparison.csv", "w", newline="") as output:
        table = csv.writer(output)
        table.writerow(
            [
                "state",
                "bytes",
                "stages",
                "stock_ms",
                "on_ms",
                "checked_ms",
                "move_ms",
                "move_saving_vs_checked_pct",
                "move_saving_vs_stock_pct",
            ]
        )
        for case, by_mode in sorted(samples.items()):
            if not all(mode in by_mode for mode in modes):
                continue
            times = [median(by_mode[mode].values()) / 1e6 for mode in modes]
            stock, _, checked, move = times
            table.writerow(
                [
                    *case,
                    *times,
                    round(100 * (checked - move) / checked, 2),
                    round(100 * (stock - move) / stock, 2),
                ]
            )


def main() -> None:
    """Write raw and grouped data, highlighting any departure from ideal read savings."""
    paths = sorted(
        Path("series").glob("*.log"), key=lambda p: int(p.name.split("-")[0])
    )
    if not paths:
        raise ValueError("Missing series/*.log")
    rows = [row for path in paths for row in load_boot(path)]
    groups = defaultdict(list)
    for row in rows:
        state, n, variant = row["state"], row["n"], row["variant"]
        groups[state, n, variant].append(row)
        hot = {"fresh": n, "synced": n, "half": n // 2, "cold": 0}[state]
        seed = hot if variant in {"on", "checked", "move"} else 0
        left = 0 if variant == "move" else hot
        observations = tuple(row[k] for k in COLUMNS[5:10])
        if observations != (hot, seed, 0, n - seed, 0) or (
            row["src_left"],
            row["revisit_bytes"],
        ) != (left, n - left):
            print("Observed a different cache or I/O result", row)
    with open("raw.csv", "w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=COLUMNS)
        writer.writeheader()
        writer.writerows(rows)
    with open("medians.csv", "w", newline="") as output:
        table = csv.writer(output)
        table.writerow(
            [
                "state",
                "bytes",
                "variant",
                "trials",
                "clone_ms",
                "read_ms",
                "hash_ms",
                "again_ms",
                "revisit_ms",
                "clone_read_ms",
                "clone_read_hash_ms",
                "p25_ms",
                "p75_ms",
                "clone_read_hash_again_ms",
                "clone_read_hash_again_revisit_ms",
            ]
        )
        for key, group in sorted(groups.items()):
            table.writerow([*key, len(group), *summary(group)])
    write_comparison(rows)
    print(f"Collected {len(rows)} measured trials from {len(paths)} boots")


if __name__ == "__main__":
    main()

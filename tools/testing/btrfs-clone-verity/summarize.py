#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Reject incomplete VM histories and reduce per-boot totals to medians."""

import argparse
import csv
from pathlib import Path
from statistics import median

MODES = ("bound", "light", "copy", "idcopy", "links", "ideal")
AUTO_MODES = ("private", "manual", "autoro", "autorw")
ROUNDS = range(4)
SIZES = (1, 2, 3, 4, 6, 16, 64, 8192)
STAGES = ("ingest", "cold_enable", "publish", "first", "snapshots", "open", "cold", "warm", "late", "late_read")
PROBES = ("initial", "reopen", "cold", "before_late", "published")
TOTALS = {
    "live": ("publish", "first"),
    "incl_snapshots": ("publish", "first", "snapshots"),
    "history": ("open", "cold"),
    "cold_live": ("late", "late_read"),
}
MIB = 1024 * 1024


def require(condition, context):
    """Reject invalid logs even if Python optimizations are enabled."""
    if not condition:
        raise ValueError(context)


def parse(path, mode):
    """Require exact guest identity, success marker, sizes and phase coverage."""
    lines = path.read_text().splitlines()
    require(lines.count(f"PASS {mode}") == lines.count(f"BEGIN {mode}") == 1, path)
    fields = {}
    for line in lines:
        for bad in (
            "BUG:",
            "WARNING:",
            "FAIL ",
            "Kernel panic",
            "BTRFS error",
            "BTRFS warning",
        ):
            require(bad not in line, (path, line))
        split = line.split()
        if not split or split[0] not in ("ROW", "PAGES", "WINDOW", "ENABLE", "SEALED"):
            continue
        tag, raw, *rest = split
        size, rem = divmod(int(raw), 1024)
        require(not rem and size in SIZES, (path, line))
        key = size, tag, rest.pop(0) if tag in ("ROW", "PAGES") else "total"
        require(key not in fields, (path, key))
        fields[key] = tuple(map(int, rest))
    for size in SIZES:
        phases = STAGES + (("limit", "repeat") if size == 8192 else ())
        if mode in AUTO_MODES:
            phases += ("seed", "rest")
        data = {p: fields.pop((size, "ROW", p)) for p in phases}
        probes = {p: fields.pop((size, "PAGES", p)) for p in PROBES}
        (window,) = fields.pop((size, "WINDOW", "total"))
        (enable,) = fields.pop((size, "ENABLE", "total"))
        (sealed,) = fields.pop((size, "SEALED", "total"))
        require(window >= data["late"][1], (path, size, "late window"))
        for p in ("reopen", "before_late"):
            require(probes[p][:2] == (0, 0), (path, size, p))
        if mode in AUTO_MODES:
            count = 8 if size == 8192 else 32
            pages = count * ((size + 3) // 4)
            expected = {
                "private": (0, 7 * pages),
                "manual": (pages, 0),
                "autoro": (0, pages),
                "autorw": (0, pages),
            }
            require(probes["cold"][:2] == expected[mode], (path, size, "owner"))
        if mode in AUTO_MODES or mode in ("bound", "copy", "light", "idcopy"):
            require(probes["published"][:2] == (0, 0), (path, size, "populated"))
        for name, parts in TOTALS.items():
            data[name] = tuple(sum(data[p][i] for p in parts) for i in (0, 1))
        row = {"enable_ms": enable / 1e6, "cold_enable_pages": sealed}
        for p, (ns, io) in data.items():
            row[f"{p}_ms"] = ns / 1e6
            row[f"{p}_mib"] = io / MIB
        for p, (original, alias, io) in probes.items():
            row[f"{p}_store_pages"] = original
            row[f"{p}_path_pages"] = alias
            row[f"{p}_probe_bytes"] = io
        row["late_window_mib"] = window / MIB
        yield size, row
    require(not fields, (path, fields.keys()))


def write(name, rows):
    """Only the 8192 KiB case has pressure measurements."""
    keys = list(dict.fromkeys(k for row in rows for k in row))
    with Path(name).open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=keys, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def main():
    """Aggregate after combining stages within each boot."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--auto", action="store_true")
    modes = AUTO_MODES if parser.parse_args().auto else MODES
    paths = {
        (mode, r): Path("series") / f"{r}-{mode}.log" for mode in modes for r in ROUNDS
    }
    require(
        set(paths.values()) == set(Path("series").glob("*.log")), "incomplete series"
    )
    trials, medians = [], []
    for mode in modes:
        boots = [dict(parse(paths[mode, r], mode)) for r in ROUNDS]
        for size in SIZES:
            for r, boot in enumerate(boots):
                trials.append(
                    {"mode": mode, "size_kib": size, "round": r, **boot[size]}
                )
            result = {
                k: median(boot[size][k] for boot in boots) for k in boots[0][size]
            }
            medians.append(
                {"mode": mode, "size_kib": size, "boots": len(boots), **result}
            )
    write("trials.csv", trials)
    write("medians.csv", medians)


if __name__ == "__main__":
    main()

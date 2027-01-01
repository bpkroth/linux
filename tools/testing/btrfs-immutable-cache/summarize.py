#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate the complete guest series and compute per-boot totals before medians."""

import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

MODES = ("plain", "sealed", "shared", "linked")
SIZES = (1, 2, 3, 4, 6, 16, 64, 8192)
BASE = ("source", "publish", "first", "warm", "reopen", "cold", "again")
PRESSURE = ("limit", "repeat", "tight", "tight2", "recover", "recovered")
COUNTERS = (
    "ns",
    "io",
    "original_pages",
    "alias_pages",
    "scan",
    "steal",
    "refault",
    "probe_io",
)
MIB = 1024 * 1024


def parse(path, mode):
    """Require complete logs, exact trial dimensions and matching guest identities."""
    lines = path.read_text().splitlines()
    for token in (
        "FAIL ",
        "BUG:",
        "WARNING:",
        "Oops:",
        "Kernel panic",
        "BTRFS warning",
        "BTRFS error",
    ):
        if any(token in line for line in lines):
            raise ValueError(f"{path}: {token}")
    for kind in ("BEGIN", "PASS"):
        if lines.count(f"{kind} {mode} all") != 1:
            raise ValueError(f"{path}: missing {kind}")
    rows = {}
    setup = {}
    for line in lines:
        fields = line.split()
        if not fields or fields[0] not in ("ROW", "SETUP"):
            continue
        size, rem = divmod(int(fields[1]), 1024)
        if size not in SIZES or rem:
            raise ValueError(f"{path}: unexpected file size")
        if fields[0] == "SETUP":
            if size in setup:
                raise ValueError(f"{path}: duplicate SETUP")
            setup[size] = tuple(map(int, fields[2:]))
        else:
            key = (size, fields[2])
            if key in rows:
                raise ValueError(f"{path}: duplicate {key}")
            rows[key] = dict(zip(COUNTERS, map(int, fields[3:]), strict=True))
    expected = {
        (s, phase) for s in SIZES for phase in BASE + (PRESSURE if s == 8192 else ())
    }
    if rows.keys() != expected or setup.keys() != set(SIZES):
        raise ValueError(f"{path}: missing or unexpected data")
    return rows, setup


def summarize(path, mode):
    """Count all timed operations and show the additional cost of reopening cold data."""
    rows, setup = parse(path, mode)
    for size in SIZES:
        phases = {phase: value for (s, phase), value in rows.items() if s == size}
        clone, seal, seal_io, bind = setup[size]
        if clone + seal + bind != phases["publish"]["ns"]:
            raise ValueError(f"{path}: inconsistent phase timings")
        if phases["reopen"]["original_pages"] or phases["reopen"]["alias_pages"]:
            raise ValueError(f"{path}: warm cache before cold read")
        result = {
            "clone_ms": clone / 1e6,
            "seal_ms": seal / 1e6,
            "seal_mib": seal_io / MIB,
            "bind_drop_ms": bind / 1e6,
        }
        for name, items in (
            ("start", ("source", "publish", "first")),
            ("restart", ("reopen", "cold")),
        ):
            result[name + "_ms"] = sum(phases[p]["ns"] for p in items) / 1e6
            result[name + "_mib"] = sum(phases[p]["io"] for p in items) / MIB
        for phase, v in phases.items():
            result[phase + "_ms"] = v["ns"] / 1e6
            result[phase + "_mib"] = v["io"] / MIB
        result["cold_orig_pages"] = phases["cold"]["original_pages"]
        result["cold_alias_pages"] = phases["cold"]["alias_pages"]
        result["probe_io"] = sum(v["probe_io"] for v in phases.values())
        if size == 8192:
            for key in ("scan", "steal", "refault"):
                result[key] = phases["recovered"][key] - phases["again"][key]
        yield size, result


def write(path, rows):
    """Leave fields for unmeasured pressure phases empty."""
    fields = list(dict.fromkeys(k for row in rows for k in row))
    with Path(path).open("w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def main():
    """Include all four balanced rounds and the single pristine mainline check."""
    logs = {(mode, n) for mode in MODES for n in range(4)} | {("stock", 0)}
    if {p.name for p in Path("series").glob("*.log")} != {
        f"{n}-{m}.log" for m, n in logs
    }:
        raise ValueError("Unexpected set of guest logs")
    trials = []
    groups = defaultdict(list)
    for mode, n in sorted(logs):
        for size, row in summarize(Path(f"series/{n}-{mode}.log"), mode):
            trials.append({"mode": mode, "size_kib": size, "run": n, **row})
            groups[mode, size].append(row)
    medians = []
    for (mode, size), values in groups.items():
        stats = {k: median(row[k] for row in values) for k in values[0]}
        medians.append({"mode": mode, "size_kib": size, "boots": len(values), **stats})
    write("trials.csv", trials)
    write("medians.csv", medians)


if __name__ == "__main__":
    main()

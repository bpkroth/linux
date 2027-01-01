#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate a complete series and summarize all boots, including slow runs."""

import argparse
import csv
from itertools import groupby
from pathlib import Path
from statistics import median

REFERENCE = ("mainline", "filecow", "checked", "move", "disabled", "adapted")
SIZES = ("mainline", "verified", "checked", "move", "disabled", "adapted")
KIB = (1, 2, 3, 4, 6, 16, 64, 8192)
CONTROLS = ("chain", "deferred", "cold", "subvol", "isolation")
PHASES = (
    "clone_io",
    "first_io",
    "source_io",
    "again_io",
    "clone_ns",
    "first_ns",
    "again_ns",
)
COUNTERS = (
    "forks",
    "fork_admitted_folios",
    "layers_allocated",
    "fork_reused_layer",
    "fork_no_layer",
)
MIB = 1024 * 1024


def series(sizes):
    """Match each balanced workload and single-boot control in series.sh."""
    modes = SIZES if sizes else REFERENCE
    cases = ("sizes", "sizes-sync") if sizes else ("fanout", "incremental", "fresh")
    for scenario in cases:
        for mode in modes:
            for run in range(len(modes)):
                yield scenario, mode, run
    for scenario in CONTROLS:
        for mode in ("verified",) if sizes else ("mainline", "filecow", "adapted"):
            yield scenario, mode, 0


def fields(record, *expected):
    """Check named counters before interpreting their units."""
    values = dict(item.split("=") for item in record)
    if values.keys() != set(expected):
        raise ValueError(f"Unexpected counters: {values}")
    return {key: int(value) for key, value in values.items()}


def read_boot(scenario, mode, run):
    """Reject incomplete boots, wrong workloads and explicit kernel warnings."""
    path = Path("series") / f"{scenario}-{run}-{mode}.log"
    lines = path.read_text().splitlines()
    failures = (
        "FAIL ",
        "BUG:",
        "WARNING:",
        "Oops:",
        "Kernel panic",
        "BTRFS warning",
        "BTRFS error",
    )
    for line in lines:
        if any(marker in line for marker in failures):
            raise ValueError(f"{path}: {line}")
    label = [mode, scenario]
    sized = scenario in ("sizes", "sizes-sync")
    bins = KIB if sized else (8192,)

    def records(name, count=1):
        """Reject missing or extra bins instead of silently pairing them."""
        rows = [line.split()[1:] for line in lines if line.startswith(name + " ")]
        if len(rows) != count:
            raise ValueError(f"{path}: expected {count} {name} records")
        return rows

    if records("BEGIN")[0] != label or records("PASS")[0] != label:
        raise ValueError(f"{path}: mismatched boot")
    for i, kib in enumerate(bins):
        values = {"scenario": scenario, "mode": mode, "kib": kib, "run": run}
        if sized:
            size = fields(records("SIZE", len(bins))[i], "kib", "width")
            if size["kib"] != kib:
                raise ValueError(f"{path}: unexpected size")
            values.update(size)
            values.update(fields(records("LAYOUT", len(bins))[i], "files", "inline"))
        values.update(
            fields(
                records("FRAMES", len(bins))[i],
                "mapped",
                "unique",
                "matching_source",
                "probe_io",
            )
        )
        if scenario != "isolation":
            row = records("ROW", len(bins))[i]
            if row[:2] != label:
                raise ValueError(f"{path}: mismatched row")
            values.update(zip(PHASES, map(int, row[2:]), strict=True))
            values["clone_first_ms"] = (
                values["clone_ns"] + values["first_ns"]
            ) / 1_000_000
            values["read_mib"] = sum(values[name] for name in PHASES[:4]) / MIB
        values["frames_mib"] = values["unique"] * 4096 / MIB
        # Filecow counters cover the whole boot, never one size within it.
        if not sized and mode in ("adapted", "disabled", "filecow", "verified"):
            for key in COUNTERS:
                values[key] = int(records(key)[0][0])
        yield values


def report(path, rows):
    """Leave fields blank for metrics not measured in this mode."""
    fields = list(dict.fromkeys(k for row in rows for k in row))
    with Path(path).open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def group(row):
    """Group independent boots of the same kernel, size and workload."""
    return row["scenario"], row["kib"], row["mode"]


def main():
    """Take medians of per-boot totals, never sums of phase medians."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "suite", choices=("reference", "sizes"), nargs="?", default="reference"
    )
    sizes = parser.parse_args().suite == "sizes"
    expected = {f"{s}-{i}-{m}.log" for s, m, i in series(sizes)}
    actual = {path.name for path in Path("series").glob("*.log")}
    if expected != actual:
        raise ValueError(f"Unexpected or missing logs: {sorted(expected ^ actual)}")
    boots = [row for entry in series(sizes) for row in read_boot(*entry)]
    results = []
    for (scenario, kib, mode), rows in groupby(sorted(boots, key=group), group):
        runs = list(rows)
        result = {"scenario": scenario, "mode": mode, "kib": kib, "boots": len(runs)}
        for key in runs[0]:
            if key not in ("scenario", "mode", "kib", "run"):
                result[key] = median(b[key] for b in runs)
        results.append(result)
    report("raw.csv", boots)
    report("medians.csv", results)


if __name__ == "__main__":
    main()

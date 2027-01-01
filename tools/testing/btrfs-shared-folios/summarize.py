#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Summarize the complete series without dropping failed boots or slow runs."""

import csv
from itertools import groupby
from pathlib import Path
from statistics import median

MODES = ("mainline", "filecow", "checked", "move", "disabled", "adapted")
PRIMARY = ("fanout", "incremental", "fresh")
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
FRAMES = ("mapped", "unique", "matching_source", "probe_io")
COUNTERS = (
    "forks",
    "fork_admitted_folios",
    "layers_allocated",
    "fork_reused_layer",
    "fork_no_layer",
)
UNITS = 1024 * 1024


def series():
    """Check a balanced series and each single-boot control."""
    for scenario in sorted(PRIMARY + CONTROLS):
        measured = scenario in PRIMARY
        for mode in MODES if measured else ("mainline", "filecow", "adapted"):
            for run in range(len(MODES) if measured else 1):
                yield scenario, mode, run


def read_boot(scenario, mode, run):
    """Require successful byte checks and complete phase and frame records."""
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

    def record(name):
        """Only one measurement per boot is valid."""
        records = [line.split()[1:] for line in lines if line.startswith(name + " ")]
        if len(records) != 1:
            raise ValueError(f"{path}: expected one {name}")
        return records[0]

    if record("BEGIN") != label or record("PASS") != label:
        raise ValueError(f"{path}: mismatched boot")
    frames = dict(field.split("=") for field in record("FRAMES"))
    values = {key: int(frames[key]) for key in FRAMES}
    if scenario != "isolation":
        row = record("ROW")
        if row[:2] != label:
            raise ValueError(f"{path}: mismatched row")
        values.update(zip(PHASES, map(int, row[2:]), strict=True))
        values["clone_first_ms"] = (values["clone_ns"] + values["first_ns"]) / 1_000_000
        values["read_mib"] = sum(values[name] for name in PHASES[:4]) / UNITS
    values["frames_mib"] = values["unique"] * 4096 / UNITS
    if mode in ("adapted", "disabled", "filecow"):
        for key in COUNTERS:
            values[key] = int(record(key)[0])
    return {"scenario": scenario, "mode": mode, "run": run, **values}


def report(path, rows):
    """Leave fields blank for metrics not measured in this mode."""
    fields = list(dict.fromkeys(k for row in rows for k in row))
    with Path(path).open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def main():
    """Take medians of per-boot totals, never sums of phase medians."""
    expected = {f"{s}-{i}-{m}.log" for s, m, i in series()}
    actual = {path.name for path in Path("series").glob("*.log")}
    if expected != actual:
        raise ValueError(f"Unexpected or missing logs: {sorted(expected ^ actual)}")
    boots = [read_boot(*entry) for entry in series()]
    results = []
    for (scenario, mode), group in groupby(boots, lambda b: (b["scenario"], b["mode"])):
        runs = list(group)
        result = {"scenario": scenario, "mode": mode, "boots": len(runs)}
        for key in runs[0]:
            if key in ("scenario", "mode", "run"):
                continue
            result[key] = median(b[key] for b in runs)
        results.append(result)
    report("raw.csv", boots)
    report("medians.csv", results)


if __name__ == "__main__":
    main()

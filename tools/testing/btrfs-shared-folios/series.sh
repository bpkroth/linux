#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Each mode occupies each position once in each measured workload.
set -eu
case ${1:-reference} in
    reference)
        modes=(mainline filecow checked move disabled adapted)
        workloads=(fresh fanout incremental)
        controls=(chain deferred cold subvol isolation)
        extra=(mainline filecow adapted)
        ;;
    sizes)
        modes=(mainline verified checked move disabled adapted)
        workloads=(sizes sizes-sync)
        controls=(chain deferred cold subvol isolation)
        extra=(verified)
        ;;
    *) exit 2 ;;
esac
order=(0 1 5 2 4 3)
mkdir series
for workload in "${workloads[@]}"; do
    for round in 0 1 2 3 4 5; do
        for shift in "${order[@]}"; do
            mode=${modes[(round + shift) % 6]}
            log="series/$workload-$round-$mode.log"
            bash run.sh "$mode" "$workload" >"$log" 2>&1
            tr -d '\r' <"$log" | grep -Fx "PASS $mode $workload"
        done
    done
done
for workload in "${controls[@]}"; do
    for mode in "${extra[@]}"; do
        log="series/$workload-0-$mode.log"
        bash run.sh "$mode" "$workload" >"$log" 2>&1
        tr -d '\r' <"$log" | grep -Fx "PASS $mode $workload"
    done
done

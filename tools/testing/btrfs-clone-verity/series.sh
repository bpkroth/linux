#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mkdir series
case ${1:-verity} in
    auto)
        modes=(private manual autoro autorw)
        order=(0 1 3 2)
        ;;
    verity)
        modes=(bound light copy idcopy links ideal)
        order=(0 1 5 2 4 3)
        ;;
    *) exit 2 ;;
esac
for round in 0 1 2 3; do
    for offset in "${order[@]}"; do
        mode=${modes[(round + offset) % ${#modes[@]}]}
        log="series/$round-$mode.log"
        bash run.sh "$mode" >"$log" 2>&1
        tr -d '\r' <"$log" | grep -Fx "PASS $mode"
    done
done

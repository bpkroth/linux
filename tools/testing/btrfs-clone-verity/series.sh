#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mkdir series
modes=(links plain rescan copy bound ideal)
for round in 0 1 2 3; do
    for offset in 0 1 5 2 4 3; do
        mode=${modes[(round + offset) % 6]}
        log="series/$round-$mode.log"
        bash run.sh "$mode" >"$log" 2>&1
        tr -d '\r' <"$log" | grep -Fx "PASS $mode"
    done
done

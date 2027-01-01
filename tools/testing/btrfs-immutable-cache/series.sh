#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mkdir series
modes=(plain sealed linked shared)
order=(0 1 3 2)
for round in 0 1 2 3; do
    for shift in "${order[@]}"; do
        mode=${modes[(round + shift) % 4]}
        log="series/$round-$mode.log"
        bash run.sh "$mode" all >"$log" 2>&1
        tr -d '\r' <"$log" | grep -Fx "PASS $mode all"
    done
done
bash run.sh stock all >series/0-stock.log 2>&1
tr -d '\r' <series/0-stock.log | grep -Fx 'PASS stock all'

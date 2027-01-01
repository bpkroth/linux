#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mode=${1:?mode}
kernel=${2:-experiment}
cross=1
case $mode in
    scoped)
        image=edges
        cross=0
        ;;
    edges) image=edges ;;
    prepare | clioff | cliauto | clilocal | stress) image=cli ;;
    private | manual | autoro | autorw) image=bench ;;
    seals | create | verify | refuse | logseal | replay | loglater | recover) image=seals ;;
    plain | links | rescan | copy | bound | ideal | light | idcopy) image=bench ;;
    *) exit 2 ;;
esac
case $kernel in
    experiment | debug | parent | sealed) ;;
    *) exit 2 ;;
esac
case $mode in
    clilocal) cross=0 ;;
esac
case $mode in
    autoro | autorw | cliauto | clilocal | stress)
        params="btrfs.blob_cache=1 btrfs.verity_cache=0" ;;
    private | clioff | prepare) params="btrfs.verity_cache=0" ;;
    *) params="btrfs.verity_cache=1" ;;
esac
params+=" btrfs.verity_cross_root=$cross"
level=5
if [[ $mode == replay || $mode == recover ]]; then
    level=7
elif [[ $mode != verify && $mode != cli* && $kernel != parent ]]; then
    params+=" btrfs.blob_seal=1"
fi
case $mode in
    create | refuse | verify) disk=./transition.img ;;
    prepare | clioff | cliauto | clilocal) disk=./prepared.img ;;
    logseal | replay) disk=./replay.img ;;
    loglater | recover) disk=./later.img ;;
    *)
        disk=$(mktemp ./disk.XXXXXXXX)
        trap 'rm -f -- "$disk"' EXIT
        ;;
esac
case $mode in
    refuse | verify | replay | recover | clioff | cliauto | clilocal) test -f "$disk" ;;
    *)
        if [[ $mode == create || $mode == logseal || $mode == loglater || $mode == prepare ]]; then
            (set -o noclobber && : >"$disk")
        fi
        truncate -s 5G "$disk"
        mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
        ;;
esac
timeout 240 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 4 -m 2048M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd "$image.cpio" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=$level $params -- $mode"

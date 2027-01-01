#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mode=${1:?kernel mode required}
scenario=${2:?workload required}
case "$scenario" in
    fanout | incremental | fresh | sizes | sizes-sync) ;;
    chain | deferred | cold | subvol | isolation) ;;
    *) exit 2 ;;
esac
kernel=$mode
param=
case "$mode" in
    mainline | stock) ;;
    filecow) param=filecow=1 ;;
    verified)
        kernel=adapted
        param="filecow=1 btrfs.filecow_ficlone=1 btrfs.filecow_verify=1"
        ;;
    adapted) param="filecow=1 btrfs.filecow_ficlone=1" ;;
    disabled)
        kernel=adapted
        param="filecow=1 btrfs.filecow_ficlone=0"
        ;;
    checked)
        kernel=transfer
        param="btrfs.clone_cache_copy=1 btrfs.clone_cache_verify=1"
        ;;
    move)
        kernel=transfer
        param=btrfs.clone_cache_move=1
        ;;
    *) exit 2 ;;
esac
disk=$(mktemp ./disk.XXXXXXXX)
trap 'rm -f -- "$disk"' EXIT
truncate -s 2G "$disk"
mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
timeout 60 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 2 -m 1536M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd guest.cpio \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 $param -- $mode $scenario"

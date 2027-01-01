#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Boot a single trial group from the lab directory. No host files enter the guest.
set -eu
variant=${1:?expected stock, off, on, checked, move, mismatch or mismatch-move}
case "$variant" in
    stock)
        kernel=stock
        param=
        ;;
    off)
        kernel=patched
        param=btrfs.clone_cache_copy=0
        ;;
    on)
        kernel=patched
        param=btrfs.clone_cache_copy=1
        ;;
    checked)
        kernel=patched
        param="btrfs.clone_cache_copy=1 btrfs.clone_cache_verify=1"
        ;;
    move)
        kernel=patched
        param=btrfs.clone_cache_move=1
        ;;
    mismatch-move)
        kernel=fault
        param="btrfs.clone_cache_move=1 -- mismatch"
        ;;
    mismatch)
        kernel=fault
        param="btrfs.clone_cache_copy=1 btrfs.clone_cache_verify=1 -- mismatch"
        ;;
    *) exit 2 ;;
esac
disk=$(mktemp ./guest-disk.XXXXXXXX)
trap 'rm -f -- "$disk"' EXIT
truncate -s 3G "$disk"
mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
timeout 150 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 2 -m 1536M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd guest.cpio \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 $param"

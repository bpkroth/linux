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
    plain | links | rescan | copy | bound | ideal) image=bench ;;
    *) exit 2 ;;
esac
case $kernel in
    experiment | debug) ;;
    *) exit 2 ;;
esac
params="btrfs.verity_cache=1 btrfs.verity_cross_root=$cross"
disk=$(mktemp ./disk.XXXXXXXX)
trap 'rm -f -- "$disk"' EXIT
truncate -s 5G "$disk"
mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
timeout 240 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 4 -m 2048M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd "$image.cpio" \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 $params -- $mode"

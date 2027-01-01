#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
mode=${1:?kernel mode}
scenario=${2:-all}
kernel=sharing
param=btrfs.verity_cache=1
case $mode in
    stock)
        kernel=stock
        param=
        ;;
    plain | sealed | shared | linked) ;;
    *) exit 2 ;;
esac
case $scenario in
    all | 1 | 2 | 3 | 4 | 6 | 16 | 64 | 8192) ;;
    *) exit 2 ;;
esac
disk=$(mktemp ./disk.XXXXXXXX)
trap 'rm -f -- "$disk"' EXIT
truncate -s 3G "$disk"
mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
timeout 180 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 4 -m 1536M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd guest.cpio \
    -append "console=ttyS0 panic=1 oops=panic loglevel=5 $param -- $mode $scenario"

#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -eu
kernel=${1:-sharing}
mode=${2:-bind}
case $mode in
    control | bind) ;;
    *) exit 2 ;;
esac
case $kernel in
    sharing) debug= ;;
    debug) debug="kcsan.early_enable=1 kcsan.skip_watch=2000" ;;
    *) exit 2 ;;
esac
disk=$(mktemp ./disk.XXXXXXXX)
trap 'rm -f -- "$disk"' EXIT
truncate -s 3G "$disk"
mkfs.btrfs -q -s 4096 --csum crc32c "$disk"
timeout 180 qemu-system-x86_64 -machine accel=kvm -cpu host -smp 4 -m 2048M \
    -nodefaults -display none -serial stdio -no-reboot -nic none \
    -drive "file=$disk,format=raw,if=virtio,cache=none" \
    -kernel "$kernel" -initrd guest.cpio \
    -append "console=ttyS0 panic=1 oops=panic loglevel=7 btrfs.verity_cache=1 $debug -- $mode"

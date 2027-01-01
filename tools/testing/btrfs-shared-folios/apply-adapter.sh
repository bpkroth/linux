#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# The zero-context diff is for these two exact files in a disposable source tree.
set -eu
patch_dir=$(cd -- "$(dirname -- "$0")" && pwd)
variant=${2:-verified}
case $variant in
    reference | verified) ;;
    *) exit 2 ;;
esac
cd -- "${1:?path to the linux-pagecache-cow directory required}"
sha256sum --check <<'BEFORE'
587fe39d05885561dadfcdfdbfa157426f8b77ecd5ce4ed6db7b6dc697027ada  fs/btrfs/reflink.c
ac26aac9ef38a173e081a877de296facbdf1b8023785c1630825e43af1cf16a5  fs/btrfs/filecow.c
BEFORE
patch --batch --forward --fuzz=0 -p1 <"$patch_dir/filecow-ficlone.patch"
sha256sum --check <<'AFTER'
a9287b4bd97274d4152207c2edfa240846f2ff87ee91a7a13516d845e4a2f4a0  fs/btrfs/reflink.c
50a4b9b305dd9cfe35d7711f3c35d194bde8bf852775578f7bbfa7da929e3aab  fs/btrfs/filecow.c
AFTER
if [[ $variant == verified ]]; then
    patch --batch --forward --fuzz=0 -p1 <"$patch_dir/filecow-verify.patch"
    sha256sum --check <<'VERIFIED'
6943841c7bf36195f33bf6d32a91b367236abfb1b4ad2bb57c0a3c04a513d067  fs/btrfs/reflink.c
VERIFIED
fi

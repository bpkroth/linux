# FICLONE_VERITY on Btrfs

This is a privileged, default-off VM prototype for a single trust domain.
The [automatic cache experiment](AUTO-CACHE.md) covers this branch, snapshot-first reads, ordinary CLI tools and measured performance.
The [lighter Btrfs seal comparison](BLOB-SEAL.md) covers the inherited private disk format, results and recovery tests.
Use only disposable guest filesystems.
The original verity-only timing series is reproducible from commit `6337d4658bd1`.
The [measurements](RESULTS.md) separate the cost of copying the seal from the benefits of sharing buffered reads.
The [filesystem comparison](FILESYSTEMS.md) explains which layouts keep independent Btrfs snapshots and where EROFS and composefs can help.

## Test interface

Start with an existing sealed source and a directory fd opened on the destination subvolume under the same mount.
The kernel returns a read-only fd to a new unnamed inode in the destination.
Use the definitions in [guest.h](guest.h) only with this lab kernel.

```c
int fd = ioctl(dirfd, FICLONE_VERITY, &blobfd);

if (fd < 0)
        return -1;
if (ioctl(fd, BIND_CACHE, &blobfd) < 0 ||
    linkat(fd, "", dirfd, "asset", AT_EMPTY_PATH) < 0) {
        int saved = errno;

        close(fd);
        errno = saved;
        return -1;
}
return fd;
```

BIND_CACHE is an optional, separate operation.
It applies to this open file description and its duplicates.
A regular reopen, including through a snapshot, has an independent cache until explicitly rebound.
An ordinary application can read the published file and verify its bytes even when the blob store is offline or the original inode has been deleted.
The anonymous destination starts with mode 0600 subject to creation policy.
The caller chooses its name and independent metadata.
The link operation requires the usual AT_EMPTY_PATH privileges and fails if the name exists.
A successful link is distinct from durable publication after a crash.

The tests boot with btrfs.verity_cache=1 and additionally btrfs.verity_cross_root=1.
The latter allows distinct Btrfs roots under the same mount for both the clone and the explicit binding.
Binding still requires matching owner UIDs, readable Btrfs descriptors, compatible flags and identical verity identities.
A different vfsmount, even of the same filesystem, is out of scope.
Neither flag provides tenant isolation.
Do not deploy this branch on a host.

## How the prototype avoids a full scan

1. [clone_sealed_tmpfile](../../../fs/btrfs/file.c) creates a kernel-private writable tmpfile, calls vfs_clone_file_range for the entire sealed source and checks for a short clone.
   It opens an accounted read-only file and drops the internal writer synchronously before sealing.
   No userspace writer is handed out.
2. [fsverity_clone_metadata](../../../fs/verity/enable.c) loads the source descriptor, denies writers and takes the inode and mapping invalidation locks on the destination.
   It rejects linked, already sealed, mapped, cache-populated or incorrectly sized targets.
   The helper relies on its filesystem caller to guarantee a private, fresh and complete whole-file clone.
   There is no syscall for attaching an arbitrary supplied digest to an existing inode.
3. The ordinary enable and clone paths share install_verity.
   Ordinary enable still builds the tree by reading data.
   The new path reads only the source tree pages, writes the blocks with the filesystem callbacks and uses the descriptor including its salt and any built-in signature.
   The branch handles PAGE_SIZE Merkle blocks when a tree is present.
   Empty files and one-block files have no tree blocks to copy.
   It creates fresh verification state, checks the descriptor against the source's cached algorithm and digest, and uses normal signature policy, commit and rollback callbacks.
   It does not mark copied tree or file pages as verified in advance.
4. [Btrfs](../../../fs/btrfs/verity.c) stores independent descriptor and tree items under the destination inode.
   Failed or abandoned temporary files use existing Btrfs orphan handling.
   The snapshot's metadata and extents outlive unlink of the live paths.
   The optional borrowed read mapping is the [previous experiment](../btrfs-immutable-cache/UPSTREAM.md), extended to permit the explicitly configured cross-root case.

The new implementation is in commits [c15a6814c](https://github.com/bpkroth/linux/commit/c15a6814c4ea362ed68f025cd60f09782a30ea1d) and [d28f3fcbd](https://github.com/bpkroth/linux/commit/d28f3fcbd2cecfc6c78394c6e99c23561f7c67b8).
The parent is b143d1be66c1 on Linux 4282ca8931bb.
Review the two changes independently.
The metadata operation can be evaluated without the MM changes if the test-only configuration is separated.

## Reproduce in an isolated x86-64 KVM environment

Use the [parent lab's dependencies](../btrfs-immutable-cache/README.md).
Set SRC to the absolute root of this kernel branch and run from a fresh, writable out-of-tree directory.
Supply this directory as the guest runners' working directory.
The timing runners use a new sparse 5 GiB image per boot and remove only that temporary file.

```bash
set -eu
d="$SRC/tools/testing/btrfs-clone-verity"
base="$SRC/tools/testing/btrfs-immutable-cache"
out="$PWD"
mkdir timing diagnostic
cat "$base/guest.config" "$base/debug.config" | grep -v KCSAN > lock.config

# Each image has the same timing configuration except for lock debugging.
build_kernel() {
    local dest=$1 cfg=$2 name=$3
    make -C "$SRC" ARCH=x86_64 O="$out/$dest" KCONFIG_ALLCONFIG="$cfg" allnoconfig
    make -C "$SRC" ARCH=x86_64 O="$out/$dest" -j14 bzImage
    cp "$out/$dest/arch/x86/boot/bzImage" "$name"
}
build_kernel timing "$base/guest.config" experiment
build_kernel diagnostic "$out/lock.config" debug
cp "$d"/*.sh .
for payload in edges bench seals; do
    gcc -pthread -O2 -static -Wall -Wextra -Werror "$d/$payload.c" -o init
    timing/scripts/gen_init_cpio "$base/initramfs.list" > "$payload.cpio"
done
for k in experiment debug; do
    for mode in scoped edges seals; do
        log="$k-$mode.log"
        bash run.sh "$mode" "$k" > "$log" 2>&1
        tr -d '\r' < "$log" | grep -Fx "PASS $mode"
    done
done
bash series.sh
python3 "$d/summarize.py"
```

Inspect the edge logs for kernel diagnostics as well as the PASS markers.
The [summarizer](summarize.py) checks complete timing logs, phases, cold residency and absence of data pages immediately after cold metadata-only publication.
It produces trials.csv and medians.csv.
The recorded runs used Ubuntu 24.04 tools, GCC 13.3, QEMU 8.2.2, four vCPUs pinned as a group to four host CPUs, 2 GiB guest RAM and virtio with cache=none.

## Before an RFC

* Separate the Btrfs clone use case from the policy for shared-cache reads.
  The latter changes which inode supplies I/O errors and which cgroup pays for refills.
  A binding also keeps the original inode alive until final release.
  The previous lab's KCSAN findings are still relevant.
* Review the new VFS entry point with filesystem, fs-verity and LSM maintainers.
  Audit permission, audit-event and notification behavior for kernel temporary creation, descriptor reopening and fd publication.
  In particular, prove exclusion of access through handles and observers while a tmpfile is being constructed.
  Recheck the destination's tree and source measurement assumptions against concurrent cleanup and storage damage.
* Exercise interruption, ENOSPC, quota limits, injected metadata errors, crash and replay at each stage, signed files under enforcement, compression, relocation, simultaneous snapshot creation, subvolume removal and send/receive.
  The tests here establish observable behavior in a controlled guest, without proving those properties.
  There is no allocated ioctl number or upstream submission.

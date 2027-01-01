# Btrfs clone cache experiment

This is a throwaway VM experiment against upstream Linux v7.0 (`028ef9c96e96197026887c0f092424679298aae8`).
Keep all kernels inside disposable VMs.
The experiment changes neither the reflink ioctl interface nor the disk format.

## What changes

With `btrfs.clone_cache_copy=1`, after normal writeback, cloning and destination invalidation, Btrfs walks resident source folios while holding both inode and mmap lock pairs.
It tries to copy clean, up-to-date, unmapped, unpinned order-0 folios into independent clean cache entries.
It skips busy pages, avoids speculative data reads, and stops on allocation failure.
Normal buffered reads fill gaps.
Adding `btrfs.clone_cache_verify=1` checks each private copy before cache insertion using the destination extent's stored sector checksum.
The lookup takes up to 256 sectors from a single extent at a time and can incur metadata I/O.
Compressed and inline data, holes, unwritten ranges and missing checksums take the ordinary read path.
A mismatch emits a rate-limited warning and leaves the destination page absent.

With `btrfs.clone_cache_move=1`, Btrfs transfers ownership of an eligible page after checking the destination sector checksum.
This mode takes precedence over both copy switches and always requires validation.
The benchmark uses a newly opened empty destination and issues the following calls, checking each result.

```c
posix_fadvise(src, 0, n, POSIX_FADV_NOREUSE);
posix_fadvise(dst, 0, n, POSIX_FADV_WILLNEED);
ioctl(dst, FICLONE, src);
```

These hints only trigger the transfer in the experimental kernel with that boot switch.
Btrfs calls generic_fadvise as usual and also remembers each hint on its open file description.
Both ranges must start at zero and cover the clone, with zero length denoting an unlimited range.
A nonempty prepared clone with zero remap flags consumes the destination hint even if the source lacks NOREUSE.
NOREUSE persists and either NORMAL or DONTNEED clears stored hints on that handle.
Separate opens are independent, while dup shares the hints and concurrent clone attempts can race to consume WILLNEED.

While holding the source folio lock, the experiment accepts only the ordinary Btrfs full-page private marker, with no checked or ordered state.
The MM helper orders both page-cache tree locks by address, freezes exactly the caller, cache and private references and rechecks cleanliness.
It tries to insert the folio into an empty destination slot before removing the old entry and changing the owner at the same index.
The refcount stays frozen across this change, so new cache lookups cannot acquire a usable reference until the move completes.
The memory charge and LRU position stay with the page.
Busy pages, checksum failures and allocation failures leave the source in place.
A later read of a transferred source page normally requires storage I/O.

All switches are read-only after boot and default to off.
The benchmark formats the guest filesystem with CRC32C and compares pristine v7.0 (`stock`) with three modes of one patched image, `on` (copy only), `checked` (verified copy) and `move` (advised verified transfer).

The experiment handles distinct inodes, an initially empty destination, zero offsets, a whole-file clone up to 64 MiB, and a filesystem sector size equal to the page size.
A whole-file range clone can reach the same code.
An incomplete final page takes the usual read path.
The 64 MiB limit bounds work per operation in this experiment.
The two copy modes apply to all eligible clones, including ones nobody reads.
This does not provide in-memory CoW or general snapshot caching.

## Reproduce

The standalone bundle contains this directory's files and `btrfs-clone-cache.patch`.
Extract them into a fresh directory on a data disk.
The recorded build used an Ubuntu 24.04 container with build-essential, flex, bison, bc, libelf-dev, libssl-dev, python3, cpio and xz-utils.
The run used a second disposable Ubuntu 24.04 container with qemu-system-x86, btrfs-progs and access to the local KVM device.
Build as a non-root user in the lab directory.
For KVM, the user running QEMU must have permission to use its device.
No privileged container, host mounts of guest filesystems or host kernel changes are needed.

In the lab directory, get a pristine kernel with Git.

```bash
git clone --depth=1 --single-branch --branch v7.0 https://github.com/torvalds/linux.git linux
git -C linux apply --check ../btrfs-clone-cache.patch
```

From that directory in the build environment, build the baseline and guest payload.

```bash
set -eu
make -C linux ARCH=x86_64 O="$PWD/out" KCONFIG_ALLCONFIG="$PWD/guest.config" allnoconfig
make -C linux ARCH=x86_64 O="$PWD/out" -j12 bzImage
cp out/arch/x86/boot/bzImage stock
gcc -O2 -static -Wall -Wextra -Werror -o init bench.c -lcrypto -ldl -pthread
out/usr/gen_init_cpio initramfs.list >guest.cpio
```

Apply the patch to the lab checkout from the shell with Git, then rebuild in the build environment with the same configuration.

```bash
set -eu
git -C linux apply ../btrfs-clone-cache.patch
make -C linux ARCH=x86_64 O="$PWD/out" -j12 bzImage
cp out/arch/x86/boot/bzImage patched
```

For the separate negative control, force-include the test header only when compiling `reflink.o`.
This changes one byte in a temporary copy of the second expected checksum in both verified modes.
The test never alters the source bytes or on-disk metadata.
Keep the resulting kernel separate from the timed images.

```bash
set -eu
make -C linux ARCH=x86_64 O="$PWD/out" -j12 CFLAGS_reflink.o="-I$PWD/linux/fs/btrfs -include $PWD/inject.h" bzImage
cp out/arch/x86/boot/bzImage fault
```

In the KVM environment, run from the same directory.
The mismatch guest requires the middle page of a three-page file to stay uncached, exactly 4096 bytes of read I/O, and an exact match with the original data.
The two balanced blocks below give each mode two boots in each position and balance the preceding mode within each group of four boots.
Adjust the CPU list to available cores.
Use a fresh directory for the logs so an incomplete rerun cannot mix with the earlier data.

```bash
set -eu
for test in mismatch-move mismatch; do
    taskset -c 3-6 bash run.sh "$test" >"$test.log" 2>&1
    tr -d '\r' <"$test.log" | grep -Fx "PASS mismatch"
done
mkdir series
i=0
orders=(
    "stock on move checked"
    "on checked stock move"
    "checked move on stock"
    "move stock checked on"
    "checked move on stock"
    "move stock checked on"
    "stock on move checked"
    "on checked stock move"
)

for order in "${orders[@]}"; do
    for variant in $order; do
        i=$((i + 1))
        log="series/$i-$variant.log"
        taskset -c 3-6 bash run.sh "$variant" >"$log" 2>&1
        tr -d '\r' <"$log" | grep -Fx "PASS $variant"
    done
done
```

Use Python 3.10 or newer to run `python3 summarize.py` in the lab directory.
The archive keeps the original logs and CSVs under `recorded/`.
To reanalyze those, run `(cd recorded && python3 ../summarize.py)`.
Each guest uses two vCPUs, 1536 MiB RAM, no network and a new sparse 3 GiB raw virtio disk with QEMU `cache=none`.
The script formats only its own temporary image and removes it on exit.
The test binary runs as PID 1 and mounts the disk inside the guest.

## Measurements

The guest creates new source and destination inodes each time.
Each boot runs five repetitions of ten cases plus one excluded warmup.
The fresh and synced cases hash the source before cloning.
The synced case also calls `fdatasync` before that hash.
Cold and half-warm controls drop the whole source or its second half after sync and compute the reference digest from a separate buffer.
The guest measures the following separately.

1. Time in `ioctl(FICLONE)`, including any required source writeback and both advice calls for transfer.
2. First buffered `pread` of the destination.
3. SHA-256 of the read buffer, checked against the reference.
4. Second buffered `pread` as a stand-in for accessing the file during upload.
   No network transfer runs.
5. A buffered read of the source to measure the penalty when the caller needs it again.

The `raw.csv` columns `n`, `src_hot` and `dst_hot` give the requested bytes and residency from `mincore` before and after cloning.
The `src_left` field gives source residency after the clone and before any read.
The four `*_bytes` fields are completed reads from the guest's virtio disk in bytes, including any metadata I/O.
They do not establish physical media reads on the host.
The `*_ns` fields exclude cache and block-counter probes.
The combined medians in `medians.csv` sum phases per trial first.
The quartiles cover clone plus first read plus hash.
For each fresh or synced repetition, `comparison.csv` also reports a mix with one file of each size.
The mix sums durations within each boot and repetition before taking the median across repetitions.
For each cumulative phase, transfer savings are (baseline time minus move time) divided by baseline time.
Both stock and verified copy serve as baselines.
Negative percentages indicate a slowdown.
Wall times include scheduling and host load, and SHA-256 time varied between runs.
The counters and residency are the clearest evidence of the mechanism.

Each boot also checks shared extent identity via FIEMAP, independent writes, cold readback after eviction, a partial final page, holes, destination overwrite and a mapped source.
Both verified modes also exercise a pair of files created without data checksums.
All copy and transfer boots compare the actual physical page frame numbers for 16 pages using the guest's /proc/self/pagemap.
Transfer boots exercise missing, short, reset, consumed and independently opened advice plus an outstanding page reference held by a splice pipe.
The guest checks for dirty or writeback pages on the cloned destination with `cachestat` before the first timed read.

## Concurrent source reads

The separate race guest reads a fixed source on one thread while the other repeatedly clones it, verifies the clone, overwrites it and verifies both files.
It requires actual transfers, measured by destination residency before its first read.
Build the payload in a separate directory to preserve the timed initramfs.
Run the loop in the KVM environment after timing completes.

```bash
set -eu
mkdir race
(
    cd race
    ln -s ../patched patched
    gcc -O2 -static -Wall -Wextra -Werror -o init ../race.c -pthread
    ../out/usr/gen_init_cpio ../initramfs.list >guest.cpio
)
for run in 1 2 3; do
    (cd race && taskset -c 3-6 bash ../run.sh move) >"race-$run.log" 2>&1
    tr -d '\r' <"race-$run.log" | grep -Fx "PASS race"
done
```

## Limitations

Both verified modes compare RAM with the stored checksum and retain the application-level SHA-256 check.
No warmed mode forces a storage read to detect a failing device or corrupted on-disk data.
This matters for applications that rely on the first read to expose storage errors.
The patch holds inode locks while populating the destination cache.
Copying duplicates resident memory, while moving makes the original cold for every reader of that inode.
The transfer experiment retains the original memory charge and has only been tested on x86-64 without memory cgroups.
The timing results apply to a synthetic, single-threaded workload on a Linux guest with Btrfs assertions enabled.
They exclude materialization, remote storage, the application, and production concurrency.
Before considering deployment, exercise writeback failures, reclaim and memory cgroups, concurrent writers, writable mappings, direct I/O, truncation, filesystem stress and checksum failures with lock debugging and xfstests.
Using existing advice flags is a lab convention.
An explicit per-operation API would avoid implicit interactions between file handles and callers.

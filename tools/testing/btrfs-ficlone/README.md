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
A mismatch discards the private page and emits a rate-limited warning.
Both switches are read-only after boot and default to off.
The benchmark formats the guest filesystem with CRC32C and uses the same patched kernel for `on` (copy only) and `checked` (copy plus validation).

The experiment handles distinct inodes, an initially empty destination, zero offsets, a whole-file clone up to 64 MiB, and a filesystem sector size equal to the page size.
A whole-file range clone can reach the same code.
An incomplete final page takes the usual read path.
The 64 MiB limit bounds work per operation in this experiment.
Anyone enabling this boot switch pays the copy cost on all eligible clones, including ones nobody reads.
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
This changes one byte in the private copy of page 1 before comparison.
Keep the resulting kernel separate from the timed images.

```bash
set -eu
make -C linux ARCH=x86_64 O="$PWD/out" -j12 CFLAGS_reflink.o="-include $PWD/inject.h" bzImage
cp out/arch/x86/boot/bzImage fault
```

In the KVM environment, run from the same directory.
The mismatch guest requires the middle page of a three-page file to stay uncached, exactly 4096 bytes of read I/O, and an exact match with the original data.
The remaining guests cover all six permutations of the three timed modes.
Adjust the CPU list to available cores.
Use a fresh directory for the logs so an incomplete rerun cannot mix with the earlier data.

```bash
set -eu
taskset -c 3-6 bash run.sh mismatch >mismatch.log 2>&1
tr -d '\r' <mismatch.log | grep -Fx "PASS mismatch"
mkdir series
i=0
orders=(
    "stock on checked"
    "on checked stock"
    "checked stock on"
    "checked on stock"
    "stock checked on"
    "on stock checked"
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

1. Time in `ioctl(FICLONE)`, including any required source writeback.
2. First buffered `pread` of the destination.
3. SHA-256 of the read buffer, checked against the reference.
4. Second buffered `pread` as a stand-in for accessing the file during upload.
   No network transfer runs.

The `raw.csv` columns `n`, `src_hot` and `dst_hot` give the requested bytes and residency from `mincore` before and after cloning.
The three `*_bytes` fields are completed reads from the guest's virtio disk in bytes, including any metadata I/O.
They do not establish physical media reads on the host.
The `*_ns` fields exclude cache and block-counter probes.
The combined medians in `medians.csv` sum phases per trial first.
The quartiles cover clone plus first read plus hash.
For each fresh or synced repetition, `retention.csv` also reports a mix with one file of each size.
The mix sums durations within each boot and repetition before taking the median across repetitions.
For each phase combination, the fraction retained is (stock time minus checked time) divided by (stock time minus copy-only time).
A small denominator can amplify noise, and ratios are left unclipped.
The report omits percentages when copying saved no time.
Wall times include scheduling and host load, and SHA-256 time varied between runs.
The counters and residency are the clearest evidence of the mechanism.

Each boot also checks shared extent identity via FIEMAP, independent writes, cold readback after eviction, a partial final page, holes, destination overwrite and a mapped source.
Checked boots also exercise a pair of files created without data checksums.
The guest checks for dirty or writeback pages on the cloned destination with `cachestat` before the first timed read.

## Limitations

Checked mode compares RAM with the stored checksum and retains the application-level SHA-256 check.
Neither warmed mode forces a storage read to detect a failing device or corrupted on-disk data.
This matters for applications that rely on the first read to expose storage errors.
The patch still holds inode locks while copying and duplicates resident memory.
The timing results apply to this synthetic, single-process Linux guest with Btrfs assertions enabled.
They exclude materialization, remote storage, the application, and production concurrency.
Before considering deployment, exercise writeback failures, reclaim and memory cgroups, concurrent writers, writable mappings, direct I/O, truncation, filesystem stress and checksum failures with lock debugging and xfstests.
A per-operation opt-in would let immediate readers request the work without slowing every clone.

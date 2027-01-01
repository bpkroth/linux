# Reusing a sealed file's buffered read cache on Btrfs

This is an experiment for disposable, single-user VMs.
The kernel patches are based directly on [Linux 4282ca8931bb](https://github.com/torvalds/linux/commit/4282ca8931bb8199f569bb2bb46752b22b6b31f4).
See [measurements](RESULTS.md) for costs and [design notes](UPSTREAM.md) for the upstream questions.

The filesystem keeps one ordinary cache per inode.
On a bound open file description, eligible buffered reads of the clone consult and fill the original's cache.
This works with a cold donor, respects ordinary reclaim and leaves mmap on the clone.
No folio has multiple owners.
The private ioctl, boot switch, privilege check and trust assumptions are test scaffolding.
Do not install this kernel on a host.

## Protocol

1. Write the original once and close all writable handles.
   Use an O_RDONLY descriptor as a caller with write permission to issue FS_IOC_ENABLE_VERITY.
   The tests use version 1, SHA-256, 4096-byte blocks and no salt.
2. Use FICLONE on a new writable destination.
   Close it, reopen read-only, check that FS_IOC_MEASURE_VERITY returns ENODATA, then enable verity independently.
   Neither the source seal nor the binding is inherited.
3. With the test kernel's btrfs.verity_cache=1 and CAP_SYS_ADMIN, call `ioctl(clone_fd, BIND_CACHE, &original_fd)`.
   The private test number is declared in [bench.c](bench.c).
   Keep a canonical donor for the whole history.
   A new open needs a new binding.
   A duplicate of an existing descriptor shares its binding.
4. The benchmark asks the kernel to discard the newly sealed clone's local pages using POSIX_FADV_DONTNEED.
   This is best effort and separate from correctness.
   Use ordinary synchronous pread for the measurement.

## Reproduce

Use an isolated x86-64 environment with KVM access, make, GCC with static libc, flex, bison, bc, libelf and OpenSSL development headers, cpio, xz, QEMU system x86, btrfs-progs and Python 3.10+.
The recorded run used Ubuntu 24.04 build tools and a fixed four-CPU affinity mask for the timing guests.
Each runner creates a fresh sparse 3 GiB file under its working directory and removes only that file on exit.
Run from a fresh writable output directory, separate from both kernel trees.
Use an unmodified checkout of the base revision as STOCK and the root of this branch as SRC.
Set both environment variables to absolute paths.

```bash
set -eu
d="$SRC/tools/testing/btrfs-immutable-cache"
out="$PWD"
cat "$d/guest.config" "$d/debug.config" > "$out/combined.config"

# Build a kernel and collect the image for the selected guest.
build_guest() {
    local tree=$1 name=$2 fragment=$3
    mkdir "$out/$name"
    make -C "$tree" ARCH=x86_64 O="$out/$name" KCONFIG_ALLCONFIG="$fragment" allnoconfig
    make -C "$tree" ARCH=x86_64 O="$out/$name" -j14 bzImage
}
build_guest "$SRC" patched "$d/guest.config"
build_guest "$STOCK" pristine "$d/guest.config"
build_guest "$SRC" diagnostic "$out/combined.config"
build_guest "$STOCK" control "$out/combined.config"

# Each guest has one statically linked init program.
make_guest() {
    local dir=$1 payload=$2
    mkdir "$dir"
    (
        cd "$dir"
        cp "$d"/*.sh .
        gcc -static -O2 -Wall -Wextra -Werror -pthread "$d/$payload.c" -o init
        "$out/patched/scripts/gen_init_cpio" "$d/initramfs.list" > guest.cpio
    )
}
make_guest timing bench
make_guest races stress
cp patched/arch/x86/boot/bzImage timing/sharing
cp pristine/arch/x86/boot/bzImage timing/stock
cp timing/sharing races/sharing
cp diagnostic/arch/x86/boot/bzImage races/debug
cp control/arch/x86/boot/bzImage races/pristine
(cd timing && bash series.sh && python3 "$d/summarize.py")
(
    cd races
    bash stress.sh sharing bind > normal.log 2>&1
    bash stress.sh debug bind > checked.log 2>&1
    mkdir comparison
    cp pristine comparison/debug
    cp stress.sh guest.cpio comparison/
    (cd comparison && bash stress.sh debug control > ../control.log 2>&1)
    grep -HE 'PASS|FAIL|BUG:|WARNING:|panic|KCSAN:|lockdep' ./*.log
)
```

The timing runner refuses to reuse the series directory.
It requires an explicit PASS, since QEMU can exit successfully after a guest failure.
The summary validates every size and phase, the cold-cache precondition, stage sums and guest diagnostics, then writes trials.csv and medians.csv.
The stress runs require manual log review even if the final PASS appears.
Inspect the full reports, including those on the pristine control.
The guest has no network and only the disposable virtio disk.
The cgroup and mount operations are performed by the guest's PID 1 and child.

## Reading the logs

* SETUP records size in bytes, clone or link nanoseconds, destination seal nanoseconds, destination seal device bytes read and bind plus drop nanoseconds.
* ROW records size, phase, timed nanoseconds, device bytes read, original and alias resident 4 KiB pages by path, cumulative cgroup pgscan, pgsteal and workingset_refault_file, and device bytes read during the residency probe.
* The pressure test runs only at 8192 KiB.
  Its cgroup counter deltas span the end of the second cold-history pass through the end of recovery.
* The stock boot is a smoke test.
  Use plain, sealed, shared and linked on the same binary for comparisons.
  The subvolume, UID, process and security domain are the same throughout.

# Sharing cached pages across Btrfs file clones

This branch is a VM experiment.
It contains a reproducible adapter for the [GenseeAI TClone kernel](https://github.com/GenseeAI/os4agent/tree/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow) and a benchmark.
Building the enclosing mainline tree alone produces the stock control.
Keep the modified kernels inside disposable guests with synthetic data.

[Results](RESULTS.md) cover newly written and previously flushed files from 1 KiB to 8 MiB.
[Prior art and integration risks](PRIOR-ART.md) track kernel discussions, related implementations, developer branches and MM changes.

## Why use layers

FICLONE creates an independent inode when the caller gives it a new file.
Ordinary Btrfs shares the underlying extents, while an ordinary cache lookup on the new inode misses.
Copying the pages preserves warm reads but duplicates memory.
Transferring ownership works well for a single handoff and makes reads of the old path expensive.

Here a filecow layer owns clean pages.
Each clone can resolve the same offset to the same physical page and install its own lookup entry.
Private changes use the underlying filecow implementation's copy-on-write mechanisms.
The working set therefore has one copy of each unchanged payload plus per-inode, per-layer and per-alias overhead.

The first patch adds `btrfs.filecow_ficlone=1` to the 7.0.1 filecow tree.
It runs after successful Btrfs cloning and destination invalidation in `btrfs_clone_files()`.
This is a hook for qualifying whole-file clones, including an equivalent whole-range request, without a new ioctl.
It requires the same subvolume, distinct inodes, zero offsets, an initially empty destination, page-sized sectors, no encryption or verity, no mapped source or destination, no known source writeback error and no remaining destination pages.
Without the verification option it requires an aligned length.
The same-root path is enabled in both filecow extent comparators.
The hook is off by default and requires filecow itself to be enabled.

The second patch adds `btrfs.filecow_verify=1`.
For each attachment it walks the destination extent map and obtains stored sector checksums in groups of up to 256.
It checks every source folio, including inherited aliases, against the corresponding destination checksum under an individual folio lock.
It requires clean, up-to-date order-0 pages and rejects mapped or possibly DMA-pinned pages.
A partial final page must have zero padding beyond EOF and match the full sector checksum.
The scan is limited to 64 MiB.
A missing or busy page, missing checksum, hole, unsupported encoding or mismatch skips sharing for the **entire file**.
Cloning still succeeds if the underlying Btrfs operation succeeded.

This is a cost experiment under a single-threaded write-once workload.
There is a gap between releasing each folio lock and attaching the layer.
This check cannot establish a stable file version in the presence of competing operations.
Checksums validate matching bytes in RAM against metadata and cannot detect subsequent media corruption without reading storage.
No new on-disk format is needed.

## Reproduce in a disposable x86-64 environment

Use a Linux kernel build environment with GCC, make, binutils, flex, bison, bc, libelf, OpenSSL, static libc, GNU patch, Git, Python 3.10+, QEMU/KVM and btrfs-progs.
The recorded build used Ubuntu 24.04 and GCC 13.3.
No host filesystem is mounted in the guest.
The launcher creates and formats a fresh sparse 2 GiB disk image and removes only that image on exit.
Run the builds and userspace tools unprivileged.
Use a fresh output directory per kernel and a fresh working directory per series.

| Image in the run directory | Source |
| --- | --- |
| `mainline` | Linus's tree at `4282ca8931bb8199f569bb2bb46752b22b6b31f4` |
| `transfer` | The earlier [v7.0 copy and transfer lab](https://github.com/bpkroth/linux/tree/dcbea3c21de80edce8c01df16e763cf16ab2ab29/tools/testing/btrfs-ficlone) at `dcbea3c21de80edce8c01df16e763cf16ab2ab29` |
| `filecow` | Unmodified `linux-pagecache-cow` at `GenseeAI/os4agent` commit `e8fd10912e41ec645c383b9d5be11686859168d7` |
| `adapted` | A fresh copy of that subtree with this directory's adapter applied |

For the original reference series use the harness at `52323488cd3932cc4b00632e54536cc48fe07c64` and only the first patch.
For the size series use this revision and both patches.
In the commands below `lab` is the absolute path to this directory and `os4agent` points to the pinned checkout.
Run each command with error checking enabled.

```bash
set -eu
test "$(git -C "$os4agent" rev-parse HEAD)" = e8fd10912e41ec645c383b9d5be11686859168d7
mkdir candidate
git -C "$os4agent" archive HEAD:linux-pagecache-cow | tar -x -C candidate
bash "$lab/apply-adapter.sh" "$PWD/candidate" verified
```

Use `reference` in place of `verified` for the first patch only.
The patch files use zero context.
The script verifies the SHA-256 of each input and output, so run the script on the exact source revision.
The original harness's apply script always applies just the first patch.

For each build, set `src`, `out` and `image` to absolute paths for the source, a separate build directory and the desired bzImage name.
Set the variable `fragment` to the v7.0 lab’s guest.config for the transfer control and to this directory’s guest.config for the others.
The extra FILECOW option in the included fragment is for the TClone-based kernels.

```bash
mkdir "$out"
make -C "$src" ARCH=x86_64 O="$out" KCONFIG_ALLCONFIG="$fragment" allnoconfig
make -C "$src" ARCH=x86_64 O="$out" -j14 bzImage
cp "$out/arch/x86/boot/bzImage" "$image"
```

In the run directory place the four images above and set `mainline_out` to the mainline build directory.
For the size suite only mainline, transfer and adapted are used.

```bash
cp "$lab"/{run.sh,series.sh} .
gcc -O2 -static -Wall -Wextra -Werror "$lab/probe.c" -o init
"$mainline_out/scripts/gen_init_cpio" "$lab/initramfs.list" >guest.cpio
bash series.sh sizes
python3 "$lab/summarize.py" sizes
```

For the reference run use `bash series.sh` and the current summarizer with argument `reference`.
Both use two virtual CPUs, 1536 MiB guest memory, virtio-blk with cache=none, 4 KiB Btrfs sectors and CRC32C.
The recorded QEMU processes were restricted to the same four host CPUs throughout.
Each mode occupies each order position once over six rounds.
Each suite produces `series/*.log`, `raw.csv` and `medians.csv`.
The summarizer checks the expected boots, labels, sizes, explicit warning markers and PASS records before writing reports.
An ACPI generic-netlink initialization message appears on these minimal kernels.

## Read the counters

* `mainline` is the newer upstream reference.
  `filecow` is the unmodified developer kernel with filecow enabled.
  `disabled`, `adapted` and `verified` in the size series are the **same kernel image** with filecow active and the FICLONE hook off, on, or on with sector verification.
  `checked` and `move` are the same earlier v7.0 image with verified copying or verified ownership transfer.
  Only move issues source NOREUSE and destination WILLNEED before cloning.
* `clone_ns` sums the ioctl and any move advice.
  `first_ns` sums the first buffered pread of each destination.
  Their sum per boot gives `clone_first_ms`.
  This excludes initial writes, explicit pre-flushing, directory creation, opens, closes, validation, instrumentation, source rereads and the reverse-order destination reread.
  See `again_ns` for the latter.
* `clone_io`, `first_io`, `source_io` and `again_io` are guest vda sectors read times 512 in the corresponding windows, including any metadata reads.
  These windows include path opens and closes.
  `read_mib` sums all four windows.
  No application upload or physical device telemetry is involved.
* After the timed phases the guest maps all paths in that history concurrently, checks all bytes and samples every present PFN from /proc/self/pagemap.
  `matching_source` counts clone pages with the same PFN as the original at that offset.
  `frames_mib` counts distinct observed 4 KiB data frames, excluding all metadata and test buffers.
  `probe_io` accounts for any reads during this probe.
  Only then does the size test sync and check FIEMAP_EXTENT_DATA_INLINE for each file.
  Filecow debug counters in a multi-size boot cover all sizes together.

To repeat the negative control, in a separate candidate copy flip one bit of the temporary expected checksum before loading `expected` in `filecow_verify_clone()` with `cache->sums[slot * fs_info->csum_size] ^= 1;`.
Rebuild only that disposable guest, install it as `adapted` in a separate run directory and run `bash run.sh verified fanout`.
Expect eight mismatch warnings, no forks, 64 MiB of destination reads and a PASS.
Never mix this control with the timing series.

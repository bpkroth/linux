# Copying fs-verity metadata on cross-subvolume reflinks

**For existing, cached 8 MiB blobs, copying the seal and binding the cache came about 3% above the hard-link median for publication plus first read.**
The warm 16-file batch took 41.2 ms versus 40.0 ms.
The observed ranges overlapped at 35.2–49.4 ms and 39.1–45.5 ms.
The individual publication step remained about four times as expensive.
Small files showed a larger relative metadata penalty.

## Test design

The [guest](bench.c) creates a blob subvolume and two independent writable Btrfs destination subvolumes on a single mount.
It writes and seals the blobs once, calls syncfs and retains the hot cache.
It publishes one quarter of the blobs to each destination per wave, reads the newly published files and takes a real read-only Btrfs snapshot after each batch.
Four waves give eight snapshots.
This measures reuse of an existing sealed store and excludes its original construction.
It also excludes directory setup, verification probes, close and unmount time.
Each publication includes getting a usable read fd, the clone or link, sealing, any binding and name installation.
No destination is individually fsynced.
A separate column accounts for snapshot creation.
Each timed read uses one full pread and is checked byte for byte outside the timer.

The large case uses eight distinct 8 MiB blobs, giving 16 live placements and 40 additional snapshot paths.
A history scan of 56 paths reads 448 MiB of logical content backed by 64 MiB of distinct file data.
Each small-file case uses 32 blobs, 64 placements and 160 snapshot paths.
All numbers are medians of four boots per mode, using one kernel build with rotated order over 24 fresh filesystems.
Combined times are calculated within a boot before taking medians.
Small differences are descriptive and the experiment does not establish statistical equivalence.

| Mode | Publication | Which readers bind to the original? |
|---|---|---|
| links | Same-subvolume hard links to sealed blobs | None |
| plain | Ordinary writable FICLONE from sealed blobs | None |
| rescan | FICLONE to a tmpfile, reopen read-only, independently enable verity and discard duplicate data | Live and snapshot paths |
| copy | FICLONE_VERITY and linkat | None |
| bound | FICLONE_VERITY and linkat | Live and snapshot paths |
| ideal | Same-subvolume hard links to sealed blobs | Snapshot paths only |

Cross-subvolume linkat failed with EXDEV in the correctness test.
For both hard-link controls the two live targets are directories within the blob subvolume.
Each snapshot captures that common root, including unrelated paths, and the scan visits only its corresponding target directory.
These are references for the cost of sharing a live inode.
Their snapshot layout cannot implement two independently snapshotted destination subvolumes.
The ideal control additionally uses the experimental binding on snapshots.
All modes use the same patched kernel, including controls that only call ordinary syscalls.

## Existing hot blob store

Times are milliseconds for the entire 16-placement batch.

| Mode | Publish | First read | Combined | Eight snapshot calls | Combined including snapshots | Guest MiB read during publish / first read |
|---|---:|---:|---:|---:|---:|---:|
| links | 1.61 | 38.5 | 40.0 | 104.7 | 145.6 | 0 / 0 |
| plain | 1.43 | 297.6 | 299.2 | 94.0 | 392.9 | 0 / 128 |
| rescan | 619.45 | 26.8 | 646.0 | 95.4 | 739.2 | 128 / 0 |
| copy | 5.55 | 690.7 | 696.3 | 85.3 | 782.8 | 0 / 128 |
| bound | 6.40 | 34.8 | 41.2 | 94.8 | 136.5 | 0 / 0 |
| ideal | 1.36 | 37.4 | 38.5 | 96.4 | 139.7 | 0 / 0 |

The new bound path removed 128 MiB of reads from admission, cut publication by about 97× relative to independent sealing and reduced publication plus first read by 15.7×.
On its own the metadata copy moves the first data read to the consumer.
The unbound clone still has to read and verify its own data, and in this run it cost slightly more overall than rescan with binding.
The two optimizations solve distinct problems.
On warm blobs, publication averaged about 400 microseconds per bound placement versus 101 microseconds per hard link, based on the medians.

## What happens with cold sources?

After a full close, unmount and remount the guest opens the sources and directories, checks for zero resident data, publishes the same objects under new names and reads them.
This is a separate batch without snapshot calls.

| Mode | Publish ms | Publish device MiB | Publish plus first read ms | Total device MiB |
|---|---:|---:|---:|---:|
| links | 0.52 | 0 | 335 | 64.64 |
| plain | 1.22 | 0.016 | 229 | 128.09 |
| rescan | 620.02 | 128.148 | 982 | 192.68 |
| copy | 10.02 | 0.609 | 669 | 128.69 |
| bound | 9.79 | 0.609 | 343 | 64.70 |
| ideal | 0.29 | 0 | 332 | 64.65 |

Every cold copy and bound publication ended with **zero resident source and destination data pages** before the first read.
The wider device-counter window, including checks and residency probes, measured 0.609375 MiB for all eight large copy and bound trials.
These are guest device reads, including metadata.
With SHA-256 and 4 KiB blocks each 8 MiB source has 16 leaf hash blocks and one upper block.
This implies 68 KiB of tree blocks to copy per inode, or 1.0625 MiB for 16 placements.
Two destinations can reuse already-read source metadata.
This arithmetic describes logical tree bytes, without measuring actual storage write amplification.

In this cold placement batch plain reflinks finished sooner despite more I/O.
The cost of verifying data on first read matters when the fan-out is only two.
The result changes with the number of readers per blob.

## Cold live paths plus all snapshots

A separate full remount precedes the 56-path history scan.
The time includes reopening the blob and destination directories, all sources and all paths, binding when requested, and reading all paths.
The warm column is a second sweep.
The final columns show the second additional sweep under a 128 MiB cgroup v2 memory.max cap.
The expected byte array was pre-touched by the parent outside the capped worker's group.

| Mode | Cold ms | Cold MiB | Warm ms | Capped ms | Capped MiB |
|---|---:|---:|---:|---:|---:|
| links | 1,924 | 385.22 | 108 | 1,703 | 352.82 |
| plain | 951 | 448.41 | 91 | 968 | 447.88 |
| rescan | 408 | 65.45 | 63 | 65 | 0 |
| copy | 2,104 | 449.91 | 89 | 2,030 | 448.00 |
| bound | 385 | 65.43 | 62 | 66 | 0 |
| ideal | 397 | 65.18 | 62 | 60 | 0 |

Ordinary hard links share a cache inside their original subvolume.
After snapshotting, the eight snapshot roots have independent mappings.
This explains the control's approximately 64 MiB of live data plus 320 MiB of snapshot reads.
The bound implementation recorded 16,384 resident source data pages and zero alias pages after the cold sweep.
Plain and copy had 114,688 alias pages each.
At 4 KiB per page the difference is 384 MiB of file data.
mincore does not count Merkle pages past EOF, page tables or other kernel memory.
A per-path sum double-counts repeated hard links, so it cannot be used to measure memory for those controls.

## Small files

Each initial column includes publishing and reading 64 live paths, excluding the snapshot calls.
The history columns include reopening and reading 224 paths after remount.
All times are milliseconds.

| KiB | Initial links | Initial plain | Initial rescan | Initial bound | History plain | History bound |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2.07 | 3.18 | 12.26 | 6.72 | 15.14 | 18.04 |
| 2 | 2.22 | 3.74 | 12.79 | 7.54 | 18.87 | 29.69 |
| 3 | 2.26 | 18.54 | 29.77 | 6.64 | 52.48 | 28.45 |
| 4 | 2.40 | 17.08 | 33.72 | 7.62 | 48.85 | 26.79 |
| 6 | 4.92 | 19.78 | 43.52 | 8.92 | 57.96 | 38.24 |
| 16 | 3.13 | 23.26 | 45.09 | 7.05 | 63.14 | 36.32 |
| 64 | 4.14 | 34.54 | 87.84 | 8.71 | 118.12 | 66.40 |

The smallest two sizes are consistent with inline Btrfs data.
Creating another inode and descriptor still has a cost for a single block even when there are no tree blocks to copy.
This is a workload-specific crossover and should be checked with actual file counts and access patterns.

## Validation and limits

* All 24 timed guests completed all eight sizes, with byte checks and verity measurements where applicable.
  Five small-file post-publication observation windows recorded one additional 16 KiB device read each.
  The harness records these separately because device-level counters can change during a probe even when no file data is populated.
  It still requires zero data residency after cold metadata-copy publication.
* [edges.c](edges.c) checked empty, inline, one-block, partial-tail, multi-level and sparse files with salted SHA-256 and SHA-512 cases.
  It compared kernel measurements, descriptors and tree bytes, checked independent permissions and write rejection, and read snapshot data after unlinking both live paths, closing the donor, unmounting and reopening without binding.
* Normal and lockdep-enabled guests passed the scope and edge checks, including four processes publishing competing temporary clones with exactly one winner.
  With cross-root support off a same-root clone succeeded and the cross-root request failed with EXDEV.
  The two modified Btrfs objects also compiled with Btrfs modular and fs-verity disabled.
  That configuration was not linked or booted.
* These are single-user VM measurements and bounded checks.
  No KCSAN rerun, full filesystem test suite, failure-injection campaign, production storage test, EROFS or composefs benchmark is included.
  See [open work](README.md#before-an-rfc).

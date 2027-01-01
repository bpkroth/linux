# Write-once reflink measurements

**The best reason to share is to keep the whole history hot with one set of data pages.**
In this guest, every checked, non-inline clone mapped the same physical pages as its original and required no guest disk reads.
At 1 and 2 KiB all files were inline and every variant already avoided disk reads.
See [how the counters work](README.md) and [the design constraints](PRIOR-ART.md).

## Growing histories

For each small size, start with eight distinct files.
Create eight more directories, adding eight unique files to each and reflinking every older object from the previous directory.
That gives 72 writes, 288 clones and 360 paths per size in each boot.
For 8 MiB use one new file per generation, giving nine writes, 36 clones and 45 paths.
There are no edits to published files.
Read every new clone immediately, then reread all originals and revisit every clone in reverse generation order.
Each size uses new data in a distinct directory on the same guest filesystem, in ascending size order.

### Write once and close

These are medians of clone plus first destination read in milliseconds, summed across the history in each of six boots per mode.
No warm-up read or explicit flush precedes cloning.
The last column shows **all** guest reads in the measured windows for the same-image disabled control.
Verified sharing had zero in every row, in every boot.

| File | Mainline | Hook off | Checked copy | Move | Sharing, aligned only | Verified sharing | Off, MiB read |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 KiB | 4.62 | 3.10 | 2.35 | 4.52 | 4.39 | 3.01 | 0 |
| 2 KiB | 4.49 | 4.90 | 5.03 | 4.79 | 4.47 | 5.49 | 0 |
| 3 KiB | 48.11 | 47.86 | 44.24 | 46.83 | 49.81 | 16.14 | 1.125 |
| 4 KiB | 52.03 | 48.05 | 16.39 | 15.88 | 14.92 | 14.65 | 1.125 |
| 6 KiB | 50.02 | 54.34 | 55.04 | 57.02 | 55.65 | 17.21 | 2.25 |
| 16 KiB | 65.25 | 64.27 | 24.18 | 20.85 | 25.47 | 23.72 | 4.5 |
| 64 KiB | 152.84 | 161.51 | 49.19 | 45.23 | 45.10 | 39.83 | 18 |
| 8 MiB | 784.85 | 695.75 | 316.07 | 266.46 | 219.98 | 279.83 | 288 |

### Flush each new cohort before cloning

The same workload uses syncfs after publishing each group of new objects, outside the measured intervals.
There is still no warm-up read.
Timing units and mode order are the same.

| File | Mainline | Hook off | Checked copy | Move | Sharing, aligned only | Verified sharing |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 KiB | 6.72 | 6.24 | 6.40 | 6.47 | 6.44 | 6.65 |
| 2 KiB | 7.72 | 6.47 | 8.65 | 9.71 | 6.79 | 7.79 |
| 3 KiB | 66.16 | 72.55 | 65.91 | 67.95 | 64.57 | 7.40 |
| 4 KiB | 52.61 | 51.89 | 11.72 | 6.68 | 5.73 | 7.31 |
| 6 KiB | 61.67 | 61.61 | 69.02 | 74.36 | 57.90 | 9.02 |
| 16 KiB | 75.49 | 61.75 | 10.40 | 8.12 | 6.68 | 9.41 |
| 64 KiB | 144.03 | 154.72 | 24.67 | 14.51 | 11.23 | 16.45 |
| 8 MiB | 663.56 | 642.63 | 200.90 | 142.65 | 95.71 | 146.38 |

The two suites above used 72 boots plus five separate checked-sharing controls.
Small timing differences are noisy.
For example, verified 4 KiB histories ranged from 11.49 to 18.79 ms without pre-flushing.
Compare the same-image modes to isolate the switch.
Comparisons to the earlier copy and transfer prototypes include kernel changes.

* **Tiny inline files.** FIEMAP confirmed that all 1 and 2 KiB files here were inline.
  They had 360 distinct cached frames, zero shared frames and zero guest reads even in the controls.
  Hot Btrfs metadata already contained their data.
  This threshold depends on the filesystem settings, layout and encoding.
* **Partial final pages.** All 3 and 6 KiB files used regular extents.
  The previous copy prototype checks only complete pages, so it still read 1.125 MiB at each of these sizes.
  The new check includes the final sector.
  Those timing gains combine better coverage and sharing, so extending copy to tails would be a useful control.
* **Memory.** For 4 KiB files the verified run used 72 distinct data frames instead of 360 (288 KiB versus 1,440 KiB).
  At 6 KiB the counts were 144 versus 720.
  At 8 MiB the 73,728 clone pages all matched the source offsets and the 92,160 virtual pages occupied 18,432 distinct frames (72 MiB versus 360 MiB).
  This 80% reduction reflects the chosen history, excluding metadata and alias costs.
  Frame sampling caused zero guest reads.
* **Ownership transfer.** In the 8 MiB write-and-close histories, move finished the initial operations slightly earlier than verified sharing.
  Revisiting originals read 64 MiB and revisiting older destinations read 224 MiB.
  The reverse destination pass alone took a median 429.1 ms for move versus 40.0 ms for verified sharing.
  Moving ownership deferred the I/O in this workload.
* **Verification cost.** For the aligned 8 MiB histories verification retained 87% of the time saved by sharing without a pre-flush and 91% after a pre-flush.
  The fraction is (off minus verified) divided by (off minus aligned sharing), using the medians.
  After pre-flushing, 4, 16 and 64 KiB retained about 95–97%.
  Fresh small-file timings were too variable to resolve a small checksum cost.
  There is no matching unchecked tail implementation for 3 and 6 KiB.

## Independent reference suite

The first adapter and harness at `52323488cd39` ran 108 measured boots and 15 single-boot controls.
The warm cases use fdatasync, close, reopen and verify each original before the first clone.
The fresh case only writes and closes.
All objects are 8 MiB.
Fanout creates eight children of one original.
The incremental cases add one object per generation and clone from the preceding directory.

| Workload | Mainline | Original filecow | Hook off | Checked copy | Move | Sharing, aligned only |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Warm fanout | 133.72 | 132.80 | 136.61 | 29.95 | 127.73 | 13.00 |
| Warm incremental | 569.06 | 590.67 | 559.95 | 154.29 | 117.43 | 72.00 |
| Fresh incremental | 736.46 | 808.74 | 774.51 | 322.19 | 274.00 | 200.86 |

In each of the growing shared histories the kernel reported 36 forks, eight layer allocations and 28 reuses.
The ninth original is never cloned.
The original filecow implementation shared the data for eight writable subvolume snapshots in its control but performed no filecow forks for ordinary FICLONE.

## Boundaries and controls

* Chain and deferred reads both shared one 8 MiB set of frames across nine paths with the adapter and zero guest reads.
* With the original evicted by DONTNEED before the first fanout clone, both sharing modes fell back.
  The destinations read 64 MiB and the original read another 8 MiB.
  This implementation only exploits resident data at clone time.
* A separate boot per tested sharing mode wrote a byte into one child and another byte at a different offset in the original.
  All three files contained exactly the expected data before and after an unmount and remount.
  These are smoke tests, not concurrency coverage.
* One additional build changed a bit in the in-memory expected checksum buffer for each attempted clone.
  All eight attempts warned, no layer was attached, the eight children read 64 MiB and all bytes matched.
  The injected fault never changed the data or checksum tree on disk.

All 200 regular boots and the separate negative control passed.
These are synthetic, single-threaded QEMU/KVM measurements with debug checks enabled, enough guest memory and no cache pressure.
They do not estimate an application's total runtime, production storage throughput or host-wide memory use.

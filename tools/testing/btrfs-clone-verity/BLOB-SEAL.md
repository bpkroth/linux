# Sealing a Btrfs blob without a Merkle tree

This is an experimental, privileged, single-domain extension of [the verity-clone lab](README.md).
Use only disposable guest filesystems.
The first successful seal enables a private incompatible on-disk feature for the **entire filesystem**.
Stock kernels and tools have no contract for this format.
There is no upgrade, downgrade or unseal implementation.

## What the ID means

The [seal path](../../../fs/btrfs/file.c) assigns a random UUID to a regular file once.
The UUID identifies the original sealing event and its immutable descendants within one trusted filesystem.
There is no caller-supplied ID, content scan, per-block hash lookup or persistent donor pointer.
Equal bytes sealed twice receive independent IDs.
Uniqueness is probabilistic.
A digest can authenticate the bytes against an independently trusted value.
A UUID depends on correct enforcement of the seal and trustworthy metadata.
Ordinary Btrfs checksums still apply.
They do not record whether a write took place.

Use the private ioctl definitions from [guest.h](guest.h).
The following shows the sequence with error handling omitted.
Open the original read-only after dropping all writers.

```c
unsigned char id[16];

ioctl(blobfd, SEAL_BLOB);
ioctl(blobfd, GET_BLOB_ID, id);
int fd = ioctl(dirfd, FICLONE_SEALED, &blobfd);
ioctl(fd, BIND_CACHE, &blobfd);    /* optional */
linkat(fd, "", dirfd, "asset", AT_EMPTY_PATH);
```

* `SEAL_BLOB` denies writers, serializes with inode changes, waits for ordered writes, and records the seal and UUID in a Btrfs transaction.
  A successful ioctl does not by itself promise crash durability.
  The seal covers data and size.
  Names, permissions and links can change independently.
  A pre-existing hard link sees the same seal because it names the same inode.
* `FICLONE_SEALED` requires an already sealed source.
  It uses a fresh internal unnamed file, blocks competing writers during construction, requests a full clone, checks the copied length, drops the private writer and installs the inherited ID before returning a read-only descriptor.
  This keeps the two inodes independent.
  Ordinary `FICLONE` from a sealed source still makes a mutable copy without the ID.
  Partial clones cannot transfer the seal.
* The branches share the same explicit `BIND_CACHE` operation.
  Matching ID and size allow the synchronous buffered read path to use the designated donor mapping.
  Verity digest and UUID are separate identity domains.
  Binding requires the existing privilege, mount, root-policy, owner and read-access checks.
  It lasts for the open file description.
  After a remount, userspace can obtain the IDs again and select any surviving readable matching donor.
  No binding or cache data survives an unmount.
  There is no automatic lookup index, shared mmap or general-purpose CoW folio here.

## Representation and limits

The test format uses private incompat bit 60, an upper inode flag and 16 of the 32 reserved bytes of [btrfs_inode_item](../../../include/uapi/linux/btrfs_tree.h).
The in-memory Btrfs inode also gains a 16-byte field, including for unsealed files.
The inode read, normal write, delayed write and tree-log paths carry the UUID.
Native snapshots inherit the inode item without per-file work.
A snapshot taken before sealing retains its earlier state.
No reference to the original subvolume is required for an unbound read.
The test kernel refuses Btrfs send on a filesystem with the private feature.
A real send protocol would need to preserve clone groups without accepting untrusted IDs into the receiver's namespace.

The `btrfs.blob_seal=1` switch permits creation.
Readback and write protection remain in effect when it is off.
The existing lab flags enable cross-subvolume operations under one mount and explicit cache binding.
All special ioctls require `CAP_SYS_ADMIN`.
Do not share caches across trust domains.
The ID supplies no authorization, and donor selection changes the source of I/O errors, memory charges and cache observations.
A realistic implementation needs separate policy for these effects.

## Workload

The [guest benchmark](bench.c) uses an immutable store, two independently snapshotted destination subvolumes, four incremental waves and eight read-only snapshots.
Each wave adds new files without changing existing ones.
For each small size, 32 distinct files yield 64 live placements and 160 additional historical paths.
For 8 MiB files there are eight originals, 16 placements and 40 snapshot paths.
That history contains 448 MiB of logical data and 64 MiB of distinct bytes.

The [series](series.sh) rotates six modes across 24 fresh Btrfs filesystems under one timing kernel, with four vCPUs, 2 GiB RAM, a virtio disk using cache=none and CRC32C.
Numbers are medians of per-boot totals.
The device counter includes guest metadata, file data and verity data.
It does not identify physical host media traffic.
Content and identity checks are outside the timed reads and placement calls.
Publication includes cloning, sealing the destination, any binding and linkat, without a per-file fsync.
A remount clears data mappings between cold stages.
The [summarizer](summarize.py) checks for complete logs and empty data mappings before cold use.
These are synthetic results with four samples per mode and size.
Small timing differences should be interpreted cautiously.

| Mode | Publication | Readers explicitly bound to the original |
|---|---|---|
| bound | FICLONE_VERITY | Live and snapshot |
| light | FICLONE_SEALED | Live and snapshot |
| copy | FICLONE_VERITY | None |
| idcopy | FICLONE_SEALED | None |
| links | Same-subvolume hard links | None |
| ideal | Same-subvolume hard links | Snapshot |

Both hard-link controls place the live files in different directories of the store subvolume.
Their snapshots cover the entire common root, so they cannot supply the independently snapshotted layout.

## Initial sealing

Each cell shows **verity / UUID** medians across four boots of the bound modes.
Times cover all originals in that row, in milliseconds.
The first column of times sums the seal calls immediately after writing each file.
Ingest includes creation, writes, closing and reopening, sealing and a final syncfs.
Cold sealing uses a different set of unsealed originals, synced, closed and remounted, then opened with zero resident file pages before timing the ioctls.
Cold sealing excludes a subsequent durability operation.

| KiB per file | Files | Seal after write ms | Ingest ms | Cold seal ms | Cold seal device MiB |
|---:|---:|---:|---:|---:|---:|
| 1 | 32 | 2.16 / 0.55 | 15.2 / 14.3 | 2.12 / 0.0781 | 0 / 0 |
| 2 | 32 | 3.88 / 0.57 | 18.1 / 14.1 | 4.24 / 0.0828 | 0 / 0 |
| 3 | 32 | 3.85 / 6.94 | 19.7 / 21.2 | 8.09 / 0.0754 | 0.12 / 0 |
| 4 | 32 | 3.32 / 6.62 | 18.9 / 22.0 | 7.52 / 0.11 | 0.12 / 0 |
| 6 | 32 | 3.13 / 6.81 | 17.3 / 20.4 | 12.5 / 0.0926 | 0.25 / 0 |
| 16 | 32 | 5.55 / 10.00 | 22.5 / 25.8 | 14.9 / 0.0780 | 0.50 / 0 |
| 64 | 32 | 11.7 / 19.5 | 34.9 / 40.0 | 22.8 / 0.0801 | 2.00 / 0 |
| 8192 | 8 | 169.3 / 161.8 | 321.5 / 256.4 | 289.2 / 0.0125 | 64.1 / 0 |

## Already sealed sources

The first four data columns show **verity / UUID** for bound placements.
The hard-link reference uses verity-enabled originals within a common root.
All values are milliseconds per batch.
Hot placement includes the first read and excludes the snapshot calls unless marked otherwise.
Cold history includes reopening and binding all paths after remount, then reading them once.

| KiB per file | Publish only | Hot placement | With snapshots | Cold history | Hard-link hot placement |
|---:|---:|---:|---:|---:|---:|
| 1 | 6.40 / 3.48 | 6.53 / 3.63 | 82.0 / 88.9 | 24.5 / 11.6 | 1.99 |
| 2 | 7.23 / 3.71 | 7.37 / 3.87 | 92.6 / 95.7 | 29.0 / 19.1 | 2.26 |
| 3 | 6.53 / 2.89 | 6.72 / 3.08 | 96.0 / 97.2 | 27.7 / 14.3 | 2.20 |
| 4 | 6.43 / 3.09 | 6.59 / 3.35 | 97.6 / 94.0 | 16.3 / 13.1 | 3.11 |
| 6 | 7.25 / 2.81 | 7.42 / 3.01 | 99.9 / 89.8 | 31.3 / 13.5 | 3.18 |
| 16 | 5.99 / 2.75 | 6.32 / 3.12 | 96.2 / 85.7 | 33.2 / 12.7 | 2.41 |
| 64 | 7.15 / 3.80 | 8.34 / 5.28 | 102.5 / 97.6 | 39.6 / 21.5 | 4.92 |
| 8192 | 6.58 / 1.76 | 42.3 / 43.9 | 139.8 / 132.1 | 388.7 / 224.2 | 39.0 |

## Cache behavior on the 8 MiB files

Cold placement is a separate batch from cold history.
It publishes a second set of names after reopening cold sources, then reads the new names.
The last column counts device reads for two more history scans with the worker limited to 128 MiB.

| Mode | Hot placement ms | Hot device MiB | Cold placement ms | Cold history ms | History device MiB | Warm scan ms | Pressure MiB, pass 1 / 2 |
|---|---:|---:|---:|---:|---:|---:|---:|
| bound | 42.3 | 0 | 349.0 | 388.7 | 65.4 | 64.4 | 0 / 0 |
| light | 43.9 | 0 | 151.6 | 224.2 | 64.2 | 65.2 | 0 / 0 |
| copy | 718.9 | 128.0 | 705.9 | 2210.5 | 449.9 | 92.4 | 448.0 / 448.0 |
| idcopy | 317.5 | 128.0 | 346.8 | 990.4 | 448.2 | 72.7 | 448.0 / 447.9 |
| links | 39.0 | 0 | 359.1 | 1824.5 | 385.3 | 107.8 | 384.0 / 369.9 |
| ideal | 33.8 | 0 | 330.5 | 383.4 | 65.2 | 70.1 | 0 / 0 |

## How to read the results

* Cold, already durable originals show the most direct saving.
  For eight 8 MiB files, the ID path used 12.5 microseconds in total and zero guest device reads during the seal calls.
  Verity used 289.2 ms and 64.1 MiB.
  None of the UUID runs populated any file pages at this stage.
  At 1 and 2 KiB, verity populated 32 pages even though the median extra device reads were zero.
  Data that fits inside already loaded Btrfs metadata can be read without separate data I/O.
* A just-written source is a different workload.
  This implementation waits for ordered writes on every seal.
  Across 3–64 KiB files, ingest through syncfs took longer in the UUID mode.
  At 4 KiB the median was 22.0 ms versus 18.9 ms for 32 files.
  A follow-up should measure how much of this comes from per-inode writeback and whether batching can preserve the same semantics.
  The large-file cold-seal result is not an estimate of ingest throughput.
* Repeated publication benefits small files.
  At 4 KiB, 64 placements with first reads took 3.35 ms with the ID, 6.59 ms with copied verity metadata and 3.11 ms with hard links.
  The ranges were 1.94–5.06, 2.87–11.4 and 2.23–5.13 ms.
  These overlap, and the cost of eight snapshot calls dominated the combined time.
  At 1 KiB, including snapshots actually reversed the ordering.
* For 16 warm placements of 8 MiB each, publication alone fell from 6.58 to 1.76 ms.
  Adding the first reads yielded 42.3 and 43.9 ms, with overlapping ranges of 40.2–46.7 and 35.0–50.2 ms.
  There is no clear end-to-end warm speedup at that size.
  Cold history took 388.7 versus 224.2 ms, with ranges of 357–450 and 215–230 ms.
  The small difference in storage traffic alone does not explain that time difference.
  The ID path also avoids verity verification on cold data.
  The benchmark does not isolate exact CPU attribution.
* Both bound variants used 16,384 resident original pages and zero alias pages after the large history scan.
  The two unbound variants used 114,688 alias pages and zero original pages.
  The corresponding file data footprints are 64 and 448 MiB, excluding metadata.
  Binding accounted for the sevenfold reduction in resident data and the zero-read pressure passes.
  Within the cold publication window before any payload read, the UUID path incurred zero device reads and the verity clone incurred 0.61 MiB.
  Neither populated source or destination file pages during that window.

## Reproduction and checks

Build the images as in [the guest instructions](README.md#reproduce-in-an-isolated-x86-64-kvm-environment).
Use a fresh working directory.
Build the parent image from commit `6337d4658bd1` with the timing configuration and name it `parent`.
The runner keeps `transition.img`, `replay.img` and `later.img` across their respective boot sequences.
Do not reuse them for fresh runs.

```bash
set -eu
for k in experiment debug; do
    bash run.sh seals "$k"
done
bash run.sh create
bash run.sh refuse parent
bash run.sh verify
bash run.sh logseal
bash run.sh replay
bash run.sh loglater
bash run.sh recover
```

The [guest checks](seals.c) cover an outstanding writer, a writable shared mapping after descriptor close, a writer loop racing a seal, truncate and writable open attempts, a chmod, two separately sealed equal files, incompatible verity and UUID domains, and an ordinary mutable reflink.
They publish two generations across subvolumes, take writable and read-only snapshots, unlink every live member of the group, remove donor references and remount.
Both snapshot copies must retain the original ID and correct bytes on an unbound read.
Sizes are zero, 1 KiB, 4 KiB and 12,411 bytes.
In the compatibility sequence, the first boot saves a separate UUID witness and unlinks the source.
The second boots the unmodified parent experiment and must fail to mount with unknown incompatibility bit 60.
The last boots the new kernel with seal creation disabled and checks the surviving inode, UUID, contents and rejection of writes.
The two log tests seal a previously synced inode, fsync the seal and its witness, and power off without unmounting.
One tests the first seal on the filesystem.
The other seals a seed and syncs the format change before the test seal.

The first implementation failed recovery with EUCLEAN.
The logged inode had the seal flag, but the disk superblock still lacked the format bit.
A log-only commit updates the log pointer in `super_for_commit` while the new feature bit is in `super_copy`.
The fix marks the transaction enabling the feature for full commit before publishing the seal.
The next fsync in that transaction must commit the feature and the inode together.
Subsequent seals still use the normal log path.
Both cases passed on the corrected kernel, including replay of the later seal.
The earlier timing series is excluded.
The seal checks and the original verity regression suite passed under the timing kernel and a second build with lockdep and DEBUG_ATOMIC_SLEEP.
A separate build with CONFIG_FS_VERITY disabled passed the full light workload for all eight sizes.
That extra run is excluded from the comparison.

## Before proposing a filesystem feature

* Ask whether one additional inode identity merits a persistent format change and what existing applications would do with sealed files.
  Separate the data-only seal and its clone semantics from the cache policy.
  A first RFC should specify how userspace queries the state, attempts to modify sealed data fail, durable publication works and utilities copy, back up and restore it.
* Obtain filesystem review for feature bits, inode fields, tree checking, recovery, quotas, send and receive, repair tooling, rollback and behavior on media errors.
  A random ID avoids a central allocator, but a strict no-collision contract would need another design.
  Test independent disk images, filesystem copies and restoration into the same trust domain.
* Audit every mutation route, including encoded I/O, direct I/O, shared mappings, swap, dedupe, truncation, defrag, active file handles and temporary inode exposure.
  Add concurrent snapshot and subvolume deletion tests, fsstress, fault injection, ENOSPC and xfstests.
  A few successful power cycles do not prove crash consistency.
* Resolve the [inherited MM review questions](../btrfs-immutable-cache/UPSTREAM.md) and sanitizer findings before treating the binding as safe.
  Cache reuse can mask damage local to an alias by returning donor bytes.
  Use fs-verity where verification against a trusted digest matters.

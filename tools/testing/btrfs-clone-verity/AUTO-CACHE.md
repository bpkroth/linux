# Automatic read-cache reuse across Btrfs snapshots

**A regular read from an existing sealed snapshot can populate the cache for the entire clone group.**
The reader can exit.
Other processes can read the same bytes through different paths, with no special ioctl, no open descriptor to the original and no prior scan of the filesystem.

This is a privileged guest experiment built on [the private blob-seal format](BLOB-SEAL.md).
It is disabled by default.
Use only disposable filesystems within one trust domain.
The automatic index adds no new on-disk fields.
It requires files prepared with the earlier persistent UUID seal.
It cannot identify arbitrary old reflinks or independently sealed files by comparing their extents or contents.

## What happens after remount

1. A true unmount followed by a new mount starts with an empty index.
   A mount option change alone need not tear down the filesystem.
   The sealed UUID survives on disk in every descendant inode.
2. The first eligible data read can come from any linked member, including a snapshot.
   The kernel hashes the UUID and checks the full ID, filesystem, unique mount ID, file owner UID, file length and cross-root policy.
   On a miss, that inode becomes the cache owner.
   For a newly sealed linked file with cached pages, the kernel can register the original at seal time.
3. A later eligible read uses the owner's mapping and can fill missing offsets there.
   The opener keeps its own descriptor, file position, permissions and access-time accounting.
   The first reader need not stay alive.
   Opening a path without reading it does not select the owner.
4. The [Btrfs lookup](../../../fs/btrfs/file.c) holds a weak entry with no permanent inode reference.
   It takes a temporary reference with igrab under the index lock, releases the lock for I/O and drops the reference afterwards.
   Splice uses a delayed iput to avoid final eviction under a pipe lock.
   [Eviction](../../../fs/btrfs/inode.c) unlinks the weak entry before the mapping is torn down.
   Reclaim can remove individual pages or the inode itself.
   A subsequent reader can refill the mapping or register another owner.
   Losing the owner does not transfer its cached pages to a successor.

The [MM splice helper](../../../mm/filemap.c) can splice pages from a different immutable mapping into a pipe.
Buffered read and splice keep readahead state for a borrowed mapping local to the call.
These changes do not place one folio in several address_space trees.
Direct I/O, mmap faults and asynchronous or special-flag reads remain outside the automatic path.

## Existing command-line programs

A separate boot of the [previous kernel](https://github.com/bpkroth/linux/commit/f6ab70530dc87a85107f35b950c1fcdc1ea3dad0) created one 8 MiB sealed original, a sealed cross-root clone, an ordinary writable reflink and three snapshots.
Two snapshots were read-only and one was writable.
All files contained identical bytes.
The new kernel then mounted the same disk with seal creation and BIND_CACHE disabled.
The [guest](cli.c) ran stock GNU coreutils 9.4 as UID 1000 in separate processes, waiting for each exit before launching the next.
The first command read a snapshot before any open of the original blob.
The parent verified each payload or digest and observed native inode pages with mincore.
A separate splice syscall test covers the pipe path independently of the utilities' implementation choices.

| Successive operation | Device reads with reuse off | Device reads with reuse on | Native pages with reuse on |
|---|---:|---:|---:|
| sha256sum on first read-only snapshot | 8 MiB + 16 KiB | 8 MiB + 16 KiB | 2,048 |
| cat on second read-only snapshot | 8 MiB + 16 KiB | 16 KiB | 0 |
| dd on writable snapshot | 8 MiB + 16 KiB | 16 KiB | 0 |
| sha256sum on live destination | 8 MiB + 16 KiB | 16 KiB | 0 |
| splice on original | 8 MiB | 0 | 0 |

The counters include metadata.
The 16 KiB increments are consistent with loading a new root's metadata.
The device counter alone does not classify reads.
The second alias had zero native pages even after returning the complete correct file.

Changing the writable snapshot to read-only and back preserved sharing in both directions.
The root flag governs subvolume mutations.
The persistent per-file seal supplies the identity and immutability required by this lookup.
An ordinary unsealed reflink in two read-only snapshots still caused two independent 8 MiB reads.
The sealed file refused writes in the writable snapshot while a neighboring ordinary file could be opened for writing.
After another remount, dd on the writable snapshot went first and sha256sum on a read-only snapshot reused its pages.

An aligned O_DIRECT read with a prefaulted destination buffer incurred 8 MiB of device reads and left zero native pages.
An earlier probe with a fresh buffer also read 8 MiB but populated the alias mapping, consistent with buffered fallback.
A separate mmap scan of another alias read 8 MiB and populated 2,048 native pages.
Utilities that map files, request direct I/O or use a different kernel copy path may therefore behave differently.

## Benchmark design

The [benchmark](bench.c) keeps the same write-once store, two live target subvolumes, four incremental waves and eight real snapshots.
Each small-file size uses 32 original files and 224 live and historical paths.
The large case uses eight 8 MiB originals and 56 paths.
The guest closes all files, unmounts, mounts again and opens the history including the original descriptors for measurement.
Those opens do not read payloads.
The first payloads come from the last complete snapshot of the second target.
The remaining reads visit every other path once.
The separate CLI experiment above does not open the originals ahead of time.

| Mode | Mapping policy | Snapshots |
|---|---|---|
| private | Separate inode caches | Read-only |
| manual | BIND_CACHE to original on each open | Read-only |
| autoro | First eligible read, explicit binding disabled | Read-only |
| autorw | First eligible read, explicit binding disabled | Writable |

The rotated series used 16 fresh 5 GiB filesystems, four vCPUs per guest, 2 GiB RAM and virtio cache=none.
The [summarizer](summarize.py) requires successful boots, complete phases, cold starting mappings and the expected resident page counts after the cold history scan.
Read times exclude byte comparisons and page probes.
I/O totals come from the guest's block device and include filesystem metadata.
They measure traffic to the virtual disk.

## Cold history including open and any binding

Times are milliseconds per complete history, with medians of four fresh boots for each mode.
Warm scan times cover a second pass over the same open files.

| KiB per file | Private | Manual | Auto RO | Auto RW | Auto RO warm scan | Auto RW warm scan |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 11.3 | 11.5 | 11.4 | 11.6 | 0.16 | 0.18 |
| 2 | 20.6 | 17.9 | 18.3 | 17.5 | 0.18 | 0.18 |
| 3 | 50.2 | 15.7 | 12.7 | 13.3 | 0.18 | 0.18 |
| 4 | 48.3 | 17.7 | 14.3 | 15.4 | 0.19 | 0.21 |
| 6 | 45.5 | 14.6 | 18.3 | 12.4 | 0.29 | 0.29 |
| 16 | 65.8 | 11.3 | 13.0 | 14.9 | 0.48 | 0.56 |
| 64 | 109.3 | 20.3 | 21.9 | 24.9 | 2.40 | 2.05 |
| 8192 | 945.7 | 182.4 | 203.3 | 211.5 | 62.3 | 64.1 |

## Large history by stage

Each file contains 8 MiB. Device counters include Btrfs metadata reads.
The pressure columns show device reads for two further passes after the worker's memory.max was set to 128 MiB.

| Mode | Open ms | First snapshot MiB | Other paths MiB | Resident data MiB | Warm scan ms | Pressure MiB, passes 1 / 2 |
|---|---:|---:|---:|---:|---:|---:|
| private | 4.90 | 64.1 | 384.0 | 448 | 85.8 | 448.0 / 447.9 |
| manual | 4.83 | 64.1 | 0.00 | 64 | 67.6 | 0.00 / 0.00 |
| autoro | 5.01 | 64.1 | 0.00 | 64 | 62.3 | 0.00 / 0.00 |
| autorw | 4.86 | 64.1 | 0.00 | 64 | 64.1 | 0.00 / 0.00 |

## Publication with a cached original

Each row includes creating and linking all live files and their first reads, excluding snapshot calls.
The automatic modes index the already cached original during sealing.
Times are milliseconds per batch.

| KiB per file | Private | Manual | Auto RO | Auto RW |
|---:|---:|---:|---:|---:|
| 1 | 3.69 | 3.37 | 3.35 | 3.36 |
| 2 | 4.07 | 3.76 | 3.90 | 3.72 |
| 3 | 21.6 | 3.05 | 2.70 | 2.96 |
| 4 | 20.6 | 5.78 | 4.65 | 3.19 |
| 6 | 19.8 | 3.67 | 4.26 | 3.24 |
| 16 | 21.0 | 3.00 | 3.73 | 3.41 |
| 64 | 34.6 | 4.47 | 5.41 | 4.28 |
| 8192 | 301.8 | 34.1 | 41.9 | 44.9 |

## Interpretation

* All eight automatic boots recorded zero additional guest reads for every remaining history scan after the first snapshot at all eight sizes.
  The large automatic runs populated 16,384 pages on snapshot inodes and zero original pages.
  Explicit binding populated the same number on the originals.
  Private mappings used 114,688 pages.
  This is a sevenfold difference in resident file data, excluding inode and filesystem metadata.
* At 8 MiB per file, automatic read-only history was 4.65 times as fast as private mappings and took 11% longer than explicit binding by median.
  The four automatic times ranged from 179 to 214 ms and the manual times from 158 to 212 ms.
  These samples do not isolate lookup overhead.
  Automatic and manual reuse saved the same amount of data I/O.
* At 4 KiB, the read-only automatic median was 14.3 ms versus 48.3 ms with private mappings.
  At 1 KiB the times were effectively unchanged.
  For 1 and 2 KiB, even private mappings needed zero device reads during the payload phase after open.
  That fits the behavior of small inline data already loaded with metadata.
  Automatic reuse still reduced native pages from 224 to 32.
* Read-only and writable snapshot modes achieved identical data reuse.
  Timing differences across four boots do not establish a benefit from changing the flag.

## Checks and limitations

The timing and lockdep kernels passed the CLI and concurrent-reader workloads.
Eight threads raced to read five aliases over eight cold remounts and left one complete mapping each round.
Dropping guest caches allowed a different snapshot to refill the cache.
Deleting the selected snapshot also caused a new owner to read data, with reuse on the next alias.
A bind mount, a different file UID and disabling cross-root reuse each prevented automatic sharing between distinct alias inodes in the relevant checks.
The previous seal, verity clone and restricted-root suites passed on the lockdep kernel.

* Automatic lookup has a single spinlock and 4,096 hash buckets with one embedded list node and mount identifier per Btrfs inode.
  It looks up an owner on each eligible read and can take a reference on each hit.
  Measure contention, cache misses, streaming readers and large inode populations before choosing a production index.
* A UID and mount check cannot provide tenant isolation.
  The access check is on the opened path.
  Automatic lookup does not require the reader to open the owner and can expose timing, residency and I/O-error differences across paths.
  It can also change memory accounting and keep a reference temporarily during deletion.
  A production design needs explicit sharing policy and review of LSM, reclaim and accounting behavior.
* The seal is trusted ancestry, with no independent verification of content.
  Reusing the owner can hide damage specific to an alias.
  Review ownership changes, deletion races, mapping invalidation, active filesystem teardown and the inherited [MM concerns](../btrfs-immutable-cache/UPSTREAM.md).
  Lockdep and the limited concurrency test do not prove safety.

## Reproduce

Build the timing and debug kernels and the ordinary guest archives as in [the parent instructions](README.md#reproduce-in-an-isolated-x86-64-kvm-environment).
Run this series in a fresh output directory before running any other series.
Name the earlier seal-only kernel `sealed`.
Use an Ubuntu 24.04 x86-64 build container with the libraries in [cli.list](cli.list).
The CLI preparation command leaves a disposable prepared.img for subsequent boots.

```bash
set -eu
gcc -pthread -O2 -static -Wall -Wextra -Werror "$d/cli.c" -o init
cat "$base/initramfs.list" "$d/cli.list" >combined.list
timing/scripts/gen_init_cpio combined.list >cli.cpio
bash run.sh prepare sealed
bash run.sh clioff
bash run.sh clilocal
for k in experiment debug; do
    bash run.sh cliauto "$k"
    bash run.sh stress "$k"
done
bash series.sh auto
python3 "$d/summarize.py" --auto
```

Inspect serial logs for the PASS markers and kernel diagnostics.
The automatic modes use `btrfs.blob_cache=1 btrfs.verity_cross_root=1 btrfs.verity_cache=0`.
Only preparation and benchmark creation need `btrfs.blob_seal=1`.
All readers operate within one explicitly trusted guest mount except for the negative mount-scope test.

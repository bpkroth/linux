# Write-once Btrfs histories with sealed files

**Sharing paid off after eviction, especially when the unique files fit in memory and all the clones did not.**
With today's independent fs-verity enable operation the first complete history cost more than twice as much as plain reflinks.
A sealed hard link avoided almost all of that overhead when shared inode metadata was acceptable.

## Method

All main comparisons used the same [experimental kernel](https://github.com/bpkroth/linux/commit/86565dc2d360b4190ed2940be276da15a060d672).
The pristine [base](https://github.com/torvalds/linux/commit/4282ca8931bb8199f569bb2bb46752b22b6b31f4) was a separate one-boot smoke test.
The [runner](series.sh) rotated four modes over four rounds with a new filesystem per boot.
All 17 boots passed, with eight sizes per boot and a byte comparison after every timed read.
The values below are medians across the four boots in each mode, including for totals computed within a boot.
Small timing differences should be treated as noise.

* **Plain** uses unsealed FICLONE.
* **Sealed** enables fs-verity independently on each original and each FICLONE destination.
* **Shared** adds explicit binding to the canonical original and a best-effort discard of the local clone pages after enable.
* **Linked** seals the originals and uses ordinary hard links instead of new inodes.

Each history has nine directories representing generations.
An object appears once as an original, then each later directory clones the preceding directory's copy of it.
This models incremental sets using files in one subvolume, without Btrfs subvolume snapshots.
The guest writes all originals first, creates all aliases, then reads every alias in generation order, normally with one pread per file.
No published data is edited.
The 8 MiB case has nine originals and 36 clones.
Only the eight older originals have clones, so the 288 MiB read stream contains 64 MiB of unique data.
The smaller sizes use four originals per generation, 36 originals and 144 aliases per size.

The x86-64 KVM guest ran with four vCPUs, 1536 MiB of RAM, a 3 GiB disposable virtio disk with cache=none, 4 KiB pages and sectors, Btrfs CRC32C and fs-verity SHA-256.
Device reads are guest vda sectors times 512, including metadata.
They measure I/O requested of the virtual device, not physical media traffic on the host.
The mount after a full unmount and close gives cold file data.
The program verifies zero data residency with mincore after reopening all paths and binding, before cold reads.
The probes themselves incurred zero measured device reads.
The measurements exclude the remount and do not imply cold metadata or a cold host device.

## What the first use costs

Times are milliseconds summed over the 8 MiB history.
The initial total includes enabling verity on originals, clone or link calls, destination enable, bind and discard if applicable, and first alias reads.
It excludes original writes, directory and file creation other than link, close, initial opens, the diagnostic digest probes, verification in userspace and logging.
The second read is a separate warm pass.

| Mode | Original seal | Clone or link | Clone seal | Bind and discard | First read | Initial total | Warm read |
|---|---:|---:|---:|---:|---:|---:|---:|
| Plain | 0 | 138 | 0 | 0 | 645 | 783 | 61 |
| Sealed | 209 | 151 | 1,243 | 0 | 63 | 1,659 | 37 |
| Shared | 225 | 133 | 1,230 | 20 | 49 | 1,646 | 38 |
| Linked | 230 | 0.17 | 0 | 0 | 42 | 272 | 41 |

Every tested verity-source reflink returned ENODATA from FS_IOC_MEASURE_VERITY on the new inode.
The shared mode read **288 MiB during clone sealing** and zero on the first application read.
Plain read 288 MiB on the first application pass.
A benchmark that times only that pass would hide the dominant cost.
All four modes read zero additional device bytes on the warm pass at this size.

## Reopening the cold history

| Mode | Open and bind ms | Cold pread ms | Combined ms | Combined read MiB | Second pass ms |
|---|---:|---:|---:|---:|---:|
| Plain | 0.76 | 595 | 596 | 288.09 | 63 |
| Sealed | 14.53 | 1,368 | 1,383 | 291.38 | 50 |
| Shared | 12.58 | 353 | 365 | 65.47 | 44 |
| Linked | 3.24 | 365 | 368 | 64.81 | 40 |

Combined cold times ranged from 471 to 639 ms plain and 350 to 392 ms shared.
The pristine smoke test measured 536 ms and 288.09 MiB unsealed.
After the cold sweep all four shared boots had 16,384 original data pages resident and zero clone data pages.
Plain and sealed each had zero original and 73,728 clone data pages resident.
This is **224 MiB less resident file data** during this phase.
mincore does not measure kernel metadata, Merkle pages beyond EOF, total memory footprint or PFN equality.
Counting hard-link paths independently would double-count the same cache.

The initial penalty relative to plain is about 863 ms and each equivalent cold reopening saves about 231 ms.
The arithmetic suggests about four additional cold sweeps to recover the cost in this setup.
This is an extrapolation from separate medians, not a measured break-even point.
A workload that creates a clone, uploads once and discards it is unlikely to benefit.
A workload that already requires independently sealed clones has a much lower incremental admission cost.

## Memory pressure

After a warm reread the child process is limited to 128 MiB with cgroup v2 memory.max.
The expected-data array is pre-touched in the parent outside that group.
The child's read buffer, charged cache and other allocations compete inside the group.
After two sweeps it faults in and holds 80 MiB of anonymous memory for two more sweeps.
It then releases that allocation while keeping the original 128 MiB cap for another two sweeps.
Each cell shows **milliseconds / guest MiB read** for the second sweep at each level.

| Mode | 128 MiB cap | Also holding 80 MiB | After releasing 80 MiB |
|---|---:|---:|---:|
| Plain | 458 / 232.64 | 579 / 285.90 | 592 / 285.77 |
| Sealed | 1,104 / 240.70 | 1,255 / 285.93 | 1,273 / 285.87 |
| Shared | 42 / 0 | 688 / 132.39 | 44 / 0 |
| Linked | 39 / 0 | 698 / 140.77 | 42 / 0 |

Under the tightest cap even the 64 MiB unique data set cannot fit.
Shared read 54% fewer bytes than plain yet took **19% longer**.
Verification and refills are plausible contributors, but these timings do not isolate CPU cost.
The first shared pass after releasing memory still needed 24.54 MiB of reads.
Its next pass required none.
The median cgroup pgsteal delta across the pressure sequence was 462,424 pages plain and 74,262 shared.
Pages can be reclaimed repeatedly, so those counters are not simultaneous residency.

## Small files

Each row includes all 144 alias reads for that size.
The initial column includes the same operations as the large-file initial total.
Cold time and KiB include all 180 opens, bindings where applicable and the first read of each alias.
The last column isolates reads during pread alone.

| File KiB | Initial ms plain / shared | Cold ms plain / sealed / shared / linked | Cold KiB plain / shared | pread KiB plain / shared |
|---:|---:|---:|---:|---:|
| 1 | 2.64 / 21.65 | 4.88 / 14.14 / 12.75 / 4.26 | 256 / 304 | 0 / 0 |
| 2 | 2.38 / 14.70 | 6.58 / 19.49 / 15.87 / 5.51 | 432 / 528 | 0 / 0 |
| 3 | 22.68 / 41.51 | 27.17 / 45.55 / 18.64 / 8.42 | 656 / 272 | 576 / 128 |
| 4 | 24.72 / 47.40 | 23.85 / 49.62 / 17.27 / 7.84 | 656 / 272 | 576 / 128 |
| 6 | 26.69 / 54.03 | 27.67 / 61.98 / 29.41 / 15.07 | 1,232 / 1,296 | 1,152 / 256 |
| 16 | 34.76 / 86.71 | 34.26 / 70.00 / 33.89 / 15.47 | 2,384 / 1,536 | 2,304 / 512 |
| 64 | 78.14 / 166.24 | 65.08 / 174.24 / 46.23 / 39.99 | 9,296 / 3,072 | 9,216 / 2,048 |

The 1 and 2 KiB results are consistent with [Btrfs's default 2048-byte inline limit](../../../fs/btrfs/fs.h).
Opening files brought in metadata and pread required no extra device reads even for plain clones.
This run did not independently inspect extent encoding.
At 3 and 4 KiB one data page serves each distinct older object instead of each clone.
Above 4 KiB the extra metadata needed for per-file verity can offset the savings.
The nonmonotonic results argue against setting a size threshold from this sample.

## Readahead sensitivity

A separate run replaced the single pread per 8 MiB file in sweep() with 2,048 sequential 4 KiB preads at increasing offsets into the same buffer.
Three boots per case used only the 8192 KiB scenario.
Median cold pread time excluding reopen was 478 ms for plain, 326 ms for shared before predictor isolation and 348 ms for shared after isolation.
The two shared cases both read 64.69 MiB at the guest device, compared with 288.08 MiB plain.
The shared time ranges overlapped at 312–337 and 304–359 ms.
The sample supports continued I/O savings and leaves the precise CPU or latency cost of resetting the predictor unresolved.

## Concurrency evidence and open reports

[stress.c](stress.c) runs 12 rounds per boot with 1 MiB plus 117 bytes to cover a partial last page.
Four duplicate-fd binders must produce exactly one success, four readers verify randomized preads and EOF, and two other workers race seeks and DONTNEED.
It checks rejection of an open writer, post-seal writes, an unsealed alias, a one-byte tail mismatch and a self-binding.
It then closes and unlinks the donor, unlinks the alias and tests the surviving duplicate with buffered I/O and ordinary mmap before unmounting.
This exercises lifetime after unlink, without racing final release against an active system call.

* The initial debug guest reported five KCSAN races involving shared readahead state.
  Equivalent plain read races occurred in unmodified mainline with dup readers.
  The [predictor change](https://github.com/bpkroth/linux/commit/86565dc2d360b4190ed2940be276da15a060d672) isolates redirected reads for each call.
* The final normal and three debug boots passed all byte, error, winner and unmount assertions over 48 rounds.
  No lockdep splat or repeat of the earlier predictor reports was observed.
  The debug boots used lockdep, DEBUG_ATOMIC_SLEEP and KCSAN with early enable and skip_watch=2000.
  They were **not sanitizer-clean**.
* Two debug boots reported xas_clear_mark versus xas_find_marked while writeback finished and FICLONE waited for the range.
  This pair also occurred twice in six pristine debug controls.
  The control uses fstat in place of bind and reads through the clone's own mapping.
  It also produced readahead and other kernel reports.
* The third debug boot reported end_bbio_data_read versus lru_add during DONTNEED, and xas_load versus xas_store during Merkle-page lookup and mapping invalidation.
  Both involved a marked read.
  Neither pair appeared in those six controls.

### Removing the clone entirely

Three additional pristine debug boots each ran 12 rounds on a **single sealed file**, with four independent opens doing 1,024 randomized preads and EOF checks per thread and a fifth doing 1,024 DONTNEED calls.
There was no reflink, binding or shared file description.
All passed the byte checks and all three reproduced xas_load versus xas_store in Merkle-page lookup and eviction.
The patched disassembly shows a marked XArray slot load and clearing a slot during removal.
The [XArray](../../../lib/xarray.c) and RCU lifetime protocol need review before classifying this report.

All three single-file controls also reported lru_add versus verify_data_block.
The original end_bbio_data_read versus lru_add pair did not recur exactly on stock.
The marked reads at end_bbio_data_read+0xf2 in the patched image and verify_data_block+0x416 in stock both load the word at offset eight and test bit zero.
This matches [_compound_head](../../../include/linux/page-flags.h).
[struct page](../../../include/linux/mm_types.h) overlays compound_info and the first LRU list pointer, whose low bit must stay clear.
Both builds reported the write at lru_add+0x439.
This is evidence of similar underlying accesses, not proof of benign behavior.
The single-file runs also produced scheduler and block-related reports.
KCSAN is a sampling detector and these controls establish neither causality nor race freedom.

The changed MM and Btrfs objects also compiled with modular Btrfs and fs-verity disabled.
That configuration was not linked or booted.
See the [design review](UPSTREAM.md) for remaining tests and upstream questions.

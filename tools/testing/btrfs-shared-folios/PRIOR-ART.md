# What a shared file folio has to represent

For a write-once workload the useful object is a stable *version* of a whole file.
A new path gets a separate inode and its own metadata.
All readers can use the same clean pages as long as the filesystem proves the same bytes at the same offsets in that version.
A write to any inode must first give the writer private state, even if the application normally never writes.
The interesting workload here is buffered reads of distinct inodes in a single subvolume.

## What the earlier discussions resolved

There were concrete users from the beginning.
The [2017 discussion with Miklos Szeredi](https://lwn.net/Articles/717950/) considered overlay filesystems, whole-file sharing, coherence, and the cost of breaking a relationship.
[Goldwyn Rodrigues' 2021 RFC](https://lore.kernel.org/linux-fsdevel/cover.1634933121.git.rgoldwyn@suse.com/) explored a device mapping for shared extents.
[Matthew Wilcox's reply](https://lore.kernel.org/linux-fsdevel/YXNoxZqKPkxZvr3E@casper.infradead.org/) highlights when to break sharing, before dirtying.
In the [2022 joint filesystems and MM session](https://lwn.net/Articles/895907/), alternatives included a filesystem-managed inode for logical extents and independent folio descriptors pointing at the same physical memory.
Open issues included how to reclaim a popular extent, handle writable mappings and direct I/O, and preserve coherence as a file or its backing extent changes.
I found no accepted generic interface in the tested mainline tree.
That is different from a recorded rejection of the use case.

In [mainline filemap.c at the tested revision](https://github.com/torvalds/linux/blob/4282ca8931bb8199f569bb2bb46752b22b6b31f4/mm/filemap.c), `__filemap_add_folio()` assigns one mapping and one index.
The fast path in `filemap_get_read_batch()` acquires a reference and checks the XArray slot again.
[Reverse mapping](https://github.com/torvalds/linux/blob/4282ca8931bb8199f569bb2bb46752b22b6b31f4/mm/rmap.c) uses the file mapping to find VMAs, and [reclaim](https://github.com/torvalds/linux/blob/4282ca8931bb8199f569bb2bb46752b22b6b31f4/mm/vmscan.c) relies on the mapping and an expected reference count.
Simply inserting one folio into two XArrays would leave those users without a consistent owner.
Neither ordinary MAP_PRIVATE nor KSM handles this buffered file-cache problem.

## A working implementation to start from

[Gensee's TClone description](https://www.gensee.ai/blogs/forking-live-agent-workspaces-files-page-cache-cow.html) and [kernel source](https://github.com/GenseeAI/os4agent/tree/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow) are the closest match I found.
The tested revision on `gensee-tclone` has the same kernel subtree (`8dbbee1647ecd9efb8bd2dd7683dc0a787391168`) as [fix/filecow-layer-lifetime](https://github.com/GenseeAI/os4agent/commit/d68edc6d6219a872ce09fe516b2d9bfb289c60a3).
The [fork synchronization branch](https://github.com/GenseeAI/os4agent/commit/156dcfab91bfe35d429ff9368b058483f77a4af6) differs in layer lifetime handling and test coverage.
Check those changes before comparing results from different tips.
The project's `tools/testing/selftests/filecow/filecow_layer_lifetime.sh` exercises subvolume snapshots.

* In the original kernel, `fs/btrfs/inode.c:btrfs_iget_maybe_fork()` follows the parent UUID of a writable snapshot to the same inode number in another root.
  A plain FICLONE into a new inode in the same root never took that route in this study.
* [address_space_fork()](https://github.com/GenseeAI/os4agent/blob/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow/mm/filecow.c) takes both invalidate locks, rejects dirty or writeback-tagged source mappings and nonempty destinations, and can reuse an immutable layer when the source has no private changes.
  On first admission, Btrfs compares extent records including disk address, file offset, length and encoding.
  A shared folio points at the layer via the FILECOW mapping tag.
  Local lookup can install an alias lazily, a write can use `filecow_cow_folio()`, and tombstones hide superseded data from inherited lookup.
* Our first patch invokes that code after normal clone writeback and destination invalidation, restricting the experiment to a newly empty destination and a whole file in the same root.
  It permits that relationship in both Btrfs extent hooks while retaining the old cross-root inode-number check.
  Existing layers can be reused without rechecking every extent.
  The second patch optionally checks resident sector bytes on every attachment, including reuses.
  See [the protocol](README.md) for the limitations of that check.
* In this version [rmap.c](https://github.com/GenseeAI/os4agent/blob/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow/mm/rmap.c) limits the snapshot of sharers to 64 and warns when it cannot include the rest.
  The tests have at most nine paths per object.
  Filecow also gates Btrfs send and receive operations in `fs/btrfs/ioctl.c` while globally enabled.
  Both matter to a long-lived snapshot service.

I also checked advertised heads in [Goldwynr/linux](https://github.com/Goldwynr/linux/branches) and [Szeredi's VFS tree](https://git.kernel.org/pub/scm/linux/kernel/git/mszeredi/vfs.git/refs/heads).
I did not identify a directly usable shared-cache branch there.
The [page-folio tip examined](https://github.com/Goldwynr/linux/commit/009de12d9ef17599559a7521d3f472498f2bae8e) concerned compressed reads.
I could not verify Wilcox's pagecache tree via HTTPS.
Branch names alone cannot rule out unpublished or differently named work.
The Btrfs for-next, mm-unstable and mm/core for-next checks covered advertised refs only.

## What changes the design today

* [EROFS inode sharing](https://github.com/torvalds/linux/blob/4282ca8931bb8199f569bb2bb46752b22b6b31f4/fs/erofs/ishare.c) already gives compatible immutable files a shared backing inode using a domain-scoped fingerprint and compatibility checks.
  The [real inode lifetime fix](https://github.com/torvalds/linux/commit/7259fb011c14977661b7a4680886b466a3089ea7) illustrates why backing references matter even for read-only files.
  A Btrfs version object could also handle a cold initial miss if the proof of identity outlives any one cached page.
  Raw disk addresses can be recycled and data checksums alone are insufficient identities.
* [SnapWeave](https://arxiv.org/abs/2612.30388) routes inherited VM faults to canonical files and offsets.
  Its source-bounded readahead, reverse mappings and source retention are useful design examples.
  Its VM snapshot mappings have a narrower contract than arbitrary mutable files and buffered reads.
* [Btrfs enabled large folios by default in 7.2](https://btrfs.readthedocs.io/en/stable/Kernel-by-version.html).
  This filecow tree skips large folios and restricts their use unless testing is enabled.
  A current port must preserve higher-order reads, split or decline partially shared ranges, and measure what it costs to fall back.
  The [source inode lock downgrade](https://github.com/torvalds/linux/commit/cf02c310d018c7e5363b80dfd68ffdf159f3c914) allows readers during the tree walk.
  At the tested mainline revision `btrfs_remap_file_range()` sets BTRFS_INODE_REFLINK_SRC and holds the source i_rwsem shared after preparation.
  Revisit publication and reader synchronization before moving this hook to that code.
* [Kiryl Shutsemau's RFC v2](https://lore.landau.one/lkml/20261104130118.2507513-1-kas%40kernel.org/T/) lets hot cached reads proceed under RCU without ordinary folio references.
  The [rfc-v3 branch](https://git.kernel.org/pub/scm/linux/kernel/git/kas/linux.git/log/?h=rcu-free/rfc-v3) also advertised `cac94a219552ac0692f5fb6cfcd0801014af9e9d`.
  The analysis here concerns the v2 text.
  A frozen refcount alone cannot exclude such readers from the earlier move experiment.
  Both ownership transfer and layer teardown would need an explicit protocol for preexisting readers and safe reuse.
* [Zi Yan's PG_folio series](https://lkml.iu.edu/2612.2/02522.html) proposes distinguishing reverse-mappable folios from other user-mapped pages.
  The latter cannot simply be used to bypass the need for reverse mappings of shared file data.
  Review mapping tags, split/migration paths, memory charges, and mapcount semantics with MM developers before allocating any new tag.
  These two proposals are design inputs, not assumed properties of our kernels.

## Next experiment and stopping conditions

Start with a single trust domain, whole regular files, fixed offsets, and a stable version whose lifetime is enforced by the kernel.
A userspace promise, a read-only descriptor or a closed writer cannot establish immutability.
Prefer attaching a fresh clone to an existing version once, with a way to populate the version on a later cold read.
Use ordinary private cache behavior for unsupported formats or ambiguous identity.
Honor the permission checks for each inode and keep cache ownership and timing within the same isolation boundary.
Compare that design with a checked copy using the same final-sector rules.

Before an RFC, stress many live generations, eviction, reclaim under memory cgroups, charge ownership, migration, truncation, hole punching, direct I/O, long-term pins, writable shared mmap, unlink and concurrent teardown.
Exercise send/receive, Btrfs relocation, compressed files and writeback errors, run lock debugging and filesystem tests, and measure unaffected workloads.
This branch demonstrates why the problem is worth pursuing.
It does not establish safe synchronization or scalability for those operations.

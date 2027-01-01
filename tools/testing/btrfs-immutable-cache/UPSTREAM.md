# One immutable mapping or many writable aliases?

## The question worth asking

Can a newly created, separately named Btrfs inode inherit a **verified, immutable version** cheaply enough that readers can use one cache for that version?
The measured penalty comes primarily from establishing identity on every clone.
Simply enabling standard fs-verity earlier moves a full scan into publication.

First establish why the caller needs independent inodes.
If independent names suffice and the same metadata, link count, lifecycle rules and subvolume are acceptable, use hard links to one sealed inode.
For a read-only tree with independent metadata, also evaluate [composefs](https://github.com/composefs/composefs/blob/main/README.md) and [OverlayFS data-only layers and verity](https://docs.kernel.org/filesystems/overlayfs.html#fs-verity-support).
OverlayFS can record the lower file's digest during metadata copy-up and check it on open.
This separates the visible file from its data provider in an explicit filesystem layout.
[EROFS](https://docs.kernel.org/filesystems/erofs.html) has explicit sharing domains worth studying.
These are different deployment models from ordinary Btrfs directories.

## What establishes immutability

* O_RDONLY constrains one handle.
  A second opener may write.
  Mode bits can change, and a writable mapping can outlive its original fd.
  WILLNEED and NOREUSE express access expectations and provide no lifetime guarantee.
* The Linux immutable inode attribute restricts deletion, rename and links too, and a sufficiently privileged process can clear it.
  Depending on it would require synchronizing revocation against every outstanding borrower.
  A read-only Btrfs subvolume also has a wider scope than a file.
* [fs-verity](https://docs.kernel.org/filesystems/fsverity.html) permanently seals the file's contents and size through the filesystem API.
  Names, ownership, permissions and xattrs can still change.
  The caller needs write permission, a read-only fd and no writable opens, including references from writable mappings.
  Additional signatures or a trusted expected digest are needed to authenticate what was originally published.
  Two matching locally computed digests alone cannot establish publisher trust.

Compare algorithm ID, digest length and bytes, and file size.
The [digest](https://github.com/torvalds/linux/blob/4282ca8931bb8199f569bb2bb46752b22b6b31f4/fs/verity/measure.c) covers the verity descriptor including the root hash, size, block size and salt.
Different salts can keep identical bytes from matching.
Conversely, separate storage layouts can legitimately match.
The experiment needs whole-file byte equivalence at equal offsets.
It does not require shared extents or record clone provenance.

Btrfs checksums protect stored sectors, can cover compressed bytes, and are absent for some kinds of data.
They do not promise that this inode will keep pointing to those sectors or that all logical bytes, holes and the EOF tail match another inode forever.
This branch keeps normal Btrfs checksumming and fs-verity verification.
It omits the earlier prototype's manual per-sector admission scan.

## Walk the implementation

1. [btrfs_file_open](../../../fs/btrfs/file.c) initializes verity information.
   The private ioctl in [ioctl.c](../../../fs/btrfs/ioctl.c) takes an explicit readable original fd on an open clone.
   There is no global cache lookup keyed by attacker-provided digests.
   [btrfs_bind_verity_cache](../../../fs/btrfs/file.c) checks the file types, readable modes, mount, root, owner, read permissions and measured identities.
   The test requires a boot switch and CAP_SYS_ADMIN.
   Each inode is read under its own shared inode lock to wait out enable.
   The first successful seal cannot be undone, so the identity checks do not need to hold two inode locks together.
2. The donor reference is an inode reference, acquired before publication.
   Btrfs also installs per-file SEEK_DATA and SEEK_HOLE state under the inode spinlock.
   The bind reuses that allocation, installs a pointer once and releases a losing contender's extra reference outside the lock.
   A read selects one mapping under the same spinlock and drops it before sleeping.
   The open file description stays live for that synchronous operation.
   Final release drops the inode reference.
   This avoids a cycle of open files and avoids pinning data pages.
   An unlinked donor can still retain storage until the last binding closes.
   A binding created before seeking can disable the per-task seek hint because it has no owner task.
3. [btrfs_file_read_iter](../../../fs/btrfs/file.c) selects the data mapping for eligible synchronous buffered reads.
   The logical file remains in the kiocb, including its atime path.
   [filemap_read_mapping](../../../mm/filemap.c) threads the chosen address_space through batching, synchronous and asynchronous readahead, invalidation locking and fallback folio allocation.
   On a miss, [Btrfs read_folio and readahead](../../../fs/btrfs/extent_io.c) use the mapping's host inode.
   The donor's normal Btrfs I/O and Merkle verification fill its page cache.
   A later clone reads the same cache even if the donor started completely cold.
   File data still goes through the usual copy to the user buffer.
4. A redirected read has its own readahead predictor for the duration of the call.
   A reader that arrived before bind can finish on the original mapping.
   A later reader can use the donor without overwriting the earlier predictor's position.
   The configured readahead limit is sampled from the opener.
   Prediction across calls is lost, and generic read-error handling can still adjust the opener's readahead limit.
5. There is no change to f_mapping, i_mapping, the folio mapping tag, the XArray ownership model or reverse mappings.
   mmap and splice use the clone, and excluded I/O modes keep existing handling.
   Direct I/O has its own existing verity restrictions.
   NOWAIT, NOIO, WAITQ and DONTCACHE are excluded from the special path.
   DONTNEED and mincore on the alias still concern its own mapping.
   Mixed I/O can therefore populate duplicate pages.
   The experiment measures ordinary synchronous pread only.

## Why writable sharing is a separate port

The [2017 discussion](https://lwn.net/Articles/717950/), [2021 RFC](https://lore.kernel.org/linux-fsdevel/cover.1634933121.git.rgoldwyn@suse.com/) and [2022 joint session](https://lwn.net/Articles/895907/) describe real use cases.
The hard question was how to preserve the rules used by writers, faults, reclaim and reverse mapping.
[Earlier work and branch references](https://github.com/bpkroth/linux/blob/37c5c3b1820dd80c23e4f79bcbd618f8912d2373/tools/testing/btrfs-shared-folios/PRIOR-ART.md) cover the writable prototype.
This branch implements the immutable specialization directly on the stated mainline revision.
It does not port TClone's entire Linux 7.0.1 patch set.

* **Identity and cold fills.** A regular folio has one mapping and index.
  Inserting it into two cache trees leaves page reclaim, migration, truncation, rmap and lockless lookup with inconsistent ownership.
  [TClone](https://github.com/GenseeAI/os4agent/blob/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow/mm/filecow.c) adds a shared layer, private overrides, tombstones and a CoW path.
  In the earlier FICLONE adaptation an empty layer offered no reusable data on a cold miss.
  A shared fill needs a live source of those exact versioned bytes even after the original is edited or removed.
  Here the pinned, sealed inode provides that source.
* **Publication and write barriers.** A clean folio is a transient observation.
  A writable PTE, GUP pin, write fault, buffered or direct writer, truncate or hole punch can change what a later reader sees.
  Writable sharing must break before modification and account for in-flight readers, page-table invalidation and I/O.
  The [newer Btrfs source lock downgrade](https://github.com/torvalds/linux/commit/cf02c310d018c7e5363b80dfd68ffdf159f3c914) permits readers during part of the clone.
  Inspect [btrfs_remap_file_range](../../../fs/btrfs/reflink.c) and BTRFS_INODE_REFLINK_SRC before moving any old hook.
* **Folio size and lifetime.** [Large-folio defaults changed](https://btrfs.readthedocs.io/en/stable/Kernel-by-version.html).
  Partial overlap, different offsets and EOF tails need a split, private copy or explicit fallback.
  Migration, writeback accounting and eviction have to discover every dependent mapping.
  The [tested TClone rmap code](https://github.com/GenseeAI/os4agent/blob/e8fd10912e41ec645c383b9d5be11686859168d7/linux-pagecache-cow/mm/rmap.c) has a bounded 64-sharer snapshot.
  Also inspect send/receive gates and the [lifetime changes](https://github.com/GenseeAI/os4agent/commit/d68edc6d6219a872ce09fe516b2d9bfb289c60a3).
  [Proposed RCU-based cache reads](https://lore.landau.one/lkml/20261104130118.2507513-1-kas%40kernel.org/T/) are a reason to avoid relying only on a frozen reference count to exclude readers.
  That RFC is a design consideration for future kernels.

## What blocks an upstream patch

1. **Cost and semantics of admission.** [build_merkle_tree](../../../fs/verity/enable.c) reads the file through filemap_read.
   [Btrfs](../../../fs/btrfs/verity.c) stores descriptor and Merkle items under each inode's object ID.
   Ordinary FICLONE copies the logical data range and preserves a writable destination.
   Changing its semantics silently would break existing programs.
   Explore explicit creation of a fresh sealed clone from a sealed source in a private staging location.
   A first experiment could copy just descriptor and tree items under the destination inode, retaining independent ownership.
   Prove exact bytes including inline extents, sparse ranges, compression, tail padding and EOF, and preserve signature policy.
   Never accept a userspace digest as evidence that unverified destination pages are safe to mark uptodate.
   Exclude pre-existing writable mappings and stale cached pages.
   Specify quotas, failure cleanup, ENOSPC and crash recovery, including Btrfs orphan handling, before exposing the result.
   Work proportional to the tree is still significant compared with an extent clone.
2. **What an I/O error means.** The explicit fd pair can name identical content on unrelated extents.
   A damaged clone could read successfully via a good donor, or a damaged donor could fail a good clone's read.
   Integrity of returned bytes and observability of damage to a particular file are separate contracts.
   Define the intended behavior with fs-verity and filesystem maintainers.
   Test corrupt data and Merkle blocks separately and distinguish ordinary reads from scrub.
3. **Policy and accounting.** Initial read checks, matching UID, root, mount and CAP_SYS_ADMIN do not define an isolation boundary.
   Account for descriptor passing, owner changes, LSM policy changes, fsnotify, cache timing disclosure, idmapped mounts, attribution of refills, memory pressure, quota and orphan lifetime.
   A cache domain must be explicit and enforced.
   The [cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html) experiment covers one group only.
   Never enable this as a cross-tenant deduplication service.
4. **MM interface and validation.** The helper adds an argument path and stack use to common MM code.
   Check whether an existing backing-file mechanism or a filesystem-local implementation can avoid that cost.
   Measure unbound reads, tiny I/O, mixed read sizes, large-folio behavior, CPU, resident kernel metadata, and multiple competing groups.
   Resolve the [sanitizer reports](RESULTS.md), run lockdep, KASAN, KCSAN, filesystem and fs-verity xfstests, pressure, migration, fault injection, interrupted enable, unlink, subvolume deletion, relocation, send/receive, direct I/O and concurrent teardown.
   Link and boot modular Btrfs and configurations with verity disabled beyond the object builds tested here.
   A successful synthetic guest does not prove this safe.

## A first discussion with maintainers

Start with a design RFC about avoiding repeated verification scans on immutable whole-file clones.
Show the hard-link control, explain the requirement for separate metadata, give both admission and cold-cache numbers and ask whether borrowing another inode's error and cache semantics is acceptable.
Keep the private ioctl out of an ABI proposal until those questions have answers.

Run `scripts/get_maintainer.pl --nogit --nogit-fallback --norolestats -f fs/btrfs/file.c fs/btrfs/ioctl.c mm/filemap.c include/linux/fs.h fs/verity/enable.c` again against the version being proposed.
The relevant communities here include linux-btrfs@vger.kernel.org, linux-fsdevel@vger.kernel.org, linux-mm@kvack.org and fsverity@lists.linux.dev.
Include linux-api for an actual user ABI proposal.
Coordinate with the Btrfs, filemap, VFS and fs-verity maintainers before committing to a generic MM interface.
Read [submitting patches](../../../Documentation/process/submitting-patches.rst), [generated content](../../../Documentation/process/generated-content.rst) and [coding assistants](../../../Documentation/process/coding-assistants.rst).
These experimental commits were developed with Codex assistance.
A human contributor must understand the changes, review and test them, disclose assistance and personally handle DCO certification before sending any patch.

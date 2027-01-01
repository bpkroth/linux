# How to represent an immutable blob at many paths

A path needs a name and metadata, a source for its bytes and a rule for how long those bytes remain available.
The choice that matters most for a snapshot is whether it must work after the blob store is gone.

## One concrete example

A sealed 8 MiB blob appears as reports/base.bin in two independent working trees.
One tree needs mode 0400 and the other needs 0440.
Later each tree gets its own checkpoint.
On this workload there are three useful ways to organize the files.

| Layout | Where the name and mode live | Which inode supplies the bytes | What a restore needs |
|---|---|---|---|
| Btrfs reflink | Destination Btrfs inode | That inode, or the explicitly bound blob on this branch | Its own Btrfs snapshot and underlying extents |
| composefs | A path entry in an immutable EROFS metadata image | An external backing object selected by OverlayFS, unless inline | The image and all referenced objects, plus any writable upper state |
| Self-contained EROFS | In the image | Image data with optional EROFS inode sharing | The complete image, plus any writable upper state |

Ordinary hard links cannot cross the [Btrfs subvolume boundary](https://btrfs.readthedocs.io/en/latest/btrfs-subvolume.html).
Even within one subvolume a chmod on a hard link changes the same inode.
A Btrfs snapshot also introduces a distinct inode namespace, even where numerical inode IDs survive.
This is why a hard-link benchmark on the live tree alone misses a substantial cost.

## fs-verity establishes a per-file identity

[fs-verity](https://docs.kernel.org/filesystems/fsverity.html) seals regular file contents and length on a supporting filesystem.
The Merkle tree is built once during ordinary enable.
For the 8 MiB example each 4 KiB leaf hash block holds 128 SHA-256 digests.
Sixteen leaf blocks cover 2,048 data blocks, and one more hash block covers those 16.
A cold read can verify the requested data and the relevant hash path.
Caching avoids repeating the entire operation for each read.

FS_IOC_MEASURE_VERITY gives the digest of a descriptor including the file size, algorithm, block size, salt and root hash.
It is different from the ordinary SHA-256 of the entire byte stream.
Persist the algorithm ID with the measured digest.
An existing object store keyed by a different content hash can keep that key and record the verity measurement beside it.
Parameter differences such as per-file salts affect equality.
Use consistent parameters for a reusable canonical version.

A valid seal alone does not associate a trusted filename, ownership or mode with those bytes.
A publisher can bind an expected digest to a trusted manifest.
For a tree, that manifest itself must be authenticated if an attacker could replace it.
A digest is never permission to access an object.
Scope both lookup and reuse to the authorized storage domain.

Sealing a blob does not automatically share its page cache with a reflink or preserve the seal on an ordinary clone.
The [metadata-copy experiment](README.md) pays for the hash calculation once while preserving independent verification and ordinary reads at every destination.
The cache optimization is an additional, per-open choice.
If the donor has disappeared, a fresh ordinary open of the sealed destination can still use its own tree.

## composefs represents paths without cloning each object

[composefs](https://github.com/composefs/composefs/blob/main/README.md) combines a filesystem image, OverlayFS and backing objects.
For example, an image for each generation can carry two different paths, modes and owners while naming the same object in a Btrfs blob directory.
An EROFS image holds the tree and redirect metadata.
[OverlayFS data-only lower layers](https://docs.kernel.org/filesystems/overlayfs.html#data-only-lower-layers) supply the file data.
The backing directory's own paths and permissions do not have to be the visible tree's layout.
Because both mounted views read the same underlying blob inode, even an ordinary consumer can benefit from the shared cache.
It need not open the store itself or issue a binding ioctl.

With verification enabled, the metadata image carries expected fs-verity digests for the backing files.
A trusted expected digest for the image can authenticate the namespace and attributes too.
This is attractive for known path sets, especially when a manifest already exists.
[mkcomposefs --from-file](https://man.archlinux.org/man/extra/composefs/mkcomposefs.1.en) and the [composefs dump format](https://man.archlinux.org/man/composefs-dump.5.en) allow the description to specify an external payload path and verity digest.
That is worth evaluating before building a temporary tree of reflinks just to scan it again.
The documented digest-store builder inlines files up to 64 bytes.
A 1 KiB file can therefore be an external object even when Btrfs could inline it in a filesystem leaf.
Benchmark object opens and metadata lookups for small files.

For a mutable workspace, one option is an immutable base plus a dedicated writable OverlayFS upper and work directory on the same filesystem.
The mount helper exposes upperdir and workdir.
Opening for write can cause [copy-up](https://docs.kernel.org/filesystems/overlayfs.html), so count writable opens as well as actual writes.
A metadata-only copy-up can defer copying payload until a write in compatible configurations.

A snapshot of that upper subvolume alone omits the lower image and external blobs.
A complete checkpoint would have to bind the upper state, including whiteouts, to the exact immutable image and keep every referenced object reachable.
Use a consistent capture protocol, separate writable upper/work directories per active mount and no direct edits underneath a mounted overlay.
Test restore after unmount and garbage collection.
Do not assume native Btrfs inode identity, rename, hard-link behavior or direct access to a complete tree through the upper directory.

## EROFS has two distinct roles here

[EROFS](https://docs.kernel.org/filesystems/erofs.html) is a read-only filesystem image format with facilities such as inline data, shared xattrs and compression.
It can carry a complete immutable tree, or just the metadata portion used by composefs.
It cannot be updated in place like a writable Btrfs directory.
Standalone images require an image creation and mount lifecycle.
Different image files need a page-sharing mechanism if common data should also be reused in RAM across images.

There is especially relevant implementation precedent in the pinned Linux source.

* [CONFIG_EROFS_FS_PAGE_CACHE_SHARE](../../../fs/erofs/Kconfig) is experimental.
  The [mount option checks](../../../fs/erofs/super.c) require a domain_id for inode_share.
  [Fingerprint construction](../../../fs/erofs/xattr.c) uses that domain and an image-provided fingerprint xattr.
  Merely passing a mount flag cannot supply missing fingerprints.
  A trusted image producer and compatible configuration are essential.
* [erofs_ishare_fill_inode](../../../fs/erofs/ishare.c) creates or finds an internal backing inode for a matching fingerprint, checking size and mapping compatibility.
  erofs_ishare_file_open opens a backing file.
  The implementation forwards buffered reads, mmap, splice and advice to shared backing state.
  [Cold fill](../../../fs/erofs/data.c) can obtain a live real inode through erofs_real_inode.
  This decouples the lifetime of the cache from a single fixed donor.
* This EROFS feature is separate from composefs's ability to point many views at one external data inode.
  The latter already provides a shared cache for the external object without relying on inode_share.
  EROFS options cannot directly change the cache behavior of existing Btrfs reflinks.

For an upstream Btrfs discussion, compare the EROFS backing-file model with the branch's changes to generic filemap code.
The open questions are how to establish a trustworthy identity and sharing domain, choose a live data provider, preserve verity error semantics, charge memory and handle teardown.
A Btrfs snapshot must remain independently readable after the original is unlinked, which the [edge tests](edges.c) exercise.
These EROFS and composefs observations come from source and documentation.
The [timings](RESULTS.md) measure Btrfs only.

/* SPDX-License-Identifier: GPL-2.0-only */
/* Force-include in reflink.o only for the disposable mismatch test kernel. */
#include "fs.h"
#include "btrfs_inode.h"

/* Alter only a local copy of the second expected sector checksum. */
static inline int check_with_mismatch(struct btrfs_fs_info *fs_info, phys_addr_t addr,
				      u8 *actual, const u8 *expected)
{
	static unsigned int calls;
	u8 bad[BTRFS_CSUM_SIZE];

	if (++calls == 2) {
		memcpy(bad, expected, fs_info->csum_size);
		bad[0] ^= 1;
		expected = bad;
	}
	return btrfs_check_block_csum(fs_info, addr, actual, expected);
}

#define btrfs_check_block_csum check_with_mismatch

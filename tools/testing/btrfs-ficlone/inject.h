/* SPDX-License-Identifier: GPL-2.0-only */
/* Force-include in reflink.o only for the disposable mismatch test kernel. */
#include <linux/highmem.h>

/* Change a byte in the private copy, leaving the source and disk untouched. */
static inline int copy_with_mismatch(struct page *to, struct page *from)
{
	int ret = copy_mc_highpage(to, from);

	if (!ret && page_folio(from)->index == 1) {
		u8 *addr = kmap_local_page(to);

		addr[0] ^= 1;
		kunmap_local(addr);
	}
	return ret;
}

#define copy_mc_highpage copy_with_mismatch

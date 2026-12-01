/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PCACHE_PKS_PAGE_H
#define _LINUX_PCACHE_PKS_PAGE_H

/*
 * Page-level tests of the protected page cache. Kept small so low-level
 * headers such as <linux/highmem.h> can include it; the rest of the interface
 * is in <linux/pcache_pks.h>.
 */
#include <linux/jump_label.h>

#ifdef CONFIG_PCACHE_PKS

#include <linux/mm.h>

DECLARE_STATIC_KEY_FALSE(pcache_pks_enabled);
extern unsigned long pcache_pks_alias_delta;

/* The unit in which a block-based allocator tags memory: one PMD. */
#define PKS_BLOCK_ORDER		(PMD_SHIFT - PAGE_SHIFT)
#define PKS_BLOCK_PAGES		(1UL << PKS_BLOCK_ORDER)

extern unsigned long *pcache_pks_page_map;
extern unsigned long pcache_pks_max_pfn;

/* Is page-cache protection active on this boot? */
static inline bool pcache_pks_is_enabled(void)
{
	return static_branch_unlikely(&pcache_pks_enabled);
}

/*
 * Is @page protected? Per-page tagging sets the bit of a page frame only after
 * it has tagged the page and flushed every CPU, so a page that is handed out
 * with its bit set carries PKS_KEY_PAGE_CACHE and has a write alias. It clears
 * the bit only after the key is off again and flushed, so a page reaches the
 * buddy allocator only untagged.
 */
static inline bool pcache_pks_page(const struct page *page)
{
	unsigned long pfn;

	if (!pcache_pks_is_enabled())
		return false;
	pfn = page_to_pfn(page);
	return pfn < pcache_pks_max_pfn && test_bit(pfn, pcache_pks_page_map);
}

/*
 * Return the address through which granted write paths store into @page.
 * @kaddr is a direct-map address for @page, such as kmap_local_page() returns.
 * For protected pages this selects the write alias; for others it is @kaddr.
 */
static inline void *pcache_pks_waddr(const struct page *page, void *kaddr)
{
	if (unlikely(pcache_pks_page(page)))
		return kaddr + pcache_pks_alias_delta;
	return kaddr;
}

/*
 * PG_error on a protected page that is being filled means that a store of the
 * fill was refused. Forget an earlier error, such as one of writeback, before
 * the read is issued. The flag is almost always clear, so test it first and
 * spare the append path a locked read-modify-write.
 */
static inline void pcache_pks_fill_begin(struct page *page)
{
	if (unlikely(pcache_pks_page(page)) && !PageUptodate(page) &&
	    unlikely(PageError(page)))
		ClearPageError(page);
}

static inline bool pcache_pks_fill_failed(struct page *page)
{
	return unlikely(pcache_pks_page(page) && PageError(page));
}

#else /* !CONFIG_PCACHE_PKS */

struct page;

static inline bool pcache_pks_is_enabled(void)
{
	return false;
}

static inline bool pcache_pks_page(const struct page *page)
{
	return false;
}

static inline void *pcache_pks_waddr(const struct page *page, void *kaddr)
{
	return kaddr;
}

static inline void pcache_pks_fill_begin(struct page *page)
{
}

static inline bool pcache_pks_fill_failed(struct page *page)
{
	return false;
}

#endif /* CONFIG_PCACHE_PKS */

#endif /* _LINUX_PCACHE_PKS_PAGE_H */

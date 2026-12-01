// SPDX-License-Identifier: GPL-2.0
/*
 * Protected page cache: per-page tagging, the ceiling of the evaluation.
 *
 * Each protected page comes from the buddy allocator on its own, is tagged on
 * its own, with one TLB flush round, and is marked in a bitmap of page frames.
 * Freed pages are untagged in batches by a worker, with one flush per batch,
 * and then go back to the buddy allocator. This is what protection would cost
 * without blocks: it shows what the block-based placements save. It splits
 * the direct map around every page it tags and never merges it again.
 *
 * For evaluation only.
 */
#define pr_fmt(fmt) "pcache_pks: " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/gfp.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>
#include "../internal.h"
#include "internal.h"

unsigned long *pcache_pks_page_map __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_page_map);

unsigned long pcache_pks_max_pfn __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_max_pfn);

static DEFINE_SPINLOCK(pks_naive_lock);
static LIST_HEAD(pks_naive_pending);
static atomic_long_t pks_naive_nr_pending = ATOMIC_LONG_INIT(0);
static atomic_long_t pks_naive_nr_tagged = ATOMIC_LONG_INIT(0);
static struct workqueue_struct *pks_naive_wq __ro_after_init;

static void pks_naive_flush_page(void *arg)
{
	pks_flush_leaf_range(*(unsigned long *)arg, PAGE_SIZE, false);
}

/*
 * Allocate a page and tag it. Its write alias had no translation before, so
 * one flush round of its direct-map entry is enough.
 */
static struct page *pks_naive_alloc(gfp_t gfp)
{
	DEFINE_PCACHE_PKS_SCOPE(scope);
	bool flush_all = false, stuck = false;
	unsigned int noreclaim;
	unsigned long addr;
	struct page *page;
	int err;

	/* Direct-map PTE splitting may sleep and allocate page tables. */
	if (!gfpflags_allow_blocking(gfp) || (current->flags & PF_MEMALLOC))
		return NULL;

	pcache_pks_scope_clamp(&scope);
	/* Zeroed before tagging; not movable, so never from a CMA area */
	page = alloc_page((gfp & ~(__GFP_MOVABLE | __GFP_HIGHMEM)) |
			  __GFP_RECLAIMABLE | __GFP_ZERO);
	if (!page)
		goto out_unclamp;
	/* The bitmap is sized at boot; memory added later is not used. */
	if (page_to_pfn(page) >= pcache_pks_max_pfn) {
		__free_page(page);
		goto out_unclamp;
	}
	addr = (unsigned long)page_address(page);

	noreclaim = memalloc_noreclaim_save();
	vm_unmap_aliases();
	err = pks_range_protect(addr, PAGE_SIZE, &flush_all);
	if (!err) {
		pks_flush_tlb(pks_naive_flush_page, &addr, flush_all);
	} else {
		stuck = pks_range_unprotect(addr, PAGE_SIZE, NULL);
		pks_flush_tlb(NULL, NULL, true);
	}
	memalloc_noreclaim_restore(noreclaim);
	pcache_pks_scope_end(&scope);

	if (err) {
		/* Never free a page whose key might still be set */
		if (!WARN_ON_ONCE(stuck))
			__free_page(page);
		return NULL;
	}

	pks_audit_protected(addr, PAGE_SIZE);
	pks_stat_inc(PKS_STAT_TAG);
	atomic_long_inc(&pks_naive_nr_tagged);
	set_bit(page_to_pfn(page), pcache_pks_page_map);
	return page;

out_unclamp:
	pcache_pks_scope_end(&scope);
	return NULL;
}

/*
 * Untag the pages freed since the last run, flush once for all of them, and
 * give them back to the buddy allocator. A page stays marked, and counted as
 * tagged, until its key is off and every CPU has flushed it; one whose key
 * cannot be removed is leaked as it is.
 */
static void pks_naive_untag_fn(struct work_struct *work)
{
	unsigned long processed = 0, freed = 0;
	unsigned int noreclaim;
	struct page *page, *next;
	LIST_HEAD(batch);

	spin_lock_irq(&pks_naive_lock);
	list_splice_init(&pks_naive_pending, &batch);
	spin_unlock_irq(&pks_naive_lock);
	if (list_empty(&batch))
		return;

	noreclaim = memalloc_noreclaim_save();
	list_for_each_entry_safe(page, next, &batch, lru) {
		unsigned long addr = (unsigned long)page_address(page);

		mod_node_page_state(page_pgdat(page),
				    NR_KERNEL_MISC_RECLAIMABLE, -1);
		if (WARN_ON_ONCE(pks_range_unprotect(addr, PAGE_SIZE, NULL)))
			list_del(&page->lru);
		if (!(++processed & 0x3f))
			cond_resched();
	}
	memalloc_noreclaim_restore(noreclaim);
	pks_flush_tlb(NULL, NULL, true);

	list_for_each_entry_safe(page, next, &batch, lru) {
		list_del(&page->lru);
		pks_audit_range((unsigned long)page_address(page), PAGE_SIZE, 0);
		clear_bit(page_to_pfn(page), pcache_pks_page_map);
		set_page_refcounted(page);
		__free_page(page);
		freed++;
	}
	pks_stat_add(PKS_STAT_UNTAG, freed);
	atomic_long_sub(freed, &pks_naive_nr_tagged);
	atomic_long_sub(processed, &pks_naive_nr_pending);
}
static DECLARE_WORK(pks_naive_work, pks_naive_untag_fn);

struct folio *pcache_pks_alloc_folio(gfp_t gfp, unsigned int order)
{
	struct page *page;

	if (WARN_ON_ONCE(order) || (gfp & __GFP_ZERO))
		return NULL;

	/* alloc_page() has run post_alloc_hook() */
	page = pks_naive_alloc(gfp);
	return page ? page_folio(page) : NULL;
}

/* The page allocator's free path hands every protected page back here. */
void pcache_pks_recycle_page(struct page *page)
{
	unsigned long flags;

	spin_lock_irqsave(&pks_naive_lock, flags);
	list_add_tail(&page->lru, &pks_naive_pending);
	atomic_long_inc(&pks_naive_nr_pending);
	__mod_node_page_state(page_pgdat(page), NR_KERNEL_MISC_RECLAIMABLE, 1);
	spin_unlock_irqrestore(&pks_naive_lock, flags);
	queue_work(pks_naive_wq, &pks_naive_work);
}

const char *pks_place_backend_name(void)
{
	return "naive";
}

/* Pages waiting to be untagged are the free ones. */
void pks_place_info(struct pks_place_info *info)
{
	long tagged = atomic_long_read(&pks_naive_nr_tagged);
	long pending = atomic_long_read(&pks_naive_nr_pending);

	info->tagged_pages = max(tagged, 0L);
	info->free_pages = clamp(pending, 0L, max(tagged, 0L));
}

/* Evaluation waits for this to drain on kernels without debugfs. */
static ssize_t untag_pending_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%ld\n",
			  max(atomic_long_read(&pks_naive_nr_pending), 0L));
}
static struct kobj_attribute untag_pending_attr = __ATTR_RO(untag_pending);

const struct attribute *pks_place_extra_attr(void)
{
	return &untag_pending_attr.attr;
}

#ifdef CONFIG_PCACHE_PKS_DEBUG
void pks_place_show_status(struct seq_file *m)
{
	seq_printf(m, "untag_pending:       %ld\n",
		   max(atomic_long_read(&pks_naive_nr_pending), 0L));
}
#endif

int __init pks_place_init(void)
{
	pcache_pks_max_pfn = max_pfn;
	pcache_pks_page_map = kvcalloc(BITS_TO_LONGS(pcache_pks_max_pfn),
				       sizeof(unsigned long), GFP_KERNEL);
	pks_naive_wq = alloc_workqueue("pcache_pks_untag",
				       WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (pcache_pks_page_map && pks_naive_wq)
		return 0;

	if (pks_naive_wq)
		destroy_workqueue(pks_naive_wq);
	pks_naive_wq = NULL;
	kvfree(pcache_pks_page_map);
	pcache_pks_page_map = NULL;
	pcache_pks_max_pfn = 0;
	return -ENOMEM;
}

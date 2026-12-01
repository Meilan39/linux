// SPDX-License-Identifier: GPL-2.0
/*
 * Protected page cache: the block pool.
 *
 * This file decides where protected pages come from and when their memory gets
 * its protection keys. The pool takes 2 MiB (PMD) blocks from the buddy
 * allocator on demand, tags the direct-map leaf of each block with
 * PKS_KEY_PAGE_CACHE, maps its write alias, and returns blocks under memory
 * pressure.
 *
 * The pool is layered like slab: a per-CPU magazine of ascending-PFN pages in
 * front of a global list of blocks, each block tracking its free order-0 pages
 * in a 512-bit bitmap, in front of the buddy allocator. A shrinker returns
 * whole empty blocks to the buddy allocator and evacuates sparse ones under
 * pressure. The page cache reaches the pool through the routing of
 * mm/internal.h and the free path of mm/page_alloc.c: pcache_pks_alloc_folio()
 * and pcache_pks_recycle_page() are its only entry points.
 */
#define pr_fmt(fmt) "pcache_pks: " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/gfp.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/page_owner.h>
#include <linux/pagemap.h>
#include <linux/printk.h>
#include <linux/rmap.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/seq_file.h>
#include <linux/shrinker.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/swap.h>
#include <linux/vmalloc.h>
#include <linux/vmstat.h>
#include <linux/workqueue.h>
#include <linux/writeback.h>
#include "../internal.h"
#include "internal.h"

#define PKS_MAG_SIZE		64
#define PKS_GROW_MAX		64		/* up to 128 MiB tagged per batch */
#define PKS_GROW_TRIES		3
#define PKS_EVICT_SCAN		16		/* partial blocks inspected per pass */
#define PKS_WRITEBACK_RETRIES	200

enum pks_list {
	PKS_LIST_PARTIAL,
	PKS_LIST_FULL,
	PKS_LIST_EMPTY,
	PKS_NR_LISTS,
	PKS_LIST_NONE = PKS_NR_LISTS,	/* growing, evacuated or released */
};

struct pks_block {
	unsigned long		base_pfn;	/* first pfn, aligned to block */
	unsigned int		nr_free;	/* 0 .. PKS_BLOCK_PAGES */
	enum pks_list		where;		/* which list it is on */
	bool			isolated;	/* owned by the evacuator */
	struct list_head	list;
	DECLARE_BITMAP(free, PKS_BLOCK_PAGES);	/* 1 = free in pool */
};

struct pks_magazine {
	unsigned int		nr_alloc;	/* ascending pages ready to hand out */
	unsigned int		nr_free;	/* freed pages awaiting drain */
	struct page		*alloc[PKS_MAG_SIZE];
	struct page		*free[PKS_MAG_SIZE];
	struct work_struct	drain_work;
};

static struct {
	spinlock_t		lock;
	struct list_head	lists[PKS_NR_LISTS];
	unsigned long		nr_blocks;
	unsigned long		nr_empty;
	unsigned long		nr_free_pages;
	unsigned long		nr_poisoned;
} pks_pool = {
	.lock	= __SPIN_LOCK_UNLOCKED(pks_pool.lock),
	.lists	= {
		LIST_HEAD_INIT(pks_pool.lists[PKS_LIST_PARTIAL]),
		LIST_HEAD_INIT(pks_pool.lists[PKS_LIST_FULL]),
		LIST_HEAD_INIT(pks_pool.lists[PKS_LIST_EMPTY]),
	},
};

static DEFINE_MUTEX(pks_tag_mutex);		/* serializes tag/untag batches */
static DEFINE_PER_CPU(struct pks_magazine, pks_mags);
static int pks_cpuhp_state __ro_after_init;

/* Reported in debugfs only */
static atomic_long_t pks_inpool_reclaims;	/* allocations that reclaimed inside */
static atomic_long_t pks_inpool_timeouts;	/* of those, ones that waited in vain */
static atomic_long_t pks_evicted_pages;		/* pages the pool evicted itself */

struct pks_block **pcache_pks_block_map __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_block_map);

unsigned long pcache_pks_nr_blocks_max __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_nr_blocks_max);

static inline struct pks_block *pks_block_of(unsigned long pfn)
{
	return READ_ONCE(pcache_pks_block_map[pfn >> PKS_BLOCK_ORDER]);
}

static inline unsigned long pks_block_addr(struct pks_block *b)
{
	return (unsigned long)__va(PFN_PHYS(b->base_pfn));
}

/*
 * Must hold pks_pool.lock. Move @b onto @target, at its tail if @tail, keeping
 * nr_empty accurate. A block the evacuator owns stays where it is.
 */
static void pks_set_list(struct pks_block *b, enum pks_list target, bool tail)
{
	if (b->isolated || b->where == target)
		return;
	if (b->where != PKS_LIST_NONE)
		list_del(&b->list);
	if (b->where == PKS_LIST_EMPTY)
		pks_pool.nr_empty--;
	b->where = target;
	if (target == PKS_LIST_NONE)
		return;
	if (tail)
		list_add_tail(&b->list, &pks_pool.lists[target]);
	else
		list_add(&b->list, &pks_pool.lists[target]);
	if (target == PKS_LIST_EMPTY)
		pks_pool.nr_empty++;
}

/* Must hold pks_pool.lock. Return one freed page to its block's bitmap. */
static void pks_return_one(struct page *page)
{
	unsigned long pfn = page_to_pfn(page);
	struct pks_block *b = pks_block_of(pfn);
	unsigned int bit;

	if (WARN_ON_ONCE(!b))
		return;
	bit = pfn - b->base_pfn;
	if (WARN_ON_ONCE(test_bit(bit, b->free)))
		return;
	__set_bit(bit, b->free);
	b->nr_free++;
	pks_pool.nr_free_pages++;
	__mod_node_page_state(page_pgdat(page), NR_KERNEL_MISC_RECLAIMABLE, 1);
	pks_set_list(b, b->nr_free == PKS_BLOCK_PAGES ? PKS_LIST_EMPTY :
			PKS_LIST_PARTIAL, false);
}

/* IRQs disabled. Flush a CPU's magazine back to block bitmaps. */
static void pks_drain(struct pks_magazine *m, bool include_alloc)
{
	unsigned long flags;
	unsigned int i;

	if (!m->nr_free && (!include_alloc || !m->nr_alloc))
		return;

	spin_lock_irqsave(&pks_pool.lock, flags);
	if (include_alloc) {
		for (i = 0; i < m->nr_alloc; i++)
			pks_return_one(m->alloc[i]);
		m->nr_alloc = 0;
	}
	for (i = 0; i < m->nr_free; i++)
		pks_return_one(m->free[i]);
	m->nr_free = 0;
	spin_unlock_irqrestore(&pks_pool.lock, flags);
}

static void pks_drain_work_fn(struct work_struct *work)
{
	unsigned long flags;

	/*
	 * Drain the magazine of the CPU this runs on, not the one the work was
	 * queued for: if that CPU went offline first, the work runs elsewhere,
	 * and the dead CPU's magazine belongs to pks_cpu_offline() alone.
	 */
	local_irq_save(flags);
	pks_drain(this_cpu_ptr(&pks_mags), true);
	local_irq_restore(flags);
}

/* Pages parked in magazines: free, but not in any block's bitmap. */
static unsigned long pks_mag_pages(void)
{
	unsigned long held = 0;
	unsigned int cpu;

	for_each_online_cpu(cpu) {
		struct pks_magazine *m = per_cpu_ptr(&pks_mags, cpu);

		held += READ_ONCE(m->nr_alloc) + READ_ONCE(m->nr_free);
	}
	return held;
}

/*
 * Must hold pks_pool.lock. Move up to @want ascending free pages of @b to
 * @out. A page that memory_failure() has marked is dropped from the pool for
 * good instead.
 */
static unsigned int pks_take_locked(struct pks_block *b, struct page **out,
				    unsigned int want)
{
	unsigned int bit, got = 0;

	for_each_set_bit(bit, b->free, PKS_BLOCK_PAGES) {
		struct page *page = pfn_to_page(b->base_pfn + bit);

		__clear_bit(bit, b->free);
		b->nr_free--;
		pks_pool.nr_free_pages--;
		if (unlikely(PageHWPoison(page))) {
			pks_pool.nr_poisoned++;
			__mod_node_page_state(page_pgdat(page),
					      NR_KERNEL_MISC_RECLAIMABLE, -1);
			continue;
		}
		out[got++] = page;
		if (got == want)
			break;
	}
	pks_set_list(b, b->nr_free ? PKS_LIST_PARTIAL : PKS_LIST_FULL, false);
	return got;
}

/*
 * Must hold pks_pool.lock. Pick the block to allocate from: keep packing the
 * partial block at the head, and only then open an empty one, so whole free
 * blocks stay releasable.
 */
static struct pks_block *pks_next_block_locked(void)
{
	struct pks_block *b;

	b = list_first_entry_or_null(&pks_pool.lists[PKS_LIST_PARTIAL],
				     struct pks_block, list);
	return b ?: list_first_entry_or_null(&pks_pool.lists[PKS_LIST_EMPTY],
					     struct pks_block, list);
}

/*
 * Take up to @want free pages from the block that allocation packs, in
 * ascending PFN order. A block whose last free pages turn out to be poisoned
 * yields none and is passed over. The pages come from one block, so from one
 * node.
 */
static unsigned int pks_take_pages(struct page **out, unsigned int want)
{
	struct pks_block *b;
	unsigned long flags;
	unsigned int got = 0;

	spin_lock_irqsave(&pks_pool.lock, flags);
	while (!got && (b = pks_next_block_locked()))
		got = pks_take_locked(b, out, want);
	if (got)
		__mod_node_page_state(page_pgdat(out[0]),
				      NR_KERNEL_MISC_RECLAIMABLE, -(long)got);
	spin_unlock_irqrestore(&pks_pool.lock, flags);

	return got;
}

/* IRQs disabled, @m->alloc[] empty. Fill it with ascending-PFN pages. */
static bool pks_refill(struct pks_magazine *m)
{
	unsigned int i, got = pks_take_pages(m->alloc, PKS_MAG_SIZE);

	/* Reverse so the fast-path pop (alloc[--nr_alloc]) yields lowest PFN. */
	for (i = 0; i < got / 2; i++)
		swap(m->alloc[i], m->alloc[got - 1 - i]);
	m->nr_alloc = got;
	return got;
}

/* Take one free page from anywhere in the pool for the calling task. */
static struct page *pks_take_one(void)
{
	struct page *page;

	return pks_take_pages(&page, 1) ? page : NULL;
}

static gfp_t pks_block_gfp(gfp_t gfp)
{
	/*
	 * Movable so compaction can relocate neighbours; no __GFP_HIGHMEM so the
	 * block never lands in ZONE_MOVABLE and always has a direct map. Zeroed
	 * before tagging so a later suppressed stray read cannot leak old data.
	 */
	return (gfp & (__GFP_RECLAIM | __GFP_IO | __GFP_FS | __GFP_NORETRY |
		       __GFP_RETRY_MAYFAIL)) |
	       __GFP_MOVABLE | __GFP_NOWARN | __GFP_NOMEMALLOC | __GFP_ZERO;
}

/*
 * Tag every block of @blocks: give each direct-map leaf PKS_KEY_PAGE_CACHE and
 * map each write alias. On failure any number of them may be tagged.
 *
 * Runs under noreclaim: the page-table pages allocated to split a 1 GiB leaf
 * or to map the alias must not recurse into fs reclaim or the shrinker while
 * pks_tag_mutex is held.
 */
static int pks_protect_blocks(struct list_head *blocks, bool *flush_all)
{
	unsigned int noreclaim = memalloc_noreclaim_save();
	struct pks_block *b;
	int err = 0;

	/* No lazily freed vmalloc alias of these pages may keep a key-0 entry. */
	vm_unmap_aliases();
	list_for_each_entry(b, blocks, list) {
		err = pks_range_protect(pks_block_addr(b), PMD_SIZE, flush_all);
		if (err)
			break;
	}
	memalloc_noreclaim_restore(noreclaim);
	return err;
}

struct pks_pool_flush {
	struct list_head *blocks;
	bool flush_alias;
};

static void pks_flush_blocks(void *arg)
{
	struct pks_pool_flush *f = arg;
	struct pks_block *b;

	list_for_each_entry(b, f->blocks, list)
		pks_flush_leaf_range(pks_block_addr(b), PMD_SIZE,
				     f->flush_alias);
}

/*
 * Flush one round across all CPUs for the direct-map leaf of every block of
 * @blocks, and with @flush_alias for their alias leaves as well.
 */
static void pks_flush(struct list_head *blocks, bool flush_alias,
		      bool flush_all)
{
	struct pks_pool_flush f = {
		.blocks		= blocks,
		.flush_alias	= flush_alias,
	};

	if (list_empty(blocks) && !flush_all)
		return;
	pks_flush_tlb(pks_flush_blocks, &f, flush_all);
}

/*
 * Untag, flush and free the blocks of @blocks, whose pages are all free and
 * which no lookup finds any more, and return how many were freed. The order
 * is load-bearing: the block is untagged and flushed on every CPU before its
 * pages are freed, so that the next owner of this memory cannot take a key
 * fault through a stale translation and nothing can reach it through the
 * alias. A block whose key might still be set is leaked instead. The callers
 * keep the accounts.
 */
static unsigned long pks_release_blocks(struct list_head *blocks,
					bool flush_all)
{
	unsigned int noreclaim = memalloc_noreclaim_save();
	struct pks_block *b, *next;
	unsigned long freed = 0;

	lockdep_assert_held(&pks_tag_mutex);

	list_for_each_entry_safe(b, next, blocks, list) {
		if (WARN_ON_ONCE(pks_range_unprotect(pks_block_addr(b),
						     PMD_SIZE, &flush_all))) {
			list_del(&b->list);
			kfree(b);
			flush_all = true;
		}
	}
	memalloc_noreclaim_restore(noreclaim);

	pks_flush(blocks, true, flush_all);

	list_for_each_entry_safe(b, next, blocks, list) {
		struct page *head = pfn_to_page(b->base_pfn);

		pks_audit_range(pks_block_addr(b), PMD_SIZE, 0);
		list_del(&b->list);
		kfree(b);
		set_page_refcounted(head);
		__free_pages(head, PKS_BLOCK_ORDER);
		freed++;
	}
	return freed;
}

/*
 * Empty blocks kept back from the buddy allocator, so a stable working set
 * does not cycle blocks through tag and untag. An idle pool keeps none.
 */
static unsigned long pks_reserve_blocks(unsigned long blocks, bool idle)
{
	return idle ? 0 : clamp_t(unsigned long, blocks / 32, 8, 256);
}

/* Is no page of the pool in use? Pages in magazines count as free. */
static bool pks_pool_idle(unsigned long blocks)
{
	return READ_ONCE(pks_pool.nr_free_pages) +
	       READ_ONCE(pks_pool.nr_poisoned) + pks_mag_pages() >=
	       blocks * PKS_BLOCK_PAGES;
}

/* Free pool pages that sit in blocks which are not wholly free. */
static unsigned long pks_stranded_pages(void)
{
	unsigned long free = READ_ONCE(pks_pool.nr_free_pages);
	unsigned long in_empty = READ_ONCE(pks_pool.nr_empty) * PKS_BLOCK_PAGES;

	return free > in_empty ? free - in_empty : 0;
}

/*
 * Get one 2 MiB block from the buddy allocator. alloc_pages() honours the
 * caller's memory policy and cpuset, prefers the zones it should, and wakes
 * kswapd when it has to.
 */
static struct page *pks_alloc_block(gfp_t gfp)
{
	struct page *page = alloc_pages(gfp, PKS_BLOCK_ORDER);

	/*
	 * A movable allocation may be served from a CMA area. A pool block
	 * never moves, so it would make that area unusable for as long as the
	 * pool keeps the block. Take it from elsewhere.
	 */
	if (page && is_migrate_cma_page(page)) {
		__free_pages(page, PKS_BLOCK_ORDER);
		page = alloc_pages(gfp & ~__GFP_MOVABLE, PKS_BLOCK_ORDER);
	}
	return page;
}

/*
 * Grow the pool by a batch of 2 MiB blocks and return one page of it to the
 * caller, or NULL if no block could be obtained. Handing the grower its page
 * before the rest are published means a growth can never be lost to other
 * writers, so a NULL return always means memory, not contention. Nothing is
 * grown if another grower has published blocks in the meantime.
 */
static struct page *pks_grow(gfp_t gfp)
{
	gfp_t rgfp = gfp & (__GFP_RECLAIM | __GFP_IO | __GFP_FS);
	struct pks_block *b, *next, *first;
	struct page *page = NULL;
	unsigned long want, i, n = 0, flags;
	bool flush_all = false;
	unsigned int nofs;
	LIST_HEAD(blocks);

	mutex_lock(&pks_tag_mutex);
	/*
	 * A writer inside a journal handle can wait for this mutex, and reclaim
	 * that enters the filesystem can wait for that handle. So nothing that
	 * is allocated while the mutex is held may reclaim through the
	 * filesystem. The caller's full reclaim rights are used after the
	 * mutex is dropped, by the reclaim inside the pool.
	 */
	nofs = memalloc_nofs_save();
	/* Another grower may have published blocks while we waited. */
	page = pks_take_one();
	if (page)
		goto out_unlock;

	want = clamp_t(unsigned long, READ_ONCE(pks_pool.nr_blocks) / 8, 1,
		       PKS_GROW_MAX);

	for (i = 0; i < want; i++) {
		/* Only the first block uses the caller's reclaim rights. */
		gfp_t bgfp = n ? (GFP_NOWAIT | __GFP_NOWARN | __GFP_NORETRY |
				  __GFP_ZERO | __GFP_MOVABLE | __GFP_NOMEMALLOC)
			       : pks_block_gfp(gfp);
		gfp_t dgfp = n ? (GFP_NOWAIT | __GFP_NOWARN) : (rgfp | __GFP_NOWARN);
		struct page *head;

		b = kzalloc(sizeof(*b), dgfp);
		if (!b)
			break;
		head = pks_alloc_block(bgfp);
		if (!head) {
			kfree(b);
			break;
		}
		/* The map is sized at boot; memory added later is not used. */
		if ((page_to_pfn(head) >> PKS_BLOCK_ORDER) >=
		    pcache_pks_nr_blocks_max) {
			__free_pages(head, PKS_BLOCK_ORDER);
			kfree(b);
			break;
		}
		/*
		 * Drop the head's reference atomically. A racing speculative get
		 * (a stale page-cache or GUP-fast lookup) may hold another, and a
		 * plain set_page_count() would erase it, letting that holder's
		 * put free a page the pool later hands out. __free_pages() copes
		 * with the extra reference.
		 */
		if (!page_ref_freeze(head, 1)) {
			__free_pages(head, PKS_BLOCK_ORDER);
			kfree(b);
			continue;
		}
		split_page_owner(head, PKS_BLOCK_PAGES);
		b->base_pfn = page_to_pfn(head);
		b->nr_free = PKS_BLOCK_PAGES;
		b->where = PKS_LIST_NONE;
		bitmap_fill(b->free, PKS_BLOCK_PAGES);
		list_add_tail(&b->list, &blocks);
		n++;
	}
	if (!n)
		goto out_unlock;

	if (pks_protect_blocks(&blocks, &flush_all)) {
		/* Revert every block; one that was never tagged is a no-op. */
		pks_release_blocks(&blocks, true);
		goto out_unlock;
	}
	/* A newly mapped alias has no stale translation to flush */
	pks_flush(&blocks, false, flush_all);
	list_for_each_entry(b, &blocks, list)
		pks_audit_protected(pks_block_addr(b), PMD_SIZE);

	/* Publish only after every CPU has the tagged translation. */
	first = list_first_entry(&blocks, struct pks_block, list);
	spin_lock_irqsave(&pks_pool.lock, flags);
	list_for_each_entry_safe(b, next, &blocks, list) {
		list_del(&b->list);
		/*
		 * Pairs with the READ_ONCE() in pcache_pks_page() and
		 * pks_block_of(): loads through the published pointer see the
		 * initialized block.
		 */
		smp_store_release(&pcache_pks_block_map[b->base_pfn >>
							PKS_BLOCK_ORDER], b);
		pks_pool.nr_blocks++;
		pks_pool.nr_free_pages += PKS_BLOCK_PAGES;
		__mod_node_page_state(page_pgdat(pfn_to_page(b->base_pfn)),
				      NR_KERNEL_MISC_RECLAIMABLE,
				      PKS_BLOCK_PAGES);
		pks_set_list(b, PKS_LIST_EMPTY, false);
	}
	if (pks_take_locked(first, &page, 1))
		__mod_node_page_state(page_pgdat(page),
				      NR_KERNEL_MISC_RECLAIMABLE, -1);
	spin_unlock_irqrestore(&pks_pool.lock, flags);
	pks_stat_add(PKS_STAT_TAG, n);
out_unlock:
	if (!page)
		pks_stat_inc(PKS_STAT_GROW_FAIL);
	memalloc_nofs_restore(nofs);
	mutex_unlock(&pks_tag_mutex);
	if (!page && !(gfp & __GFP_NOWARN))
		pr_warn_ratelimited("block growth failed\n");
	return page;
}

/*
 * Evict clean, unlocked, non-writeback LRU folios from one isolated block.
 * PG_locked is only well defined on LRU folios: the folio_test_lru() check
 * after folio_try_get() keeps folio_trylock() off a freshly allocated folio that
 * has not yet been through the non-atomic __folio_set_locked() in
 * filemap_add_folio(), whose lock bit it would otherwise clear.
 */
static void pks_evict_block(struct pks_block *b, gfp_t gfp, bool unmap,
			    bool *saw_dirty_or_wb)
{
	unsigned long i, reclaimed = 0;
	struct pks_magazine *m;
	unsigned long flags;

	for (i = 0; i < PKS_BLOCK_PAGES; i++) {
		struct page *page = pfn_to_page(b->base_pfn + i);
		struct address_space *mapping;
		struct folio *folio;
		bool evicted = false;

		if (test_bit(i, b->free))
			continue;
		if ((i & 0x3f) == 0x3f)
			cond_resched();
		if (PageUnevictable(page))
			continue;
		if (PageDirty(page) || PageWriteback(page)) {
			if (saw_dirty_or_wb)
				*saw_dirty_or_wb = true;
			continue;
		}
		folio = page_folio(page);
		if (!unmap && folio_mapped(folio))
			continue;
		if (!folio_try_get(folio))
			continue;
		if (!folio_test_lru(folio)) {
			folio_put(folio);
			continue;
		}
		if (!folio_trylock(folio)) {
			folio_put(folio);
			continue;
		}
		if (folio_test_dirty(folio) || folio_test_writeback(folio)) {
			if (saw_dirty_or_wb)
				*saw_dirty_or_wb = true;
			goto unlock_put;
		}
		if (!folio_evictable(folio))
			goto unlock_put;
		if (folio_mapped(folio)) {
			if (!unmap)
				goto unlock_put;
			try_to_unmap(folio, 0);
			if (folio_mapped(folio) || folio_test_dirty(folio)) {
				if (folio_test_dirty(folio) && saw_dirty_or_wb)
					*saw_dirty_or_wb = true;
				goto unlock_put;
			}
		}
		mapping = folio_mapping(folio);
		if (mapping) {
			if (invalidate_inode_page(&folio->page) > 0)
				evicted = true;
		} else if (folio_has_private(folio)) {
			if (filemap_release_folio(folio, gfp))
				evicted = true;
		}
unlock_put:
		folio_unlock(folio);
		folio_put(folio);
		if (evicted)
			reclaimed++;
	}

	/* Freed pages of @b came straight back; drain anything else parked. */
	local_irq_save(flags);
	m = this_cpu_ptr(&pks_mags);
	pks_drain(m, false);
	local_irq_restore(flags);
	atomic_long_add(reclaimed, &pks_evicted_pages);
}

/*
 * Isolate the sparsest of the first partial blocks (or a full one), evacuate
 * it, and put it back at the tail so successive passes rotate through blocks.
 * Mapped folios are only unmapped when @gfp allows fs reclaim.
 */
static void pks_evacuate_sparse(gfp_t gfp, bool *saw_dirty_or_wb)
{
	struct pks_block *best = NULL, *iter;
	unsigned int scanned = 0;
	unsigned long flags;

	spin_lock_irqsave(&pks_pool.lock, flags);
	list_for_each_entry(iter, &pks_pool.lists[PKS_LIST_PARTIAL], list) {
		if (!best || iter->nr_free > best->nr_free)
			best = iter;
		if (++scanned >= PKS_EVICT_SCAN)
			break;
	}
	if (!best)
		best = list_first_entry_or_null(&pks_pool.lists[PKS_LIST_FULL],
						struct pks_block, list);
	if (best) {
		pks_set_list(best, PKS_LIST_NONE, false);
		WRITE_ONCE(best->isolated, true);
	}
	spin_unlock_irqrestore(&pks_pool.lock, flags);
	if (!best)
		return;

	lru_add_drain();
	pks_evict_block(best, gfp, gfp & __GFP_FS, saw_dirty_or_wb);

	spin_lock_irqsave(&pks_pool.lock, flags);
	WRITE_ONCE(best->isolated, false);
	if (best->nr_free == PKS_BLOCK_PAGES)
		pks_set_list(best, PKS_LIST_EMPTY, false);
	else
		pks_set_list(best, best->nr_free ? PKS_LIST_PARTIAL :
			     PKS_LIST_FULL, true);
	spin_unlock_irqrestore(&pks_pool.lock, flags);
}

/* Release up to @want_pages of empty blocks, keeping @reserve empty blocks. */
static unsigned long pks_release_empty(unsigned long reserve,
				       unsigned long want_pages)
{
	unsigned long want_blocks, flags, freed;
	unsigned int n = 0;
	LIST_HEAD(blocks);

	if (READ_ONCE(pks_pool.nr_empty) <= reserve)
		return 0;
	if (!mutex_trylock(&pks_tag_mutex))
		return 0;

	want_blocks = DIV_ROUND_UP(max(want_pages, 1UL), PKS_BLOCK_PAGES);
	spin_lock_irqsave(&pks_pool.lock, flags);
	while (n < want_blocks && n < PKS_GROW_MAX &&
	       pks_pool.nr_empty > reserve) {
		struct pks_block *b = list_first_entry(
				&pks_pool.lists[PKS_LIST_EMPTY],
				struct pks_block, list);

		pks_set_list(b, PKS_LIST_NONE, false);
		/* No lookup may treat the block as protected once it is untagged */
		WRITE_ONCE(pcache_pks_block_map[b->base_pfn >> PKS_BLOCK_ORDER],
			   NULL);
		pks_pool.nr_blocks--;
		pks_pool.nr_free_pages -= PKS_BLOCK_PAGES;
		__mod_node_page_state(page_pgdat(pfn_to_page(b->base_pfn)),
				      NR_KERNEL_MISC_RECLAIMABLE,
				      -(long)PKS_BLOCK_PAGES);
		list_add_tail(&b->list, &blocks);
		n++;
	}
	spin_unlock_irqrestore(&pks_pool.lock, flags);

	freed = n ? pks_release_blocks(&blocks, false) : 0;
	mutex_unlock(&pks_tag_mutex);

	pks_stat_add(PKS_STAT_UNTAG, freed);
	if (current->reclaim_state)
		current->reclaim_state->reclaimed_slab += freed * PKS_BLOCK_PAGES;
	return freed * PKS_BLOCK_PAGES;
}

/* Push every CPU's parked pages back into the block bitmaps. May sleep. */
static void pks_drain_all_mags(void)
{
	unsigned int cpu;

	for_each_online_cpu(cpu) {
		struct pks_magazine *m = per_cpu_ptr(&pks_mags, cpu);

		if (READ_ONCE(m->nr_alloc) || READ_ONCE(m->nr_free))
			queue_work_on(cpu, mm_percpu_wq, &m->drain_work);
	}
	for_each_online_cpu(cpu)
		flush_work(&per_cpu_ptr(&pks_mags, cpu)->drain_work);
}

/*
 * When no order-9 block can be had (fragmentation, or a tight mem= boot) but
 * the pool holds blocks, find a page inside the pool: parked in a magazine,
 * evictable from a block, or -- last -- clean once writeback finishes. It stays
 * bounded and killable, and whatever it frees goes to this caller first, so a
 * sleeping allocator is not starved by writers that keep running.
 */
static struct page *pks_reclaim_inpool(gfp_t gfp)
{
	struct pks_magazine *m;
	struct page *page;
	unsigned long flags;
	bool dirty = false;
	int tries;

	atomic_long_inc(&pks_inpool_reclaims);
	local_irq_save(flags);
	m = this_cpu_ptr(&pks_mags);
	pks_drain(m, false);
	local_irq_restore(flags);
	page = pks_take_one();
	if (page)
		return page;

	pks_drain_all_mags();
	page = pks_take_one();
	if (page)
		return page;

	pks_evacuate_sparse(gfp, &dirty);
	page = pks_take_one();
	if (page)
		return page;
	if (gfp & __GFP_FS) {
		lru_add_drain_all();
		pks_evacuate_sparse(gfp, &dirty);
		page = pks_take_one();
		if (page)
			return page;
	}

	if (!dirty || (gfp & __GFP_NORETRY) || current->journal_info ||
	    (gfp & (__GFP_FS | __GFP_IO)) != (__GFP_FS | __GFP_IO))
		return NULL;

	wakeup_flusher_threads(WB_REASON_VMSCAN);
	for (tries = 0; tries < PKS_WRITEBACK_RETRIES; tries++) {
		if (fatal_signal_pending(current))
			break;
		schedule_timeout_uninterruptible(msecs_to_jiffies(10));
		pks_evacuate_sparse(gfp, NULL);
		page = pks_take_one();
		if (page)
			return page;
		if ((tries & 0xf) == 0xf) {
			pks_drain_all_mags();
			wakeup_flusher_threads(WB_REASON_VMSCAN);
		}
	}
	if (tries == PKS_WRITEBACK_RETRIES)
		atomic_long_inc(&pks_inpool_timeouts);
	return NULL;
}

/*
 * Slow path: grow, or failing that find a page inside the pool. Each attempt
 * returns the page it wins straight to this caller, so only an attempt that
 * found nothing counts against the budget.
 *
 * Runs clamped: ->write_begin() reaches here inside an open write scope, and
 * none of the reclaim, compaction, tagging or eviction below may run with
 * write access.
 */
static struct page *pks_alloc_slow(gfp_t gfp)
{
	DEFINE_PCACHE_PKS_SCOPE(scope);
	struct page *page = NULL;
	int tries;

	pcache_pks_scope_clamp(&scope);
	for (tries = 0; tries < PKS_GROW_TRIES && !page; tries++) {
		page = pks_grow(gfp);
		if (!page && READ_ONCE(pks_pool.nr_blocks))
			page = pks_reclaim_inpool(gfp);
	}
	pcache_pks_scope_end(&scope);
	return page;
}

/* Allocate one tagged page. Its content is whatever its last user left. */
static struct page *pks_pool_alloc(gfp_t gfp)
{
	struct pks_magazine *m;
	struct page *page = NULL;
	unsigned long flags;

	local_irq_save(flags);
	m = this_cpu_ptr(&pks_mags);
	if (m->nr_alloc || pks_refill(m))
		page = m->alloc[--m->nr_alloc];
	local_irq_restore(flags);

	/* Never grow from inside reclaim: pks_grow() may be what is reclaiming. */
	if (!page && gfpflags_allow_blocking(gfp) &&
	    !(current->flags & PF_MEMALLOC))
		page = pks_alloc_slow(gfp);
	return page;
}

/* Take back one page of the pool. Any context. */
static void pks_pool_free(struct page *page)
{
	struct pks_magazine *m;
	struct pks_block *b;
	unsigned long flags;

	/*
	 * A block being evacuated takes its freed pages back directly, so its
	 * evictions reach its bitmap on whichever CPU drops the last reference.
	 */
	b = pks_block_of(page_to_pfn(page));
	if (unlikely(READ_ONCE(b->isolated))) {
		spin_lock_irqsave(&pks_pool.lock, flags);
		pks_return_one(page);
		spin_unlock_irqrestore(&pks_pool.lock, flags);
		return;
	}

	local_irq_save(flags);
	m = this_cpu_ptr(&pks_mags);
	if (m->nr_free == PKS_MAG_SIZE)
		pks_drain(m, false);
	m->free[m->nr_free++] = page;
	local_irq_restore(flags);
}

/*
 * Allocate a page-cache folio for a protected mapping. The folio is tagged in
 * every kernel mapping before it is returned. It is not zeroed: like any
 * page-cache folio, it is filled by the read or write that asked for it.
 */
struct folio *pcache_pks_alloc_folio(gfp_t gfp, unsigned int order)
{
	struct page *page;

	if (WARN_ON_ONCE(order) || (gfp & __GFP_ZERO))
		return NULL;

	page = pks_pool_alloc(gfp);
	if (!page) {
		if (!(gfp & __GFP_NOWARN))
			pr_warn_ratelimited("pool exhausted\n");
		return NULL;
	}
	post_alloc_hook(page, 0, gfp);
	return page_folio(page);
}

/* The page allocator's free path hands every protected page back here. */
void pcache_pks_recycle_page(struct page *page)
{
	pks_pool_free(page);
}

/*
 * Report what pks_shrink_scan() can return to the buddy allocator: every block
 * when no page is in use, otherwise empty blocks above the reserve, plus
 * stranded free pages once evacuation would run. In-use pages are deliberately
 * not counted: they are on the file LRU, which already ages them, and counting
 * them here would press protected page cache harder than ordinary page cache
 * under the same pressure.
 */
static unsigned long pks_shrink_count(struct shrinker *s,
				      struct shrink_control *sc)
{
	unsigned long blocks, empty, reserve, stranded, n = 0;

	if (!pcache_pks_is_enabled())
		return 0;
	blocks = READ_ONCE(pks_pool.nr_blocks);
	if (!blocks)
		return SHRINK_EMPTY;
	if (pks_pool_idle(blocks)) {
		unsigned long held = pks_mag_pages();

		empty = READ_ONCE(pks_pool.nr_empty);
		if (!empty && !held)
			return 0;
		return READ_ONCE(pks_pool.nr_poisoned) ?
		       empty * PKS_BLOCK_PAGES + held :
		       blocks * PKS_BLOCK_PAGES;
	}

	empty = READ_ONCE(pks_pool.nr_empty);
	reserve = pks_reserve_blocks(blocks, false);
	if (empty > reserve)
		n += (empty - reserve) * PKS_BLOCK_PAGES;
	stranded = pks_stranded_pages();
	if ((sc->gfp_mask & __GFP_FS) &&
	    stranded > blocks * PKS_BLOCK_PAGES / 8)
		n += stranded;
	return n;
}

static unsigned long pks_shrink_scan(struct shrinker *s,
				     struct shrink_control *sc)
{
	DEFINE_PCACHE_PKS_SCOPE(scope);
	unsigned long blocks, freed;
	unsigned int noreclaim;

	blocks = READ_ONCE(pks_pool.nr_blocks);
	if (!pcache_pks_is_enabled() || !blocks)
		return SHRINK_STOP;

	/* Clamp defensively for shrinker callers that do not clamp themselves. */
	pcache_pks_scope_clamp(&scope);
	noreclaim = memalloc_noreclaim_save();

	freed = pks_release_empty(pks_reserve_blocks(blocks,
						     pks_pool_idle(blocks)),
				  sc->nr_to_scan);

	/* Pages parked in magazines keep their blocks from being empty */
	if (freed < sc->nr_to_scan && gfpflags_allow_blocking(sc->gfp_mask) &&
	    pks_mag_pages()) {
		pks_drain_all_mags();
		blocks = READ_ONCE(pks_pool.nr_blocks);
		freed += pks_release_empty(pks_reserve_blocks(blocks,
							      pks_pool_idle(blocks)),
					   sc->nr_to_scan - freed);
	}

	blocks = READ_ONCE(pks_pool.nr_blocks);
	if (freed < sc->nr_to_scan && (sc->gfp_mask & __GFP_FS) &&
	    pks_stranded_pages() > blocks * PKS_BLOCK_PAGES / 8) {
		pks_evacuate_sparse(sc->gfp_mask, NULL);
		blocks = READ_ONCE(pks_pool.nr_blocks);
		freed += pks_release_empty(pks_reserve_blocks(blocks,
							      pks_pool_idle(blocks)),
					   sc->nr_to_scan - freed);
	}

	memalloc_noreclaim_restore(noreclaim);
	pcache_pks_scope_end(&scope);

	return freed ? freed : SHRINK_STOP;
}

static struct shrinker pks_shrinker = {
	.count_objects	= pks_shrink_count,
	.scan_objects	= pks_shrink_scan,
	.seeks		= DEFAULT_SEEKS,
	.batch		= PKS_BLOCK_PAGES,
};

static int pks_cpu_offline(unsigned int cpu)
{
	struct pks_magazine *m = per_cpu_ptr(&pks_mags, cpu);
	unsigned long flags;

	local_irq_save(flags);
	pks_drain(m, true);
	local_irq_restore(flags);
	return 0;
}

const char *pks_place_backend_name(void)
{
	return "pool";
}

/* Pages in magazines are free too, so that idle means tagged == free. */
void pks_place_info(struct pks_place_info *info)
{
	unsigned long flags;

	spin_lock_irqsave(&pks_pool.lock, flags);
	info->tagged_pages = pks_pool.nr_blocks * PKS_BLOCK_PAGES;
	info->free_pages = pks_pool.nr_free_pages;
	spin_unlock_irqrestore(&pks_pool.lock, flags);
	info->free_pages = min(info->free_pages + pks_mag_pages(),
			       info->tagged_pages);
}

#ifdef CONFIG_PCACHE_PKS_DEBUG
void pks_place_show_status(struct seq_file *m)
{
	seq_printf(m, "pool_blocks:         %lu\n",
		   READ_ONCE(pks_pool.nr_blocks));
	seq_printf(m, "pool_empty_blocks:   %lu\n",
		   READ_ONCE(pks_pool.nr_empty));
	seq_printf(m, "pool_mag_pages:      %lu\n", pks_mag_pages());
	seq_printf(m, "pool_inpool_reclaims: %lu\n",
		   atomic_long_read(&pks_inpool_reclaims));
	seq_printf(m, "pool_inpool_timeouts: %lu\n",
		   atomic_long_read(&pks_inpool_timeouts));
	seq_printf(m, "pool_evicted_pages:  %lu\n",
		   atomic_long_read(&pks_evicted_pages));
}

/* One "start_pfn end_pfn nr_free" line per block that is on a list. */
void pks_place_show_blocks(struct seq_file *m)
{
	struct pks_block *b;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&pks_pool.lock, flags);
	for (i = 0; i < PKS_NR_LISTS && !seq_has_overflowed(m); i++)
		list_for_each_entry(b, &pks_pool.lists[i], list) {
			seq_printf(m, "0x%lx 0x%lx %u\n", b->base_pfn,
				   b->base_pfn + PKS_BLOCK_PAGES, b->nr_free);
			if (seq_has_overflowed(m))
				break;
		}
	spin_unlock_irqrestore(&pks_pool.lock, flags);
}
#endif

int __init pks_place_init(void)
{
	unsigned long nr;
	unsigned int cpu;
	int ret;

	nr = (max_pfn + PKS_BLOCK_PAGES - 1) >> PKS_BLOCK_ORDER;
	pcache_pks_block_map = kvcalloc(nr, sizeof(*pcache_pks_block_map),
					GFP_KERNEL);
	if (!pcache_pks_block_map)
		return -ENOMEM;
	pcache_pks_nr_blocks_max = nr;

	for_each_possible_cpu(cpu)
		INIT_WORK(&per_cpu_ptr(&pks_mags, cpu)->drain_work,
			  pks_drain_work_fn);

	ret = cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
					"mm/pcache_pks:drain", NULL,
					pks_cpu_offline);
	if (ret < 0) {
		pr_err("cpuhp setup failed: %d\n", ret);
		goto err_free;
	}
	pks_cpuhp_state = ret;

	ret = register_shrinker(&pks_shrinker);
	if (ret) {
		pr_err("shrinker registration failed\n");
		cpuhp_remove_state_nocalls(pks_cpuhp_state);
		goto err_free;
	}
	return 0;

err_free:
	kvfree(pcache_pks_block_map);
	pcache_pks_block_map = NULL;
	pcache_pks_nr_blocks_max = 0;
	return ret;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * Protected page cache: a static pool, the floor of the evaluation.
 *
 * At boot, pcache_pks.reserve=<size> worth of 2 MiB blocks is taken from the
 * buddy allocator, spread evenly over the nodes, tagged with one TLB flush,
 * and split into order-0 pages. After that the pool never grows, shrinks,
 * tags, untags, flushes, reclaims or evicts: protected pages only move
 * between per-CPU lists and a global list. What a workload pays on this
 * kernel over an unprotected one is therefore the cost of the protection
 * mechanism alone, the floor for any placement.
 *
 * When the reserve is used up, an allocation fails and the page cache sees
 * -ENOMEM. That is counted in /sys/kernel/mm/pcache_pks/alloc_failures: a
 * measurement on this kernel is valid only if it stays 0. The reserve is never
 * given back; a static boot has that much less memory for everything else.
 *
 * For evaluation only.
 */
#define pr_fmt(fmt) "pcache_pks: " fmt

#include <linux/atomic.h>
#include <linux/bitmap.h>
#include <linux/cpuhotplug.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/local_lock.h>
#include <linux/mm.h>
#include <linux/nodemask.h>
#include <linux/page_owner.h>
#include <linux/percpu.h>
#include <linux/printk.h>
#include <linux/sched/mm.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include "../internal.h"
#include "internal.h"

/*
 * Pages moved between a CPU's list and the global list at a time. Per-CPU
 * lists are what keeps the floor below the dynamic placements at many writers:
 * with one locked list it would be the slowest of them.
 */
#define PKS_STATIC_BATCH	64
#define PKS_STATIC_FREEZE_RETRIES 4

struct pks_static_pcp {
	local_lock_t		lock;
	unsigned int		count;
	struct list_head	pages;
};

static DEFINE_PER_CPU(struct pks_static_pcp, pks_static_pcp) = {
	.lock = INIT_LOCAL_LOCK(lock),
};

static DEFINE_SPINLOCK(pks_static_lock);	/* the global list */
static LIST_HEAD(pks_static_free);
static unsigned long pks_static_nr_free;
static unsigned long pks_static_blocks __ro_after_init;
static atomic_long_t pks_static_alloc_failures;
static int pks_cpuhp_state __ro_after_init;

unsigned long *pcache_pks_static_map __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_static_map);

unsigned long pcache_pks_static_nr_blocks __read_mostly;
EXPORT_SYMBOL_GPL(pcache_pks_static_nr_blocks);

static unsigned long pks_reserve_bytes __initdata;

static int __init setup_pcache_pks_reserve(char *str)
{
	unsigned long bytes;
	char *end;

	if (!str)
		return -EINVAL;
	bytes = memparse(str, &end);
	if (*end)
		return -EINVAL;
	pks_reserve_bytes = bytes;
	return 0;
}
early_param("pcache_pks.reserve", setup_pcache_pks_reserve);

static unsigned long pks_block_addr(struct page *block)
{
	return (unsigned long)page_address(block);
}

/* IRQs disabled. Move up to a batch of pages from the global list to @pcp. */
static unsigned int pks_static_refill(struct pks_static_pcp *pcp)
{
	unsigned int n = 0;

	spin_lock(&pks_static_lock);
	while (n < PKS_STATIC_BATCH && !list_empty(&pks_static_free)) {
		list_move(pks_static_free.next, &pcp->pages);
		n++;
	}
	pks_static_nr_free -= n;
	spin_unlock(&pks_static_lock);
	pcp->count += n;
	return n;
}

/* IRQs disabled. Give the coldest @n pages of @pcp back to the global list. */
static void pks_static_spill(struct pks_static_pcp *pcp, unsigned int n)
{
	unsigned int i;

	spin_lock(&pks_static_lock);
	for (i = 0; i < n; i++)
		list_move(pcp->pages.prev, &pks_static_free);
	pks_static_nr_free += n;
	spin_unlock(&pks_static_lock);
	pcp->count -= n;
}

/*
 * Take one page from this CPU's list. A page that memory_failure() has marked
 * is dropped from the pool for good instead of being handed out.
 */
static struct page *pks_static_take(void)
{
	struct pks_static_pcp *pcp;
	struct page *page = NULL;
	unsigned long flags;

	local_lock_irqsave(&pks_static_pcp.lock, flags);
	pcp = this_cpu_ptr(&pks_static_pcp);
	while (pcp->count || pks_static_refill(pcp)) {
		page = list_first_entry(&pcp->pages, struct page, lru);
		list_del(&page->lru);
		pcp->count--;
		if (likely(!PageHWPoison(page)))
			break;
		page = NULL;
	}
	local_unlock_irqrestore(&pks_static_pcp.lock, flags);
	return page;
}

struct folio *pcache_pks_alloc_folio(gfp_t gfp, unsigned int order)
{
	struct page *page;

	if (WARN_ON_ONCE(order) || (gfp & __GFP_ZERO))
		return NULL;

	page = pks_static_take();
	if (unlikely(!page)) {
		atomic_long_inc(&pks_static_alloc_failures);
		if (!(gfp & __GFP_NOWARN))
			pr_warn_ratelimited("static reserve exhausted\n");
		return NULL;
	}
	post_alloc_hook(page, 0, gfp);
	return page_folio(page);
}

/*
 * The page allocator's free path hands every protected page back here, from
 * any context, softirq bio completion included.
 */
void pcache_pks_recycle_page(struct page *page)
{
	struct pks_static_pcp *pcp;
	unsigned long flags;

	local_lock_irqsave(&pks_static_pcp.lock, flags);
	pcp = this_cpu_ptr(&pks_static_pcp);
	list_add(&page->lru, &pcp->pages);
	if (++pcp->count >= 2 * PKS_STATIC_BATCH)
		pks_static_spill(pcp, PKS_STATIC_BATCH);
	local_unlock_irqrestore(&pks_static_pcp.lock, flags);
}

/* The list of a CPU that went offline goes to the global list. */
static int pks_static_cpu_offline(unsigned int cpu)
{
	struct pks_static_pcp *pcp = per_cpu_ptr(&pks_static_pcp, cpu);
	unsigned long flags;

	spin_lock_irqsave(&pks_static_lock, flags);
	list_splice_init(&pcp->pages, &pks_static_free);
	pks_static_nr_free += pcp->count;
	pcp->count = 0;
	spin_unlock_irqrestore(&pks_static_lock, flags);
	return 0;
}

const char *pks_place_backend_name(void)
{
	return "static";
}

/* Pages on per-CPU lists are free too, so that idle means tagged == free. */
void pks_place_info(struct pks_place_info *info)
{
	unsigned long free = READ_ONCE(pks_static_nr_free);
	unsigned int cpu;

	for_each_online_cpu(cpu)
		free += READ_ONCE(per_cpu_ptr(&pks_static_pcp, cpu)->count);
	info->tagged_pages = pks_static_blocks * PKS_BLOCK_PAGES;
	info->free_pages = min(free, info->tagged_pages);
}

static ssize_t alloc_failures_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n",
			  atomic_long_read(&pks_static_alloc_failures));
}
static struct kobj_attribute alloc_failures_attr = __ATTR_RO(alloc_failures);

const struct attribute *pks_place_extra_attr(void)
{
	return &alloc_failures_attr.attr;
}

#ifdef CONFIG_PCACHE_PKS_DEBUG
void pks_place_show_status(struct seq_file *m)
{
	seq_printf(m, "static_blocks:       %lu\n", pks_static_blocks);
	seq_printf(m, "static_alloc_failures: %lu\n",
		   atomic_long_read(&pks_static_alloc_failures));
}

/* One "start_pfn end_pfn" line per reserved block. */
void pks_place_show_blocks(struct seq_file *m)
{
	unsigned long idx;

	for_each_set_bit(idx, pcache_pks_static_map,
			 pcache_pks_static_nr_blocks)
		seq_printf(m, "0x%lx 0x%lx\n", idx << PKS_BLOCK_ORDER,
			   (idx + 1) << PKS_BLOCK_ORDER);
}
#endif

/*
 * Take up to @want 2 MiB blocks, one node after another, onto @blocks. A node
 * that has no block left is skipped from then on, so that the reserve fills
 * also when the nodes differ in size. Not movable, so never from a CMA area.
 */
static unsigned long __init pks_static_take_blocks(unsigned long want,
						   struct list_head *blocks)
{
	const gfp_t gfp = GFP_KERNEL | __GFP_THISNODE | __GFP_NOWARN |
			  __GFP_ZERO;
	nodemask_t nodes = node_states[N_NORMAL_MEMORY];
	unsigned long got = 0;
	int nid = first_node(nodes);

	while (got < want && !nodes_empty(nodes)) {
		struct page *block = NULL;
		unsigned int retries;

		for (retries = 0; retries < PKS_STATIC_FREEZE_RETRIES;
		     retries++) {
			block = alloc_pages_node(nid, gfp, PKS_BLOCK_ORDER);
			if (!block)
				break;
			if ((page_to_pfn(block) >> PKS_BLOCK_ORDER) >=
			    pcache_pks_static_nr_blocks) {
				__free_pages(block, PKS_BLOCK_ORDER);
				block = NULL;
				break;
			}
			if (page_ref_freeze(block, 1))
				break;
			__free_pages(block, PKS_BLOCK_ORDER);
			block = NULL;
		}
		if (!block) {
			node_clear(nid, nodes);
		} else {
			list_add_tail(&block->lru, blocks);
			got++;
		}
		nid = next_node_in(nid, nodes);
		cond_resched();
	}
	return got;
}

/*
 * Tag every block of @blocks and flush all CPUs once. On failure untag them
 * all again, free the clean ones and leak the ones whose key might still be
 * set.
 */
static int __init pks_static_protect(struct list_head *blocks)
{
	unsigned int noreclaim = memalloc_noreclaim_save();
	struct page *block, *next;
	bool flush_all = false;
	int err = 0;

	vm_unmap_aliases();
	list_for_each_entry(block, blocks, lru) {
		err = pks_range_protect(pks_block_addr(block), PMD_SIZE,
					&flush_all);
		if (err)
			break;
		cond_resched();
	}
	if (err) {
		list_for_each_entry_safe(block, next, blocks, lru)
			if (WARN_ON_ONCE(pks_range_unprotect(pks_block_addr(block),
							     PMD_SIZE, NULL)))
				list_del(&block->lru);
	}
	memalloc_noreclaim_restore(noreclaim);

	/* One full flush: per-leaf invlpg would be 16384 per CPU for 32 GiB */
	pks_flush_tlb(NULL, NULL, true);

	if (err) {
		list_for_each_entry_safe(block, next, blocks, lru) {
			list_del(&block->lru);
			set_page_refcounted(block);
			__free_pages(block, PKS_BLOCK_ORDER);
		}
	}
	return err;
}

int __init pks_place_init(void)
{
	unsigned long want = pks_reserve_bytes >> PMD_SHIFT, got;
	struct page *block, *next;
	unsigned int cpu;
	LIST_HEAD(blocks);
	int ret;

	if (!want) {
		pr_err("the static placement needs pcache_pks.reserve=<size>, at least 2M\n");
		return -EINVAL;
	}

	pcache_pks_static_nr_blocks = DIV_ROUND_UP(max_pfn, PKS_BLOCK_PAGES);
	pcache_pks_static_map = bitmap_zalloc(pcache_pks_static_nr_blocks,
					      GFP_KERNEL);
	if (!pcache_pks_static_map)
		return -ENOMEM;

	for_each_possible_cpu(cpu)
		INIT_LIST_HEAD(&per_cpu_ptr(&pks_static_pcp, cpu)->pages);
	ret = cpuhp_setup_state_nocalls(CPUHP_BP_PREPARE_DYN,
					"mm/pcache_pks:static", NULL,
					pks_static_cpu_offline);
	if (ret < 0)
		goto err_map;
	pks_cpuhp_state = ret;

	got = pks_static_take_blocks(want, &blocks);
	if (!got) {
		ret = -ENOMEM;
		goto err_cpuhp;
	}
	ret = pks_static_protect(&blocks);
	if (ret)
		goto err_cpuhp;

	list_for_each_entry_safe(block, next, &blocks, lru) {
		unsigned long i;

		list_del(&block->lru);
		pks_audit_protected(pks_block_addr(block), PMD_SIZE);
		set_bit(page_to_pfn(block) >> PKS_BLOCK_ORDER,
			pcache_pks_static_map);
		split_page_owner(block, PKS_BLOCK_PAGES);
		for (i = 0; i < PKS_BLOCK_PAGES; i++)
			list_add_tail(&block[i].lru, &pks_static_free);
		cond_resched();
	}
	pks_static_blocks = got;
	pks_static_nr_free = got * PKS_BLOCK_PAGES;
	pks_stat_add(PKS_STAT_TAG, got);

	if (got < want)
		pr_warn("static placement reserved only %lu of %lu MiB\n",
			got << (PMD_SHIFT - 20), want << (PMD_SHIFT - 20));
	else
		pr_info("static placement reserved %lu MiB\n",
			got << (PMD_SHIFT - 20));
	return 0;

err_cpuhp:
	cpuhp_remove_state_nocalls(pks_cpuhp_state);
err_map:
	bitmap_free(pcache_pks_static_map);
	pcache_pks_static_map = NULL;
	pcache_pks_static_nr_blocks = 0;
	return ret;
}

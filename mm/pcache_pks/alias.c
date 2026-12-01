// SPDX-License-Identifier: GPL-2.0
/*
 * Protected page cache: the write alias, and the primitives that tag memory.
 *
 * Every protected page is mapped twice:
 *
 *   direct map   PKS_KEY_PAGE_CACHE     never write-enabled, in any context
 *   write alias  PKS_KEY_PAGE_CACHE_W   write-enabled only inside write scopes
 *
 * A store into a protected page succeeds only inside an open write scope and
 * through the alias virtual address computed by pcache_pks_waddr(). One
 * contiguous vmalloc reservation congruent at PUD granularity mirrors physical
 * memory so translation is a single constant offset addition.
 *
 * Placement backends tag and untag memory only through pks_range_protect()
 * and pks_range_unprotect(), which leave the TLB alone, and then flush a whole
 * batch at once with pks_flush_tlb().
 */
#define pr_fmt(fmt) "pcache_pks: " fmt

#include <linux/init.h>
#include <linux/io.h>
#include <linux/minmax.h>
#include <linux/mm.h>
#include <linux/pgtable.h>
#include <linux/printk.h>
#include <linux/smp.h>
#include <linux/vmalloc.h>
#include <asm/pgtable_types.h>
#include <asm/set_memory.h>
#include <asm/tlbflush.h>
#include "../internal.h"
#include "internal.h"

unsigned long pcache_pks_alias_delta __ro_after_init;
EXPORT_SYMBOL_GPL(pcache_pks_alias_delta);

static struct vm_struct *pks_alias_area __ro_after_init;
static unsigned long pks_alias_base __ro_after_init;
static unsigned long pks_alias_end __ro_after_init;

bool pks_is_alias_addr(unsigned long addr)
{
	return addr >= pks_alias_base && addr < pks_alias_end;
}

static int pks_alias_map(unsigned long addr, unsigned long size)
{
	unsigned long alias = pks_alias_addr(addr);
	int err;

	err = ioremap_page_range(alias, alias + size, __pa(addr),
				 PAGE_KERNEL_PKEY(PKS_KEY_PAGE_CACHE_W));
	if (err)
		vunmap_range_noflush(alias, alias + size);
	return err;
}

static void pks_alias_unmap(unsigned long addr, unsigned long size,
			    bool *need_flush_all)
{
	unsigned long alias = pks_alias_addr(addr);
	unsigned int level;
	pte_t *pte;

	pte = lookup_address(alias, &level);
	if (!pte || pte_none(*pte))
		return;
	if (need_flush_all && page_level_size(level) < size)
		*need_flush_all = true;
	vunmap_range_noflush(alias, alias + size);
}

/*
 * Tag [@addr, @addr + @size) of the direct map with PKS_KEY_PAGE_CACHE and map
 * its write alias, one step of at most PMD_SIZE at a time. Works the same for
 * a 4 KiB page and for 2 MiB and 4 MiB blocks. Stops at the first failure,
 * after which any part of the range may be tagged: the caller undoes it with
 * pks_range_unprotect(). Leaves the TLB to the caller, setting
 * *@need_flush_all when one invlpg per leaf would not be enough.
 */
int pks_range_protect(unsigned long addr, unsigned long size,
		      bool *need_flush_all)
{
	unsigned long end = addr + size, step;
	int err = 0;

	for (; addr < end && !err; addr += step) {
		step = min(end - addr, PMD_SIZE);
		err = set_memory_pkey_noflush(addr, step >> PAGE_SHIFT,
					      PKS_KEY_PAGE_CACHE,
					      need_flush_all);
		if (!err)
			err = pks_alias_map(addr, step);
	}
	return err;
}

/*
 * Unmap the write alias of [@addr, @addr + @size) and clear the key of its
 * direct map. Walks every step even after a failure, so that no alias leaf
 * stays mapped, and returns the first error. Leaves the TLB to the caller.
 */
int pks_range_unprotect(unsigned long addr, unsigned long size,
			bool *need_flush_all)
{
	unsigned long end = addr + size, step;
	int err = 0, ret;

	for (; addr < end; addr += step) {
		step = min(end - addr, PMD_SIZE);
		pks_alias_unmap(addr, step, need_flush_all);
		ret = set_memory_pkey_noflush(addr, step >> PAGE_SHIFT, 0,
					      need_flush_all);
		if (ret && !err)
			err = ret;
	}
	return err;
}

/*
 * On this CPU, flush the leaves that map [@addr, @addr + @size), and with
 * @flush_alias the leaves of its write alias too. Because the loop steps by
 * PMD_SIZE, @size must be PAGE_SIZE or a multiple of PMD_SIZE covered by
 * single-leaf mappings. A write alias that has just been mapped had no
 * translation before, so tagging passes false; untagging and the rollback of a
 * failed tagging pass true.
 */
void pks_flush_leaf_range(unsigned long addr, unsigned long size,
			  bool flush_alias)
{
	unsigned long end = addr + size;

	for (; addr < end; addr += PMD_SIZE) {
		flush_tlb_one_kernel(addr);
		if (flush_alias)
			flush_tlb_one_kernel(pks_alias_addr(addr));
	}
}

/*
 * One flush round on every CPU: @fn(@arg) on each, normally a loop of
 * pks_flush_leaf_range(), or a full flush when @flush_all says that per-leaf
 * invlpg does not cover the change.
 */
void pks_flush_tlb(void (*fn)(void *), void *arg, bool flush_all)
{
	if (flush_all)
		flush_tlb_all();
	else
		on_each_cpu(fn, arg, 1);
	pks_stat_inc(PKS_STAT_FLUSH);
}

int __init pks_alias_init(void)
{
	unsigned long span = PFN_PHYS(max_pfn);
	struct vm_struct *area;

	/*
	 * Align the base to PUD_SIZE so 2 MiB and 1 GiB page-table congruence
	 * with the direct map is preserved cleanly.
	 */
	area = get_vm_area(span + PUD_SIZE, VM_IOREMAP);
	if (!area) {
		pr_err("no room for the write alias in the vmalloc area\n");
		return -ENOMEM;
	}
	pks_alias_area = area;
	pks_alias_base = ALIGN((unsigned long)area->addr, PUD_SIZE);
	pks_alias_end = pks_alias_base + span;
	pcache_pks_alias_delta = pks_alias_base - PAGE_OFFSET;
	return 0;
}

void __init pks_alias_exit(void)
{
	if (!pks_alias_area)
		return;
	free_vm_area(pks_alias_area);
	pks_alias_area = NULL;
	pks_alias_base = 0;
	pks_alias_end = 0;
	pcache_pks_alias_delta = 0;
}

/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _MM_PCACHE_PKS_INTERNAL_H
#define _MM_PCACHE_PKS_INTERNAL_H

#include <linux/init.h>
#include <linux/pcache_pks.h>
#include <linux/percpu.h>

/*
 * Event counters exported through /sys/kernel/mm/pcache_pks/ on all active
 * builds, and additionally through debugfs when CONFIG_PCACHE_PKS_DEBUG=y.
 * What a tag or an untag covers, a block or a page, is up to the backend.
 */
enum pks_stat_item {
	PKS_STAT_TAG,		/* blocks or pages tagged */
	PKS_STAT_UNTAG,		/* blocks or pages untagged */
	PKS_STAT_FLUSH,		/* cross-CPU TLB flush rounds */
	PKS_STAT_GROW_FAIL,	/* growth attempts that got no memory */
	PKS_STAT_REFUSED,	/* write grants refused */
	PKS_STAT_FAULT_STORE,	/* faults by instruction class, in the */
	PKS_STAT_FAULT_STRING,	/* order of enum pks_insn_class */
	PKS_STAT_FAULT_RMW,
	PKS_STAT_FAULT_OTHER,
	PKS_STAT_FAULT_COMPLETED, /* faults after which the context went on */
	PKS_STAT_FAULT_STOPPED,	/* faults the handler declined */
	PKS_STAT_SCOPE_LEAK,	/* open scopes repaired on return to user mode */
	PKS_NR_STATS,
};

struct pks_stats {
	unsigned long count[PKS_NR_STATS];
};

DECLARE_PER_CPU(struct pks_stats, pcache_pks_stats);

static inline void pks_stat_add(enum pks_stat_item item, unsigned long n)
{
	this_cpu_add(pcache_pks_stats.count[item], n);
}

static inline void pks_stat_inc(enum pks_stat_item item)
{
	this_cpu_inc(pcache_pks_stats.count[item]);
}

unsigned long pks_stat_read(enum pks_stat_item item);

/*
 * Placement: where protected pages come from, and when their memory is
 * tagged. Exactly one backend (pool.c, zone.c, static.c or naive.c) is built
 * into a kernel and overrides these at link time. core.c and debug.c hold
 * __weak defaults, so that the core links without a backend, with the
 * protection off.
 */
struct attribute;

struct pks_place_info {
	unsigned long tagged_pages;	/* pages whose direct map is tagged */
	unsigned long free_pages;	/* of those, pages not in use */
};

const char *pks_place_backend_name(void);
int __init pks_place_init(void);
void pks_place_info(struct pks_place_info *info);
const struct attribute *pks_place_extra_attr(void);
#ifdef CONFIG_PCACHE_PKS_DEBUG
struct seq_file;

void pks_place_show_status(struct seq_file *m);
void pks_place_show_blocks(struct seq_file *m);
#endif

/* fault.c */
enum pks_insn_class {
	PKS_INSN_STORE,		/* a move to memory */
	PKS_INSN_STRING,	/* movs, stos */
	PKS_INSN_RMW,		/* add, or, adc, sbb, and, sub, xor to memory */
	PKS_INSN_OTHER,		/* anything else, and anything locked */
	PKS_NR_INSN_CLASSES,
};

extern const char * const pks_insn_class_names[PKS_NR_INSN_CLASSES];

/* scope.c */
extern const char * const pks_site_names[PKS_NR_SITES];
unsigned long pks_scope_count(enum pcache_pks_site site);
unsigned long pks_scope_total(void);

/* alias.c: the write alias, and the primitives that tag and flush */
int pks_alias_init(void);
void pks_alias_exit(void);
bool pks_is_alias_addr(unsigned long addr);
int pks_range_protect(unsigned long addr, unsigned long size,
		      bool *need_flush_all);
int pks_range_unprotect(unsigned long addr, unsigned long size,
			bool *need_flush_all);
void pks_flush_leaf_range(unsigned long addr, unsigned long size,
			  bool flush_alias);
void pks_flush_tlb(void (*fn)(void *), void *arg, bool flush_all);

static inline unsigned long pks_alias_addr(unsigned long addr)
{
	return addr + pcache_pks_alias_delta;
}

/* debug.c */
#ifdef CONFIG_PCACHE_PKS_DEBUG
void pks_debug_init(void);
void pks_audit_range(unsigned long addr, unsigned long size, int pkey);
#else
static inline void pks_debug_init(void) {}
static inline void pks_audit_range(unsigned long addr, unsigned long size,
				   int pkey)
{
}
#endif

/* Audit both mappings of protected memory: the direct map and the alias. */
static inline void pks_audit_protected(unsigned long addr, unsigned long size)
{
	pks_audit_range(addr, size, PKS_KEY_PAGE_CACHE);
	pks_audit_range(pks_alias_addr(addr), size, PKS_KEY_PAGE_CACHE_W);
}

#endif /* _MM_PCACHE_PKS_INTERNAL_H */

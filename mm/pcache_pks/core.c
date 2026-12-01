// SPDX-License-Identifier: GPL-2.0
/*
 * Protected page cache: enablement, the placement contract, and the counters.
 *
 * A mapping that asks for protection keeps its page cache in memory whose
 * kernel direct map carries a write-disabled supervisor protection key, so a
 * kernel store into such a page faults.
 *
 *   core.c   this file
 *   alias.c  the write alias, and the primitives that tag and flush
 *   scope.c  conditioned write scopes and grant refusals
 *   fault.c  instruction-class fault neutralization
 *   debug.c  key audits, debugfs status, and scope-leak tracing
 *
 * Which memory is protected, and when, is decided by one placement backend:
 * pool.c, zone.c, static.c or naive.c, whichever the kernel tree builds in.
 * It overrides the __weak defaults below.
 */
#define pr_fmt(fmt) "pcache_pks: " fmt

#include <linux/cpumask.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/mm.h>
#include <linux/pks.h>
#include <linux/printk.h>
#include <linux/sysfs.h>
#include "internal.h"

DEFINE_STATIC_KEY_FALSE(pcache_pks_enabled);
EXPORT_SYMBOL_GPL(pcache_pks_enabled);

DEFINE_PER_CPU(struct pks_stats, pcache_pks_stats);

static bool pcache_pks_param __initdata;

static int __init setup_pcache_pks(char *str)
{
	return str ? kstrtobool(str, &pcache_pks_param) : -EINVAL;
}
early_param("pcache_pks", setup_pcache_pks);

/* Placement defaults: without a backend nothing is protected. */
const char * __weak pks_place_backend_name(void)
{
	return "none";
}

int __init __weak pks_place_init(void)
{
	pr_warn("no placement backend built in\n");
	return -ENODEV;
}

void __weak pks_place_info(struct pks_place_info *info)
{
	info->tagged_pages = 0;
	info->free_pages = 0;
}

const struct attribute * __weak pks_place_extra_attr(void)
{
	return NULL;
}

/*
 * Without a backend no mapping is protected, so the page cache never calls
 * these, and pcache_pks_page() is false for every page the allocator frees.
 */
struct folio * __weak pcache_pks_alloc_folio(gfp_t gfp, unsigned int order)
{
	return NULL;
}
EXPORT_SYMBOL_GPL(pcache_pks_alloc_folio);

void __weak pcache_pks_recycle_page(struct page *page)
{
	WARN_ON_ONCE(1);
}

unsigned long pks_stat_read(enum pks_stat_item item)
{
	unsigned long sum = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu)
		sum += READ_ONCE(per_cpu(pcache_pks_stats.count[item], cpu));
	return sum;
}

#define PKS_STAT_ATTR(_name, _item)					\
static ssize_t _name##_show(struct kobject *kobj,			\
			    struct kobj_attribute *attr, char *buf)	\
{									\
	return sysfs_emit(buf, "%lu\n", pks_stat_read(_item));		\
}									\
static struct kobj_attribute _name##_attr = __ATTR_RO(_name)

#define PKS_INFO_KB_ATTR(_name, _field)					\
static ssize_t _name##_show(struct kobject *kobj,			\
			    struct kobj_attribute *attr, char *buf)	\
{									\
	struct pks_place_info info;					\
									\
	pks_place_info(&info);						\
	return sysfs_emit(buf, "%lu\n",					\
			  info._field << (PAGE_SHIFT - 10));		\
}									\
static struct kobj_attribute _name##_attr = __ATTR_RO(_name)

static ssize_t backend_show(struct kobject *kobj,
			    struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", pks_place_backend_name());
}
static struct kobj_attribute backend_attr = __ATTR_RO(backend);

PKS_INFO_KB_ATTR(tagged_kb, tagged_pages);
PKS_INFO_KB_ATTR(free_kb, free_pages);
PKS_STAT_ATTR(tag_ops, PKS_STAT_TAG);
PKS_STAT_ATTR(untag_ops, PKS_STAT_UNTAG);
PKS_STAT_ATTR(tlb_flushes, PKS_STAT_FLUSH);
PKS_STAT_ATTR(refused_grants, PKS_STAT_REFUSED);
PKS_STAT_ATTR(suppressed_faults, PKS_STAT_FAULT_COMPLETED);
PKS_STAT_ATTR(stopped_faults, PKS_STAT_FAULT_STOPPED);

static ssize_t scope_count_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n", pks_scope_total());
}
static struct kobj_attribute scope_count_attr = __ATTR_RO(scope_count);

static struct attribute *pcache_pks_attrs[] = {
	&backend_attr.attr,
	&tagged_kb_attr.attr,
	&free_kb_attr.attr,
	&tag_ops_attr.attr,
	&untag_ops_attr.attr,
	&tlb_flushes_attr.attr,
	&scope_count_attr.attr,
	&refused_grants_attr.attr,
	&suppressed_faults_attr.attr,
	&stopped_faults_attr.attr,
	NULL,
};

static const struct attribute_group pcache_pks_attr_group = {
	.attrs = pcache_pks_attrs,
};

/*
 * /sys/kernel/mm/pcache_pks/ exists exactly when the protection is active. A
 * backend may add one file of its own.
 */
static void __init pcache_pks_sysfs_init(void)
{
	const struct attribute *extra = pks_place_extra_attr();
	struct kobject *kobj = kobject_create_and_add("pcache_pks", mm_kobj);

	if (!kobj)
		goto fail;
	if (sysfs_create_group(kobj, &pcache_pks_attr_group) ||
	    (extra && sysfs_create_file(kobj, extra))) {
		kobject_put(kobj);
		goto fail;
	}
	return;
fail:
	pr_warn("sysfs counters unavailable\n");
}

static int __init pcache_pks_init(void)
{
	if (!pcache_pks_param || !pks_available())
		return 0;

	/*
	 * Page-init hardening writes freed and allocated pages through the
	 * direct map, which protected pages reject.
	 */
	if (want_init_on_alloc(0) || want_init_on_free() ||
	    page_poisoning_enabled_static() || debug_pagealloc_enabled()) {
		pr_err("incompatible page initialization active\n");
		return 0;
	}

	if (pks_alias_init())
		return 0;
	if (pks_place_init()) {
		pks_alias_exit();
		return 0;
	}

	static_branch_enable(&pcache_pks_enabled);
	pcache_pks_sysfs_init();
	pks_debug_init();
	pr_info("page-cache protection enabled (%s)\n",
		pks_place_backend_name());
	return 0;
}
subsys_initcall(pcache_pks_init);

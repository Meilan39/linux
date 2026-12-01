/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_PCACHE_PKS_H
#define _LINUX_PCACHE_PKS_H

#include <linux/pcache_pks_page.h>

#ifdef CONFIG_PCACHE_PKS

#include <linux/fs.h>
#include <linux/pagemap.h>

/*
 * A filesystem marks the mapping of a file whose page cache is to be
 * protected. How the mark is kept is up to the placement backend, which
 * replaces these two; without a backend, no mapping is protected.
 */
static inline void mapping_set_pks_protected(struct address_space *mapping)
{
}

static inline bool mapping_pks_protected(const struct address_space *mapping)
{
	return false;
}

/* Does @mapping keep its page cache in protected pages? */
static inline bool pcache_pks_mapping(const struct address_space *mapping)
{
	return pcache_pks_is_enabled() &&
	       mapping && mapping_pks_protected(mapping);
}

static inline bool pcache_pks_file(const struct file *file)
{
	return pcache_pks_mapping(file->f_mapping);
}

/*
 * Admission rule: a protected mapping holds only protected folios, and a
 * protected folio belongs only to a protected mapping.
 */
static inline bool pcache_pks_folio_fits(const struct address_space *mapping,
					 struct folio *folio)
{
	return pcache_pks_page(&folio->page) == pcache_pks_mapping(mapping);
}

#else /* !CONFIG_PCACHE_PKS */

struct address_space;
struct file;
struct folio;

static inline void mapping_set_pks_protected(struct address_space *mapping)
{
}

static inline bool mapping_pks_protected(const struct address_space *mapping)
{
	return false;
}

static inline bool pcache_pks_mapping(const struct address_space *mapping)
{
	return false;
}

static inline bool pcache_pks_file(const struct file *file)
{
	return false;
}

static inline bool pcache_pks_folio_fits(const struct address_space *mapping,
					 struct folio *folio)
{
	return true;
}

#endif /* CONFIG_PCACHE_PKS */

#endif /* _LINUX_PCACHE_PKS_H */

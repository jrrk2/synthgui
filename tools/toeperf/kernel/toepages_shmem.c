/* toepages (drivers/misc/toepages.c): new folios for a whole hole at once.
 * kernel/install.sh of synthgui's tools/toeperf appends this to mm/shmem.c,
 * because it needs shmem's block accounting.
 */
#ifdef CONFIG_TOEPAGES
#include <uapi/linux/toepages.h>

/**
 * shmem_add_new_folios - fill a hole in a tmpfs file with new pages
 * @inode: the file, locked by the caller
 * @index: the first page of the hole
 * @nr: pages; none of them may be in the page cache
 * @folios: where to return them
 *
 * What shmem_get_folio(SGP_WRITE) does for a page that is not there, for @nr
 * pages together: on a small machine nearly all of that function's time goes
 * on getting to each step, not on doing it.  The memory is taken in the
 * largest blocks there are and split up.  The folios come back unlocked, each
 * with a reference for the caller, neither cleared nor uptodate.
 *
 * Returns 0, or an error (-EEXIST: not a hole) with nothing added.
 */
int shmem_add_new_folios(struct inode *inode, pgoff_t index, unsigned int nr, struct folio **folios)
{
	struct address_space *mapping = inode->i_mapping;
	const gfp_t gfp = mapping_gfp_mask(mapping);
	XA_STATE(xas, &mapping->i_pages, index);
	unsigned int got = 0, added = 0, i;
	int error;

	error = shmem_inode_acct_blocks(inode, nr);
	if (error)
		return error;

	while (got < nr) {
		unsigned int order = min_t(unsigned int, ilog2(nr - got), MAX_PAGE_ORDER);
		struct page *page;

		for (;; order--) {
			page = alloc_pages(order ? gfp | __GFP_NORETRY | __GFP_NOWARN : gfp, order);
			if (page || !order)
				break;
		}
		error = -ENOMEM;
		if (!page)
			goto fail;
		if (order)
			split_page(page, order);
		for (i = 0; i < 1u << order; i++) {
			struct folio *folio = page_folio(page + i);

			__folio_set_locked(folio);
			__folio_set_swapbacked(folio);
			folios[got++] = folio;
		}
	}
	for (i = 0; i < nr; i++) {
		error = mem_cgroup_charge(folios[i], NULL, gfp & GFP_RECLAIM_MASK);
		if (error)
			goto fail;
	}

	do {
		xas_lock_irq(&xas);
		while (added < nr) {
			struct folio *folio = folios[added];

			xas_set(&xas, index + added);
			if (xas_load(&xas)) {
				xas_set_err(&xas, -EEXIST);
				break;
			}
			folio_ref_inc(folio);
			folio->mapping = mapping;
			folio->index = index + added;
			xas_store(&xas, folio);
			if (xas_error(&xas)) {
				folio->mapping = NULL;
				folio_ref_dec(folio);
				break;
			}
			__lruvec_stat_mod_folio(folio, NR_FILE_PAGES, 1);
			__lruvec_stat_mod_folio(folio, NR_SHMEM, 1);
			mapping->nrpages++;
			added++;
		}
		xas_unlock_irq(&xas);
	} while (xas_nomem(&xas, gfp & GFP_RECLAIM_MASK));
	error = xas_error(&xas);
	if (error)
		goto fail;

	shmem_recalc_inode(inode, nr, 0);
	for (i = 0; i < nr; i++) {
		folio_add_lru(folios[i]);
		folio_unlock(folios[i]);
	}
	return 0;

fail:
	for (i = 0; i < added; i++)
		filemap_remove_folio(folios[i]);
	for (i = 0; i < got; i++) {
		folio_unlock(folios[i]);
		folio_put(folios[i]);
	}
	shmem_inode_unacct_blocks(inode, nr);
	return error;
}
#endif /* CONFIG_TOEPAGES */

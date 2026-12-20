/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_MEMCOMP_H
#define _LINUX_MEMCOMP_H

#include <linux/types.h>
#include <linux/errno.h>

struct page;
struct vm_fault;

#ifdef CONFIG_MEMCOMP

bool memcomp_available(void);

/*
 * Prepare an isolated, locked order-0 anonymous page for storage:
 * compress it, allocate a token, set PageMemcomp and page_private(page)
 * to the token.  Returns 0 on success.
 */
int memcomp_prepare_page(struct page *page);
bool memcomp_snapshot_valid(struct page *page);

/*
 * Undo a prepared store after an unmap failure (or a failed page freeze):
 * walk the reverse mappings, restore token PTEs to present mappings,
 * drop token references and clear PageMemcomp.
 */
void memcomp_abort_page(struct page *page);

/*
 * Finish a successful store after the source page has been frozen:
 * clear PageMemcomp/page_private and drop the token's owner reference.
 * Token references held by PTEs remain.
 */
void memcomp_complete_page(struct page *page);

/* Acquire one reference on a token (for a newly installed PTE). */
bool memcomp_token_get(unsigned long token);
/* Drop one reference on an existing token (for a zapped/replaced PTE). */
void memcomp_token_put(unsigned long token);

/* Handle a fault on a memcomp PTE.  Returns a vm_fault_t value. */
unsigned int memcomp_do_swap_page(struct vm_fault *vmf, unsigned long token);

#else /* !CONFIG_MEMCOMP */

static inline bool memcomp_available(void)
{
	return false;
}

static inline bool memcomp_snapshot_valid(struct page *page)
{
	return false;
}

static inline int memcomp_prepare_page(struct page *page)
{
	return -EOPNOTSUPP;
}

static inline void memcomp_abort_page(struct page *page)
{
}

static inline void memcomp_complete_page(struct page *page)
{
}

static inline bool memcomp_token_get(unsigned long token)
{
	return false;
}

static inline void memcomp_token_put(unsigned long token)
{
}

static inline unsigned int memcomp_do_swap_page(struct vm_fault *vmf,
						unsigned long token)
{
	return 0;
}

#endif /* CONFIG_MEMCOMP */

#endif /* _LINUX_MEMCOMP_H */

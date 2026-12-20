/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/elish_v7.h>
#include <linux/moduleparam.h>
#include <linux/shrinker.h>
#include <linux/workqueue.h>

/* Order-zero anonymous faults only. Charge to the consuming mm as usual.
 * No user page is ever recycled here. Only fresh __GFP_ZERO allocations. */
static unsigned int zero_target = 128;
module_param(zero_target, uint, 0600);
static struct page *zero_pages[256];
static unsigned int zero_count;
static DEFINE_SPINLOCK(zero_lock);
static unsigned long zero_resume;

static struct page *zero_pop(void)
{
	struct page *p = NULL;

	spin_lock(&zero_lock);
	if (zero_count)
		p = zero_pages[--zero_count];
	spin_unlock(&zero_lock);
	return p;
}

static void zero_fill(struct work_struct *work)
{
	unsigned int i;

	for (i = 0; i < 64; i++) {
		unsigned int target = min_t(unsigned int, READ_ONCE(zero_target),
					    ARRAY_SIZE(zero_pages));
		struct page *p;

		if (READ_ONCE(zero_count) >= target ||
		    time_before(jiffies, READ_ONCE(zero_resume)) ||
		    global_zone_page_state(NR_FREE_PAGES) < totalram_pages / 16)
			break;
		p = alloc_page((GFP_HIGHUSER | __GFP_ZERO | __GFP_NOWARN) &
			       ~__GFP_RECLAIM);
		if (!p)
			break;
		spin_lock(&zero_lock);
		zero_pages[zero_count++] = p;
		spin_unlock(&zero_lock);
		cond_resched();
	}
}
static DECLARE_DELAYED_WORK(zero_work, zero_fill);

static unsigned long zero_scan(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long n = 0;
	struct page *p;

	WRITE_ONCE(zero_resume, jiffies + 5 * HZ);
	while (n < sc->nr_to_scan && (p = zero_pop())) {
		__free_page(p);
		n++;
	}
	return n;
}

static unsigned long zero_size(struct shrinker *s, struct shrink_control *sc)
{
	return READ_ONCE(zero_count);
}

static struct shrinker zero_shrinker = {
	.count_objects = zero_size,
	.scan_objects = zero_scan,
	.seeks = DEFAULT_SEEKS,
	.batch = 32,
};
static bool zero_ready;

static int __init zero_init(void)
{
	int ret = register_shrinker(&zero_shrinker);

	if (!ret) {
		WRITE_ONCE(zero_resume, jiffies);
		smp_store_release(&zero_ready, true);
	}
	return ret;
}
late_initcall(zero_init);

static struct page *elish_zero_get(void)
{
	if (!smp_load_acquire(&zero_ready) || !READ_ONCE(zero_target) ||
	    !elish_foreground())
		return NULL;
	if (READ_ONCE(zero_count) < 32 && !delayed_work_pending(&zero_work) &&
	    time_after_eq(jiffies, READ_ONCE(zero_resume)))
		queue_delayed_work(system_freezable_wq, &zero_work, HZ / 2);
	return READ_ONCE(zero_count) ? zero_pop() : NULL;
}

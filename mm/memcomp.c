// SPDX-License-Identifier: GPL-2.0-only
/*
 * memcomp - in-memory compression of reclaimed anonymous pages.
 *
 * 4.19 backport (reduced scope): order-0 anonymous pages, synchronous
 * compression using the kernel crypto compression API, zsmalloc payload
 * storage, a non-swap PTE entry type carrying a token, and a sysfs
 * /sys/kernel/mm/{compressor,stat} interface.
 *
 * Packed cold pages use an optional encrypted private file. No raw block writes,
 * asynchronous compression, large folios/THP, memcg source accounting,
 * precise mincore residency.  CONFIG_ZRAM must be disabled: memcomp uses
 * its own PTE entry type and a zsmalloc pool.
 */

#define pr_fmt(fmt) "memcomp: " fmt

#include <linux/mm.h>
#include <linux/vmalloc.h>
#if defined(CONFIG_LZ4KD_COMPRESS) && defined(CONFIG_LZ4KD_DECOMPRESS) && PAGE_SHIFT == 12
#include <linux/lz4kd.h>
#define MC_LZ4KDS
#endif
#include <linux/mm_types.h>
#include <linux/rmap.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/memcomp.h>
#include <linux/zsmalloc.h>
#include <linux/crypto.h>
#include <linux/idr.h>
#include <linux/slab.h>
#include <linux/rcupdate.h>
#include <linux/mutex.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/atomic.h>
#include <linux/highmem.h>
#include <linux/delayacct.h>
#include <linux/init.h>
#include <linux/vmstat.h>
#include <linux/vm_event_item.h>

#include <linux/shmem_fs.h>
#include <linux/file.h>
#include <linux/jhash.h>
#include <linux/moduleparam.h>
#include <linux/workqueue.h>
#include "internal.h"

struct memcomp_slot {
	atomic_t refs;
	unsigned long token;
	unsigned long handle;
	u32 csize, offset, bytes;
	u16 cold_len;
	bool dictionary;
	bool shared; /* sticky once a delta or duplicate references this payload */
	struct memcomp_slot *base;
	struct mc_extent *extent;
	pgoff_t index;
	unsigned long born;
	spinlock_t payload_lock;
	void *snapshot; /* owned by the locked page until unmap completes */
	struct rcu_head rcu;
};

struct memcomp_stats {
	atomic64_t stored;
	atomic64_t loaded;
	atomic64_t aborted;
	atomic64_t failed;
	atomic64_t logical_bytes;
	atomic64_t compressed_bytes;
};

struct memcomp_restore_arg {
	struct page *page;
	unsigned long token;
};

static DEFINE_IDR(memcomp_idr);
static DEFINE_SPINLOCK(memcomp_idr_lock);
#define MC_CTXS 9
struct mc_ctx {
	struct crypto_comp *tfm;
	void *buf;
	atomic_t busy;
};
static struct mc_ctx mc_ctx[MC_CTXS];
static DEFINE_MUTEX(mc_read_lock);
static DEFINE_MUTEX(mc_extra_lock);
static void *mc_extra_buf;
static struct crypto_comp *mc_extra_tfm;
static void *mc_read_buf;
static struct crypto_comp *mc_read_tfm;
static atomic64_t mc_live, mc_bytes, mc_dup, mc_delta, mc_miss, mc_skip, mc_wb;
static atomic64_t mc_attempt[2], mc_ns[2], mc_fallback[2];
static unsigned long mc_candidates[256];
static bool mc_enabled = true, mc_full;
static atomic64_t mc_poor_gain;
static unsigned int mc_limit_mb = IS_ENABLED(CONFIG_MACH_XIAOMI_ELISH) ? 12288 : 0;
static unsigned int mc_delay;
static unsigned long mc_start;
static unsigned int mc_wb_per_hour = 1024;
module_param_named(memcomp_wb_pages_hour, mc_wb_per_hour, uint, 0600);
static bool mc_writeback = IS_ENABLED(CONFIG_MACH_XIAOMI_ELISH);
module_param_named(memcomp_enabled, mc_enabled, bool, 0600);
module_param_named(memcomp_limit_mb, mc_limit_mb, uint, 0600);
module_param_named(memcomp_delay, mc_delay, uint, 0400);
module_param_named(memcomp_writeback, mc_writeback, bool, 0600);
static void mc_write_batch(struct work_struct *work);
static DECLARE_WORK(mc_work, mc_write_batch);
static unsigned long mc_next_batch;
static struct kmem_cache *memcomp_slot_cache;
static struct zs_pool *memcomp_pool;
static struct crypto_comp *memcomp_tfm;
static const char *memcomp_comp_name;
static bool mc_bounded_lz4, mc_sddc;
static unsigned int mc_capacity = PAGE_SIZE;
static atomic64_t mc_dict_hits, mc_rank_hits, mc_dict_saved;
static unsigned int mc_wb_per_day = 24 * 1024;
static unsigned int mc_wb_today;
module_param_named(memcomp_wb_pages_day, mc_wb_per_day, uint, 0600);
#ifdef MC_LZ4KDS
/* Each 64-bit publication couples the full sample hash to its token. */
static u64 mc_similar[3][2048];
static atomic_t mc_dict_busy = ATOMIC_INIT(0);
static u8 *mc_pair, *mc_encoded, *mc_restore;
static void *mc_state;
#endif
static struct crypto_comp *mc_zread, *mc_zwrite, *mc_decode;
static void *mc_scratch;

static void mc_init_cold(void)
{
	if (!strcmp(memcomp_comp_name, "zstd"))
		return;
	mc_zread = crypto_alloc_comp("zstd", 0, 0);
	if (IS_ERR(mc_zread))
		goto disable;
	mc_zwrite = crypto_alloc_comp("zstd", 0, 0);
	if (IS_ERR(mc_zwrite))
		goto free_read;
	mc_decode = crypto_alloc_comp(memcomp_comp_name, 0, 0);
	if (IS_ERR(mc_decode))
		goto free_write;
	mc_scratch = kmalloc(2 * PAGE_SIZE, GFP_KERNEL);
	if (mc_scratch)
		return;
	crypto_free_comp(mc_decode);
free_write:
	crypto_free_comp(mc_zwrite);
free_read:
	crypto_free_comp(mc_zread);
disable:
	mc_zread = NULL;
}
static struct memcomp_stats memcomp_stat;
static bool memcomp_ready __read_mostly;

static char memcomp_boot_compressor[CRYPTO_MAX_ALG_NAME];
static char memcomp_active_compressor[CRYPTO_MAX_ALG_NAME];

#include "memcomp_hybrid.h"

static void memcomp_slot_free_rcu(struct rcu_head *head)
{
	struct memcomp_slot *slot = container_of(head, struct memcomp_slot, rcu);

	kmem_cache_free(memcomp_slot_cache, slot);
}

static struct memcomp_slot *memcomp_slot_get(unsigned long token)
{
	struct memcomp_slot *slot;

	rcu_read_lock();
	slot = idr_find(&memcomp_idr, token);
	if (slot && !atomic_inc_not_zero(&slot->refs))
		slot = NULL;
	rcu_read_unlock();
	return slot;
}

static void memcomp_slot_put(struct memcomp_slot *slot)
{
	if (!slot)
		return;

	if (!atomic_dec_and_test(&slot->refs))
		return;

	spin_lock(&memcomp_idr_lock);
	idr_remove(&memcomp_idr, slot->token);
	spin_unlock(&memcomp_idr_lock);

	if (slot->handle) {
		zs_free(memcomp_pool, slot->handle);
		atomic64_sub(slot->cold_len ?: slot->bytes, &mc_bytes);
	}
	mc_extent_put(slot->extent);
	if (slot->base)
		memcomp_slot_put(slot->base);
	atomic64_dec(&mc_live);
	call_rcu(&slot->rcu, memcomp_slot_free_rcu);
}

bool memcomp_available(void)
{
	unsigned long pages, limit;

	if (!smp_load_acquire(&memcomp_ready) || !READ_ONCE(mc_enabled) ||
	    time_before(jiffies, mc_start))
		return false;
	limit = READ_ONCE(mc_limit_mb);
	/* A ceiling, never an up-front reservation. Keep arithmetic in pages. */
	limit = limit ? min_t(u64, (u64)limit << (20 - PAGE_SHIFT), ULONG_MAX) :
			totalram_pages / 8;
	pages = zs_get_total_pages(memcomp_pool) +
		(atomic64_read(&mc_live) * sizeof(struct memcomp_slot) >> PAGE_SHIFT);
	/* Keep cold work reachable even when the user ceiling exceeds RAM. */
	if (pages >= min(limit, totalram_pages / 8) && current_is_kswapd() &&
	    (mc_zread || (READ_ONCE(mc_writeback) && READ_ONCE(mc_disk.file) != NULL))) {
		unsigned long next = READ_ONCE(mc_next_batch);

		if (time_after_eq(jiffies, next) &&
		    cmpxchg(&mc_next_batch, next, jiffies + HZ) == next)
			schedule_work(&mc_work);
	}
	if (pages >= limit)
		WRITE_ONCE(mc_full, true);
	else if (READ_ONCE(mc_full) && pages < limit - limit / 16)
		WRITE_ONCE(mc_full, false);
	return !READ_ONCE(mc_full);
}

bool memcomp_token_get(unsigned long token)
{
	struct memcomp_slot *slot = memcomp_slot_get(token);

	if (!slot)
		return false;
	/* The reference obtained by memcomp_slot_get() becomes the PTE ref. */
	return true;
}

void memcomp_token_put(unsigned long token)
{
	struct memcomp_slot *slot = memcomp_slot_get(token);

	if (!slot)
		return;
	/*
	 * Drop the temporary lookup ref and the PTE/owner ref.  The target
	 * ref is guaranteed to exist while a PTE or an owner is live.
	 */
	memcomp_slot_put(slot);
	memcomp_slot_put(slot);
}

#include <linux/elish_frame.h>
#include "memcomp_payload.h"

int memcomp_prepare_page(struct page *page)
{
	void *snapshot;
	int ret;

	if (!memcomp_available())
		return -EOPNOTSUPP;
	if (!page || !PageAnon(page) || !PageSwapBacked(page) ||
	    PageSwapCache(page) || PageKsm(page) || PageTransCompound(page) ||
	    PageUnevictable(page) || PageMemcomp(page) || !page_address(page) ||
	    page_mapcount(page) != 1 || page_count(page) != 2)
		return -EINVAL;

	/* The page lock does not serialize userspace stores. Compress a private
	 * copy and validate it after clearing the only PTE and flushing its TLB.
	 */
	snapshot = kmemdup(page_address(page), PAGE_SIZE, GFP_NOWAIT);
	if (!snapshot)
		return -ENOMEM;
	{
		int bg = !!current_is_kswapd();
		u64 start = ktime_get_ns();

		ret = memcomp_store_snapshot(page, snapshot, bg);
		atomic64_inc(&mc_attempt[bg]);
		atomic64_add(ktime_get_ns() - start, &mc_ns[bg]);
		if (ret)
			atomic64_inc(&mc_fallback[bg]);
	}
	if (ret)
		kfree(snapshot);
	return ret;
}

bool memcomp_snapshot_valid(struct page *page)
{
	struct memcomp_slot *slot;
	bool valid;

	if (page_mapcount(page) != 1 || page_count(page) != 2)
		return false;
	rcu_read_lock();
	slot = idr_find(&memcomp_idr, page_private(page));
	valid = slot && slot->snapshot &&
		!memcmp(slot->snapshot, page_address(page), PAGE_SIZE);
	rcu_read_unlock();
	return valid;
}

static void memcomp_release_owner(unsigned long token)
{
	struct memcomp_slot *slot;

	/* The owner reference pins this slot throughout the lookup. */
	rcu_read_lock();
	slot = idr_find(&memcomp_idr, token);
	rcu_read_unlock();
	if (WARN_ON_ONCE(!slot))
		return;
	kfree(slot->snapshot);
	slot->snapshot = NULL;
	memcomp_slot_put(slot);
}

/*
 * Restore a token PTE found by rmap_walk() back to a present mapping of
 * @page.  Only PTEs that still carry our token are touched: a concurrent
 * fault may already have replaced one with a decompressed page.
 */
static bool memcomp_restore_one(struct page *page, struct vm_area_struct *vma,
				unsigned long address, void *data)
{
	struct memcomp_restore_arg *arg = data;
	struct mm_struct *mm = vma->vm_mm;
	pmd_t *pmd;
	pte_t *pte;
	pte_t orig, newpte;
	spinlock_t *ptl;
	swp_entry_t entry;

	if (address == -EFAULT)
		return true;

	pmd = mm_find_pmd(mm, address);
	if (!pmd)
		return true;

	pte = pte_offset_map_lock(mm, pmd, address, &ptl);
	orig = *pte;
	if (pte_present(orig) || pte_none(orig))
		goto out;

	entry = pte_to_swp_entry(orig);
	if (!is_memcomp_entry(entry) || swp_offset(entry) != arg->token)
		goto out;

	get_page(page);
	inc_mm_counter(mm, MM_ANONPAGES);
	dec_mm_counter(mm, MM_SWAPENTS);

	newpte = mk_pte(page, vma->vm_page_prot);
	/* Keep COW semantics: restored mappings start read-only. */
	newpte = pte_wrprotect(newpte);
	if (pte_swp_soft_dirty(orig))
		newpte = pte_mksoft_dirty(newpte);

	set_pte_at(mm, address, pte, newpte);
	page_add_anon_rmap(page, vma, address, false);
	update_mmu_cache(vma, address, pte);

	pte_unmap_unlock(pte, ptl);
	memcomp_token_put(arg->token);
	return true;
out:
	pte_unmap_unlock(pte, ptl);
	return true;
}

void memcomp_abort_page(struct page *page)
{
	struct memcomp_restore_arg arg;
	struct rmap_walk_control rwc;
	unsigned long token;

	if (!page || !PageMemcomp(page))
		return;

	token = page_private(page);
	arg.page = page;
	arg.token = token;

	memset(&rwc, 0, sizeof(rwc));
	rwc.rmap_one = memcomp_restore_one;
	rwc.arg = &arg;
	rwc.anon_lock = page_lock_anon_vma_read;

	rmap_walk(page, &rwc);

	ClearPageMemcomp(page);
	set_page_private(page, 0);
	memcomp_release_owner(token);
	atomic64_inc(&memcomp_stat.aborted);
}

void memcomp_complete_page(struct page *page)
{
	unsigned long token;

	if (!page || !PageMemcomp(page))
		return;

	token = page_private(page);
	ClearPageMemcomp(page);
	set_page_private(page, 0);
	/* Drop the owner reference; PTE references keep the slot alive. */
	memcomp_release_owner(token);
}

unsigned int memcomp_do_swap_page(struct vm_fault *vmf, unsigned long token)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct memcomp_slot *slot;
	struct mem_cgroup *memcg = NULL;
	struct page *page;
	pte_t orig_pte, pte;
	int ret;

	/* A competing fault may already have released or reused this ID. */
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!pte_same(*vmf->pte, vmf->orig_pte)) {
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		return 0;
	}
	slot = memcomp_slot_get(token);
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	if (!slot) {
		pr_err_ratelimited("fault on unknown token %lu\n", token);
		return VM_FAULT_SIGBUS;
	}

	page = alloc_page_vma(GFP_HIGHUSER_MOVABLE, vma, vmf->address);
	if (!page) {
		memcomp_slot_put(slot);
		return VM_FAULT_OOM;
	}

	ret = memcomp_decompress_page(slot, page);
	if (ret) {
		put_page(page);
		memcomp_slot_put(slot);
		atomic64_inc(&memcomp_stat.failed);
		return ret == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
	}

	if (mem_cgroup_try_charge_delay(page, mm, GFP_KERNEL, &memcg, false)) {
		put_page(page);
		memcomp_slot_put(slot);
		return VM_FAULT_OOM;
	}

	__SetPageLocked(page);
	__SetPageSwapBacked(page);
	__SetPageUptodate(page);

	orig_pte = vmf->orig_pte;
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!pte_same(*vmf->pte, orig_pte)) {
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		mem_cgroup_cancel_charge(page, memcg, false);
		unlock_page(page);
		put_page(page);
		memcomp_slot_put(slot);
		return 0;
	}

	inc_mm_counter(mm, MM_ANONPAGES);
	dec_mm_counter(mm, MM_SWAPENTS);

	pte = mk_pte(page, vmf->vma_page_prot);
	if (vmf->flags & FAULT_FLAG_WRITE) {
		pte = maybe_mkwrite(pte_mkdirty(pte), vmf->vma_flags);
		vmf->flags &= ~FAULT_FLAG_WRITE;
		ret |= VM_FAULT_WRITE;
	}
	if (pte_swp_soft_dirty(orig_pte))
		pte = pte_mksoft_dirty(pte);

	set_pte_at(mm, vmf->address, vmf->pte, pte);
	update_mmu_cache(vma, vmf->address, vmf->pte);

	page_add_new_anon_rmap(page, vma, vmf->address, false);
	mem_cgroup_commit_charge(page, memcg, false, false);
	lru_cache_add_active_or_unevictable(page, vma);

	unlock_page(page);
	pte_unmap_unlock(vmf->pte, vmf->ptl);

	/* Drop the lookup reference and the PTE reference on the token. */
	memcomp_slot_put(slot);
	memcomp_slot_put(slot);

	atomic64_inc(&memcomp_stat.loaded);
	ret |= VM_FAULT_MAJOR;
	count_vm_event(PGMAJFAULT);
	return ret;
}

static ssize_t memcomp_compressor_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s\n", mc_sddc ? "lz4kds" : (memcomp_comp_name ?: "none"));
}

static ssize_t memcomp_stat_show(struct kobject *kobj,
				 struct kobj_attribute *attr, char *buf)
{
	unsigned long pool_bytes = 0;
	int len = 0;

	if (memcomp_pool)
		pool_bytes = zs_get_total_pages(memcomp_pool) * PAGE_SIZE;

	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "stored %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.stored));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "loaded %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.loaded));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "aborted %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.aborted));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "failed %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.failed));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "logical_bytes %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.logical_bytes));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "compressed_bytes %llu\n",
			 (unsigned long long)atomic64_read(&memcomp_stat.compressed_bytes));
	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "pool_bytes %lu\n", pool_bytes);
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"live_slots %lld\nresident_payload_bytes %lld\ndedup %lld\ndelta %lld\n"
		"context_miss %lld\nincompressible %lld\nbacked %lld\n"
		"direct_attempt_ns_fallback %lld %lld %lld\nkswapd_attempt_ns_fallback %lld %lld %lld\n",
		atomic64_read(&mc_live), atomic64_read(&mc_bytes), atomic64_read(&mc_dup),
		atomic64_read(&mc_delta), atomic64_read(&mc_miss), atomic64_read(&mc_skip),
		atomic64_read(&mc_wb), atomic64_read(&mc_attempt[0]), atomic64_read(&mc_ns[0]),
		atomic64_read(&mc_fallback[0]), atomic64_read(&mc_attempt[1]),
		atomic64_read(&mc_ns[1]), atomic64_read(&mc_fallback[1]));
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"dictionary_hits %lld\npoor_gain %lld\nlimit_mb %u\nswap_backing_available %u\n",
		atomic64_read(&mc_dict_hits), atomic64_read(&mc_poor_gain), READ_ONCE(mc_limit_mb),
		(unsigned int)(READ_ONCE(mc_writeback) && READ_ONCE(mc_disk.file) != NULL));
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"multi_sample_hits %lld\ndictionary_saved_bytes %lld\n"
		"wb_pages_window %u\nwb_pages_day_limit %u\n",
		atomic64_read(&mc_rank_hits), atomic64_read(&mc_dict_saved),
		READ_ONCE(mc_wb_today), READ_ONCE(mc_wb_per_day));
	len += scnprintf(buf + len, PAGE_SIZE - len,
		"hybrid_live %d\nhybrid_reads %lld\nhybrid_writes %lld\n"
		"hybrid_errors %lld\nhybrid_cache_hits %lld\nhybrid_stale %lld\nhybrid_empty %lld\n",
		atomic_read(&mc_disk.live), atomic64_read(&mc_disk.reads),
		atomic64_read(&mc_disk.writes), atomic64_read(&mc_disk.errors),
		atomic64_read(&mc_disk.restored), atomic64_read(&mc_disk.stale), atomic64_read(&mc_disk.empty));
	return len;
}

static struct kobj_attribute memcomp_compressor_attr =
	__ATTR(compressor, 0444, memcomp_compressor_show, NULL);
static struct kobj_attribute memcomp_stat_attr =
	__ATTR(stat, 0444, memcomp_stat_show, NULL);

static struct attribute *memcomp_attrs[] = {
	&memcomp_compressor_attr.attr,
	&memcomp_stat_attr.attr,
	NULL,
};

static struct attribute_group memcomp_attr_group = {
	.attrs = memcomp_attrs,
};

static int __init memcomp_compressor_setup(char *str)
{
	if (str && *str)
		strscpy(memcomp_boot_compressor, str,
			sizeof(memcomp_boot_compressor));
	return 1;
}
__setup("memcomp.compressor=", memcomp_compressor_setup);

static int __init memcomp_init(void)
{
	const char *wanted;
	const char *fallbacks[] = { "lz4", "lzo", "lz4hc" };
	int i;

	wanted = memcomp_boot_compressor[0] ?
		 memcomp_boot_compressor : CONFIG_MEMCOMP_DEFAULT_COMPRESSOR;

#ifdef MC_LZ4KDS
	mc_sddc = !strcmp(wanted, "lz4kds");
	if (mc_sddc)
		wanted = "lz4kd";
#endif
	if (!crypto_has_comp(wanted, 0, 0))
		goto try_fallback;

	memcomp_tfm = crypto_alloc_comp(wanted, 0, 0);
	if (!IS_ERR_OR_NULL(memcomp_tfm)) {
		strscpy(memcomp_active_compressor, wanted,
			sizeof(memcomp_active_compressor));
		goto got_comp;
	}

try_fallback:
	mc_sddc = false;
	for (i = 0; i < ARRAY_SIZE(fallbacks); i++) {
		if (!crypto_has_comp(fallbacks[i], 0, 0))
			continue;
		memcomp_tfm = crypto_alloc_comp(fallbacks[i], 0, 0);
		if (!IS_ERR_OR_NULL(memcomp_tfm)) {
			strscpy(memcomp_active_compressor, fallbacks[i],
				sizeof(memcomp_active_compressor));
			pr_warn("compressor '%s' unavailable, using '%s'\n",
				wanted, fallbacks[i]);
			goto got_comp;
		}
	}

	pr_err("no usable compression algorithm (wanted '%s')\n", wanted);
	return -ENODEV;

got_comp:
	memcomp_pool = zs_create_pool("memcomp");
	if (!memcomp_pool) {
		pr_err("failed to create zsmalloc pool\n");
		crypto_free_comp(memcomp_tfm);
		memcomp_tfm = NULL;
		return -ENOMEM;
	}

	memcomp_slot_cache = kmem_cache_create("memcomp_slot",
					       sizeof(struct memcomp_slot), 0,
					       0, NULL);
	if (!memcomp_slot_cache) {
		pr_err("failed to create slot cache\n");
		zs_destroy_pool(memcomp_pool);
		memcomp_pool = NULL;
		crypto_free_comp(memcomp_tfm);
		memcomp_tfm = NULL;
		return -ENOMEM;
	}

	memcomp_comp_name = memcomp_active_compressor;
	mc_bounded_lz4 = !strcmp(memcomp_comp_name, "lz4");
	/* LZ4KD checks the worst-case bound before examining the input. */
	if (!strcmp(memcomp_comp_name, "lz4kd"))
		mc_capacity = 2 * PAGE_SIZE;
	mc_read_tfm = crypto_alloc_comp(memcomp_comp_name, 0, 0);
	mc_read_buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (IS_ERR(mc_read_tfm) || !mc_read_buf) {
		if (!IS_ERR(mc_read_tfm))
			crypto_free_comp(mc_read_tfm);
		kfree(mc_read_buf);
		kmem_cache_destroy(memcomp_slot_cache);
		zs_destroy_pool(memcomp_pool);
		crypto_free_comp(memcomp_tfm);
		return -ENOMEM;
	}
	for (i = 0; i < MC_CTXS; i++) {
		mc_ctx[i].tfm = i ? crypto_alloc_comp(memcomp_comp_name, 0, 0) : memcomp_tfm;
		if (IS_ERR(mc_ctx[i].tfm)) {
			mc_ctx[i].tfm = NULL;
			break;
		}
		mc_ctx[i].buf = kmalloc(mc_capacity, GFP_KERNEL);
		if (!mc_ctx[i].buf) {
			if (!i) {
				crypto_free_comp(mc_read_tfm);
				kfree(mc_read_buf);
				crypto_free_comp(memcomp_tfm);
				kmem_cache_destroy(memcomp_slot_cache);
				zs_destroy_pool(memcomp_pool);
				return -ENOMEM;
			}
			crypto_free_comp(mc_ctx[i].tfm);
			mc_ctx[i].tfm = NULL;
			break;
		}
	}
	/* Optional second lane for concurrent faults on non-ZSTD pages. */
	mc_extra_tfm = crypto_alloc_comp(memcomp_comp_name, 0, 0);
	if (!IS_ERR(mc_extra_tfm)) {
		mc_extra_buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
		if (!mc_extra_buf)
			crypto_free_comp(mc_extra_tfm);
	}
	mc_init_cold();
	mc_start = jiffies + min(mc_delay, 3600U) * HZ;
	mc_next_batch = jiffies;
#ifdef MC_LZ4KDS
	if (mc_sddc) {
		mc_state = vzalloc(lz4kd_encode_state_bytes_min());
		mc_pair = kmalloc(2 * PAGE_SIZE, GFP_KERNEL);
		mc_encoded = kmalloc(2 * PAGE_SIZE, GFP_KERNEL);
		mc_restore = kmalloc(2 * PAGE_SIZE, GFP_KERNEL);
		if (!mc_state || !mc_pair || !mc_encoded || !mc_restore) {
			mc_sddc = false;
			vfree(mc_state);
			kfree(mc_pair);
			kfree(mc_encoded);
			kfree(mc_restore);
			pr_warn("SDDC scratch unavailable, using lz4kd\n");
		}
	}
#endif

	if (!sysfs_create_group(mm_kobj, &memcomp_attr_group))
		pr_info("initialized with compressor %s\n",
			mc_sddc ? "lz4kds" : memcomp_active_compressor);
	else
		pr_warn("initialized with compressor %s, sysfs group failed\n",
			memcomp_active_compressor);

	smp_store_release(&memcomp_ready, true);
	return 0;
}
late_initcall(memcomp_init);

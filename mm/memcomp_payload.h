/* SPDX-License-Identifier: GPL-2.0 */
/* Private to memcomp.c. Only full immutable payloads can serve as bases. */
static unsigned long mc_count(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long n = 0;
	int i;

	for (i = 1; i < MC_CTXS; i++)
		if (!atomic_read(&mc_ctx[i].busy) && READ_ONCE(mc_ctx[i].buf))
			n++;
	return n;
}

static unsigned long mc_scan(struct shrinker *s, struct shrink_control *sc)
{
	unsigned long n = 0;
	int i;

	for (i = 1; i < MC_CTXS && n < sc->nr_to_scan; i++) {
		if (atomic_cmpxchg(&mc_ctx[i].busy, 0, 1))
			continue;
		if (mc_ctx[i].buf) {
			kfree(mc_ctx[i].buf);
			mc_ctx[i].buf = NULL;
			n++;
		}
		atomic_set_release(&mc_ctx[i].busy, 0);
	}
	return n;
}

static struct shrinker mc_shrinker = {
	.count_objects = mc_count,
	.scan_objects = mc_scan,
	.seeks = DEFAULT_SEEKS,
};

static struct mc_ctx *mc_claim(bool bg)
{
	int i;

	/* Prefer the reserve for direct reclaim, but tolerate partial init. */
	for (i = bg && mc_ctx[1].tfm ? 1 : 0; i < MC_CTXS; i++) {
		struct mc_ctx *ctx = &mc_ctx[i];

		if (!ctx->tfm || atomic_cmpxchg(&ctx->busy, 0, 1))
			continue;
		if (!ctx->buf)
			ctx->buf = kmalloc(PAGE_SIZE, GFP_NOWAIT);
		if (ctx->buf)
			return ctx;
		atomic_set_release(&ctx->busy, 0);
	}
	atomic64_inc(&mc_miss);
	return NULL;
}

/* Compressed streams of equal length may share a prefix and suffix.
 * Comparing actual bytes makes collisions harmless. No dependent chains.
 */
static void mc_share(struct memcomp_slot *slot, unsigned int key, u8 *data)
{
	struct memcomp_slot *base;
	unsigned long token = READ_ONCE(mc_candidates[key]);
	unsigned int start = 0, end = slot->csize;
	u8 *src;

	if (!token)
		return;
	base = memcomp_slot_get(token);
	if (!base)
		return;
	if (base->base || base->csize != end)
		goto drop;
	spin_lock(&base->payload_lock);
	if (base->handle && !base->cold_len) {
		src = zs_map_object(memcomp_pool, base->handle, ZS_MM_RO);
		while (start < end && data[start] == src[start])
			start++;
		while (end > start && data[end - 1] == src[end - 1])
			end--;
		zs_unmap_object(memcomp_pool, base->handle);
	}
	if (start == end || end - start + 128 < slot->csize) {
		base->shared = true;
		spin_unlock(&base->payload_lock);
		slot->base = base;
		slot->offset = start;
		slot->bytes = end - start;
		return;
	}
	spin_unlock(&base->payload_lock);
drop:
	memcomp_slot_put(base);
}

static int memcomp_store_snapshot(struct page *page, void *snapshot, bool bg)
{
	struct mc_ctx *ctx = mc_claim(bg);
	struct memcomp_slot *slot;
	unsigned int len = PAGE_SIZE, key;
	int ret = -ENOMEM, id;
	void *dst;

	if (!ctx)
		return -EAGAIN;
	/* Stop LZ4 at the largest payload we would accept anyway. */
	if (mc_bounded_lz4)
		len = PAGE_SIZE - 256;
	if (crypto_comp_compress(ctx->tfm, snapshot, PAGE_SIZE, ctx->buf, &len) ||
	    !len || len > PAGE_SIZE - 256) {
		atomic64_inc(&mc_skip);
		ret = -E2BIG;
		goto out;
	}
	slot = kmem_cache_zalloc(memcomp_slot_cache, GFP_NOWAIT);
	if (!slot)
		goto out;
	spin_lock_init(&slot->payload_lock);
	slot->snapshot = snapshot;
	slot->born = jiffies;
	slot->csize = slot->bytes = len;
	atomic_set(&slot->refs, 1);
	key = jhash(ctx->buf, min(len, 12U), len) & 255;
	mc_share(slot, key, ctx->buf);
	if (slot->bytes) {
		slot->handle = zs_malloc(memcomp_pool, slot->bytes, GFP_NOWAIT);
		if (!slot->handle)
			goto fail;
		dst = zs_map_object(memcomp_pool, slot->handle, ZS_MM_WO);
		memcpy(dst, ctx->buf + slot->offset, slot->bytes);
		zs_unmap_object(memcomp_pool, slot->handle);
	}
	idr_preload(GFP_NOWAIT);
	spin_lock(&memcomp_idr_lock);
	id = idr_alloc(&memcomp_idr, slot, 1, INT_MAX, GFP_NOWAIT);
	if (id > 0)
		slot->token = id;
	spin_unlock(&memcomp_idr_lock);
	idr_preload_end();
	if (id <= 0)
		goto fail;
	atomic64_inc(&mc_live);
	atomic64_add(slot->bytes, &mc_bytes);
	if (!slot->base)
		WRITE_ONCE(mc_candidates[key], (unsigned long)id);
	else if (slot->bytes)
		atomic64_inc(&mc_delta);
	else
		atomic64_inc(&mc_dup);
	set_page_private(page, id);
	SetPageMemcomp(page);
	atomic64_inc(&memcomp_stat.stored);
	atomic64_add(PAGE_SIZE, &memcomp_stat.logical_bytes);
	atomic64_add(len, &memcomp_stat.compressed_bytes);
	ret = 0;
	goto out;
fail:
	if (slot->handle)
		zs_free(memcomp_pool, slot->handle);
	memcomp_slot_put(slot->base);
	kmem_cache_free(memcomp_slot_cache, slot);
out:
	atomic_set_release(&ctx->busy, 0);
	if (ret)
		atomic64_inc(&memcomp_stat.failed);
	return ret;
}

static int mc_read_piece(struct memcomp_slot *slot, u8 *dst)
{
	struct page *p;
	void *src;

	if (!slot->bytes)
		return 0;
	dst += slot->offset;
	spin_lock(&slot->payload_lock);
	if (slot->handle) {
		src = zs_map_object(memcomp_pool, slot->handle, ZS_MM_RO);
		memcpy(dst, src, slot->cold_len ?: slot->bytes);
		zs_unmap_object(memcomp_pool, slot->handle);
		spin_unlock(&slot->payload_lock);
		return 0;
	}
	spin_unlock(&slot->payload_lock);
	/* Backing never changes again while our slot reference is held. */
	if (!slot->backing)
		return -EIO;
	p = shmem_read_mapping_page_gfp(slot->backing->f_mapping, 0, GFP_KERNEL);
	if (IS_ERR(p))
		return PTR_ERR(p);
	lock_page(p);
	if (p->mapping != slot->backing->f_mapping || !PageUptodate(p)) {
		unlock_page(p);
		put_page(p);
		return -EIO;
	}
	memcpy(dst, page_address(p) + slot->index, slot->bytes);
	unlock_page(p);
	put_page(p);
	return 0;
}

static int memcomp_decompress_page(struct memcomp_slot *slot, struct page *page)
{
	unsigned int len = PAGE_SIZE;
	int ret = 0;

	void *buf = mc_read_buf;
	struct crypto_comp *decoder = mc_read_tfm;
	struct mutex *lock = &mc_read_lock;

	/* A base can stay live across many dependent faults. */
	WRITE_ONCE(slot->born, jiffies);
	if (slot->base)
		WRITE_ONCE(slot->base->born, jiffies);
	if (!mutex_trylock(&mc_read_lock)) {
		if (mc_extra_buf && mutex_trylock(&mc_extra_lock)) {
			if (!slot->cold_len) {
				lock = &mc_extra_lock;
				buf = mc_extra_buf;
				decoder = mc_extra_tfm;
			} else {
				mutex_unlock(&mc_extra_lock);
				mutex_lock(&mc_read_lock);
			}
		} else {
			mutex_lock(&mc_read_lock);
		}
	}
	if (slot->base)
		ret = mc_read_piece(slot->base, buf);
	if (!ret)
		ret = mc_read_piece(slot, buf);
	if (!ret)
		ret = crypto_comp_decompress(slot->cold_len ? mc_zread : decoder,
					     buf, slot->cold_len ?: slot->csize,
					     page_address(page), &len);
	mutex_unlock(lock);
	return ret ? ret : len == PAGE_SIZE ? 0 : -EIO;
}

/* The single work item also owns writeback. Never change the encoding of
 * a base after sharing it. Readers observe payload and codec together.
 */
static void mc_repack(struct memcomp_slot *slot)
{
	unsigned int len = PAGE_SIZE;
	unsigned long old = slot->handle, fresh;
	void *raw = mc_scratch + PAGE_SIZE, *src;

	if (!old || slot->base || slot->cold_len || slot->bytes < 512)
		return;
	spin_lock(&slot->payload_lock);
	if (slot->shared) {
		spin_unlock(&slot->payload_lock);
		return;
	}
	src = zs_map_object(memcomp_pool, old, ZS_MM_RO);
	memcpy(mc_scratch, src, slot->bytes);
	zs_unmap_object(memcomp_pool, old);
	spin_unlock(&slot->payload_lock);
	if (crypto_comp_decompress(mc_decode, mc_scratch, slot->bytes, raw, &len) ||
	    len != PAGE_SIZE ||
	    crypto_comp_compress(mc_zwrite, raw, PAGE_SIZE, mc_scratch, &len) ||
	    !len || len > slot->bytes - max(128U, slot->bytes / 8))
		return;
	fresh = zs_malloc(memcomp_pool, len, GFP_NOWAIT);
	if (!fresh)
		return;
	src = zs_map_object(memcomp_pool, fresh, ZS_MM_WO);
	memcpy(src, mc_scratch, len);
	zs_unmap_object(memcomp_pool, fresh);
	if (mutex_trylock(&mc_read_lock)) {
		if (!mutex_trylock(&mc_extra_lock)) {
			mutex_unlock(&mc_read_lock);
			zs_free(memcomp_pool, fresh);
			return;
		}
		spin_lock(&slot->payload_lock);
		if (!slot->shared && slot->handle == old) {
			slot->handle = fresh;
			slot->cold_len = len;
			atomic64_sub(slot->bytes - len, &mc_bytes);
			fresh = old;
		}
		spin_unlock(&slot->payload_lock);
		mutex_unlock(&mc_extra_lock);
		mutex_unlock(&mc_read_lock);
	}
	zs_free(memcomp_pool, fresh);
}

static void mc_cold_batch(void)
{
	static int cursor;
	struct memcomp_slot *slot;
	unsigned int n;

	for (n = 0; n < 32; n++) {
		if (n >= 4 && elish_fast_frame_active())
			break;
		spin_lock(&memcomp_idr_lock);
		slot = idr_get_next(&memcomp_idr, &cursor);
		if (!slot) {
			cursor = 0;
			spin_unlock(&memcomp_idr_lock);
			break;
		}
		cursor++;
		if (time_before(jiffies, READ_ONCE(slot->born) + 30 * HZ) ||
		    !atomic_inc_not_zero(&slot->refs)) {
			spin_unlock(&memcomp_idr_lock);
			continue;
		}
		spin_unlock(&memcomp_idr_lock);
		mc_repack(slot);
		memcomp_slot_put(slot);
		cond_resched();
	}
}

/* Pack cold compressed payloads into private swap-backed shmem. The normal
 * shmem reclaim path retains swapoff and error handling. No raw swap I/O.
 */
static void mc_write_batch(struct work_struct *work)
{
	static int cursor;
	static unsigned long reset_at;
	static unsigned int issued;
	unsigned int limit = READ_ONCE(mc_wb_per_hour);
	struct memcomp_slot *batch[32], *slot;
	struct file *file;
	struct page *p;
	unsigned int n = 0, walked = 0, used = 0, i;

	if (mc_zread)
		mc_cold_batch();
	if (!READ_ONCE(mc_writeback) || !limit || get_nr_swap_pages() < 32)
		return;
	if (!reset_at || time_after_eq(jiffies, reset_at)) {
		reset_at = jiffies + 3600 * HZ;
		issued = 0;
	}
	if (issued >= limit)
		return;
	spin_lock(&memcomp_idr_lock);
	while (walked++ < 256 && n < ARRAY_SIZE(batch)) {
		slot = idr_get_next(&memcomp_idr, &cursor);
		if (!slot) {
			cursor = 0;
			break;
		}
		cursor++;
		if (time_before(jiffies, READ_ONCE(slot->born) + 30 * HZ) ||
		    !slot->handle || slot->cold_len || slot->bytes > PAGE_SIZE - used ||
		    !atomic_inc_not_zero(&slot->refs))
			continue;
		batch[n++] = slot;
		used += slot->bytes;
	}
	spin_unlock(&memcomp_idr_lock);
	if (n < 2 || used < PAGE_SIZE / 2)
		goto out;
	file = shmem_kernel_file_setup("memcomp", PAGE_SIZE, VM_NORESERVE);
	if (IS_ERR(file))
		goto out;
	p = shmem_read_mapping_page_gfp(file->f_mapping, 0, GFP_NOWAIT);
	if (IS_ERR(p)) {
		fput(file);
		goto out;
	}
	lock_page(p);
	if (p->mapping != file->f_mapping || !PageUptodate(p)) {
		unlock_page(p);
		put_page(p);
		fput(file);
		goto out;
	}
	used = 0;
	for (i = 0; i < n; i++) {
		unsigned long handle;
		void *src;

		slot = batch[i];
		spin_lock(&slot->payload_lock);
		handle = slot->handle;
		src = zs_map_object(memcomp_pool, handle, ZS_MM_RO);
		memcpy(page_address(p) + used, src, slot->bytes);
		zs_unmap_object(memcomp_pool, handle);
		/* Hold off faults until the packed page is marked dirty. */
		slot->index = used;
		slot->backing = get_file(file);
		slot->handle = 0;
		spin_unlock(&slot->payload_lock);
		zs_free(memcomp_pool, handle);
		atomic64_sub(slot->bytes, &mc_bytes);
		atomic64_inc(&mc_wb);
		used += slot->bytes;
	}
	issued++;
	set_page_dirty(p);
	unlock_page(p);
	put_page(p);
	fput(file);
out:
	for (i = 0; i < n; i++)
		memcomp_slot_put(batch[i]);
}

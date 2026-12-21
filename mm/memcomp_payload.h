/* SPDX-License-Identifier: GPL-2.0 */
/* Private to memcomp.c. Only full immutable payloads can serve as bases. */
/* Reclaim cannot reliably allocate an order-1 scratch buffer. Keep
 * bounded workspaces resident and distribute direct faults across CPUs. */
static struct mc_ctx *mc_claim(bool bg)
{
	unsigned int i, first = bg ? 1 : raw_smp_processor_id() % (MC_CTXS - 1) + 1;

	for (i = 0; i < MC_CTXS; i++) {
		unsigned int idx = i == MC_CTXS - 1 ? 0 :
			1 + (first - 1 + i) % (MC_CTXS - 1);
		struct mc_ctx *ctx = &mc_ctx[idx];

		if (ctx->buf && !atomic_cmpxchg(&ctx->busy, 0, 1))
			return ctx;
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

#ifdef MC_LZ4KDS
/* Rank one base without sorting, allocating, or decompressing losers.
 * A stale hint is harmless: mc_dictionary validates the actual bytes. */
static unsigned long mc_rank(const u32 hash[3])
{
	unsigned long token[3] = { 0 };
	int i;

	for (i = 0; i < 3; i++) {
		u64 entry = READ_ONCE(mc_similar[i][hash[i] & 2047]);

		if ((u32)(entry >> 32) == hash[i])
			token[i] = (u32)entry;
	}
	if (token[1] && token[1] == token[2])
		return token[1];
	if (token[0])
		return token[0];
	return token[1] ?: token[2];
}

/* Single-hop dictionary coding, only on background reclaim. Never keep
 * mapped zsmalloc pointers across codec calls or hold a lock during decode. */
static void mc_dictionary(struct memcomp_slot *slot, struct mc_ctx *ctx,
			  const void *snapshot, unsigned long token)
{
	struct memcomp_slot *base;
	void *src;
	int n;

	if (!token || atomic_cmpxchg(&mc_dict_busy, 0, 1))
		return;
	base = memcomp_slot_get(token);
	if (!base || base->base)
		goto out;
	spin_lock(&base->payload_lock);
	if (!base->handle || base->cold_len) {
		spin_unlock(&base->payload_lock);
		goto out;
	}
	src = zs_map_object(memcomp_pool, base->handle, ZS_MM_RO);
	memcpy(mc_encoded, src, base->bytes);
	zs_unmap_object(memcomp_pool, base->handle);
	spin_unlock(&base->payload_lock);
	if (lz4kd_decode(mc_encoded, mc_pair, base->bytes, PAGE_SIZE) != PAGE_SIZE)
		goto out;
	memcpy(mc_pair + PAGE_SIZE, snapshot, PAGE_SIZE);
	n = lz4kd_encode_delta(mc_state, mc_pair, mc_pair + PAGE_SIZE,
				mc_encoded, PAGE_SIZE, 2 * PAGE_SIZE, 0);
	if (n <= 0 || n + 128 >= slot->bytes)
		goto out;
	/* Validate before publishing a dependent page. */
	memset(mc_pair + PAGE_SIZE, 0, PAGE_SIZE);
	if (lz4kd_decode_delta(mc_encoded, mc_pair, mc_pair + PAGE_SIZE,
				n, PAGE_SIZE) != PAGE_SIZE ||
	    memcmp(snapshot, mc_pair + PAGE_SIZE, PAGE_SIZE))
		goto out;
	spin_lock(&base->payload_lock);
	if (base->cold_len || !base->handle) {
		spin_unlock(&base->payload_lock);
		goto out;
	}
	base->shared = true;
	spin_unlock(&base->payload_lock);
	memcpy(ctx->buf, mc_encoded, n);
	slot->dictionary = true;
	slot->bytes = n;
	slot->base = base;
	base = NULL;
out:
	memcomp_slot_put(base);
	atomic_set_release(&mc_dict_busy, 0);
}
#endif

static int memcomp_store_snapshot(struct page *page, void *snapshot, bool bg)
{
	struct mc_ctx *ctx = mc_claim(bg);
	struct memcomp_slot *slot;
	unsigned int len = mc_capacity, key;
#ifdef MC_LZ4KDS
	u32 samples[3];
	bool sampled = false;
	int i;
#endif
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
#ifdef MC_LZ4KDS
	if (mc_sddc && bg && !slot->base && len >= 512 &&
	    !elish_fast_frame_active()) {
		for (i = 0; i < 3; i++)
			samples[i] = jhash((const u8 *)snapshot +
					   i * ((PAGE_SIZE - 64) / 2), 64, 0);
		sampled = true;
		mc_dictionary(slot, ctx, snapshot, mc_rank(samples));
	}
#endif
	/* Do not spend nearly a page on low-gain payloads under pressure.
	 * Exact and delta shares have already reduced bytes at this point. */
	if (slot->bytes > 3 * PAGE_SIZE / 4 &&
	    zs_get_total_pages(memcomp_pool) >= totalram_pages / 4) {
		atomic64_inc(&mc_poor_gain);
		ret = -E2BIG;
		goto fail;
	}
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
#ifdef MC_LZ4KDS
	if (sampled && slot->dictionary) {
		u64 first = READ_ONCE(mc_similar[0][samples[0] & 2047]);

		if (first != (((u64)samples[0] << 32) | slot->base->token))
			atomic64_inc(&mc_rank_hits);
		atomic64_inc(&mc_dict_hits);
		atomic64_add(len - slot->bytes, &mc_dict_saved);
	} else if (sampled && !slot->base) {
		for (i = 0; i < 3; i++)
			WRITE_ONCE(mc_similar[i][samples[i] & 2047],
				   ((u64)samples[i] << 32) | (u32)id);
	}
#endif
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
		if (!slot->dictionary && mc_extra_buf && mutex_trylock(&mc_extra_lock)) {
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
#ifdef MC_LZ4KDS
	if (!ret && slot->dictionary) {
		if (lz4kd_decode(buf, mc_restore, slot->base->bytes, PAGE_SIZE) != PAGE_SIZE)
			ret = -EIO;
		else
			ret = mc_read_piece(slot, buf);
		if (!ret && lz4kd_decode_delta(buf, mc_restore, mc_restore + PAGE_SIZE,
					       slot->bytes, PAGE_SIZE) != PAGE_SIZE)
			ret = -EIO;
		if (!ret)
			memcpy(page_address(page), mc_restore + PAGE_SIZE, PAGE_SIZE);
		mutex_unlock(lock);
		return ret;
	}
#endif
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
	static unsigned long reset_at, day_reset;
	static unsigned int issued;
	unsigned int limit = READ_ONCE(mc_wb_per_hour);
	unsigned int daily = READ_ONCE(mc_wb_per_day);
	struct memcomp_slot *batch[32], *slot;
	struct file *file;
	struct page *p;
	unsigned int n = 0, walked = 0, used = 0, i;

	if (mc_zread)
		mc_cold_batch();
	/* The single work item owns both windows. A zero budget disables IO. */
	if (!day_reset || time_after_eq(jiffies, day_reset)) {
		day_reset = jiffies + 86400UL * HZ;
		WRITE_ONCE(mc_wb_today, 0);
	}
	if (!READ_ONCE(mc_writeback) || !limit || mc_wb_today >= daily ||
	    get_nr_swap_pages() < 32 || elish_fast_frame_active())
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
	WRITE_ONCE(mc_wb_today, mc_wb_today + 1);
	set_page_dirty(p);
	unlock_page(p);
	put_page(p);
	fput(file);
out:
	for (i = 0; i < n; i++)
		memcomp_slot_put(batch[i]);
}

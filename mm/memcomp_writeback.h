// SPDX-License-Identifier: GPL-2.0
/* The single reclaim work item owns selection, allocation and publication.
 * References pin tokens across I/O. Revalidate age and payload on commit. */
static bool mc_cold_eligible(struct memcomp_slot *s, unsigned long now)
{
	return s->handle && time_after_eq(now, READ_ONCE(s->born) + 30 * HZ);
}

static struct mc_extent *mc_extent_new(void)
{
	struct mc_extent *e;
	unsigned long block;

	if (mc_disk.sequence == U64_MAX)
		return NULL;
	e = kmalloc(sizeof(*e), GFP_NOWAIT);
	if (!e)
		return NULL;
	block = find_next_zero_bit(mc_disk.map, MC_DISK_PAGES, mc_disk.cursor);
	if (block == MC_DISK_PAGES)
		block = find_first_zero_bit(mc_disk.map, MC_DISK_PAGES);
	if (block == MC_DISK_PAGES || test_and_set_bit_lock(block, mc_disk.map)) {
		kfree(e);
		return NULL;
	}
	atomic_set(&e->refs, 1);
	e->block = block;
	e->sequence = ++mc_disk.sequence;
	mc_disk.cursor = (block + 1) % MC_DISK_PAGES;
	atomic_inc(&mc_disk.live);
	return e;
}

struct mc_target {
	struct memcomp_slot *slot;
	unsigned long handle;
	u32 offset, len;
};

/* Do not evict a newly touched page or pin an incomplete dictionary. */
static unsigned int mc_collect(struct mc_target *batch, unsigned int cap,
			       unsigned int *total)
{
	static int cursor;
	struct memcomp_slot *s;
	unsigned int walked = 0, n = 0, used = 0;

	while (walked++ < 256 && n < cap && MC_DISK_DATA - used >= 32) {
		unsigned int len;
		void *src;

		spin_lock(&memcomp_idr_lock);
		s = idr_get_next(&memcomp_idr, &cursor);
		if (!s) {
			cursor = 0;
			spin_unlock(&memcomp_idr_lock);
			break;
		}
		cursor++;
		if (!atomic_inc_not_zero(&s->refs)) {
			spin_unlock(&memcomp_idr_lock);
			continue;
		}
		spin_unlock(&memcomp_idr_lock);
		spin_lock(&s->payload_lock);
		len = s->cold_len ?: s->bytes;
		if (!len || len > MC_DISK_DATA - used || !mc_cold_eligible(s, jiffies)) {
			spin_unlock(&s->payload_lock);
			memcomp_slot_put(s);
			continue;
		}
		batch[n++] = (struct mc_target){ s, s->handle, used, len };
		src = zs_map_object(memcomp_pool, s->handle, ZS_MM_RO);
		memcpy(mc_disk.writer.buf + used, src, len);
		zs_unmap_object(memcomp_pool, s->handle);
		spin_unlock(&s->payload_lock);
		used += len;
	}
	*total = used;
	return n;
}

static void mc_commit_target(struct mc_target *t, struct mc_extent *e)
{
	struct memcomp_slot *s = t->slot;

	spin_lock(&s->payload_lock);
	if (s->handle != t->handle || !mc_cold_eligible(s, jiffies) ||
	    (s->cold_len ?: s->bytes) != t->len || atomic_read(&s->refs) == 1) {
		spin_unlock(&s->payload_lock);
		atomic64_inc(&mc_disk.stale);
		return;
	}
	atomic_inc(&e->refs);
	s->extent = e;
	s->index = t->offset;
	s->handle = 0;
	spin_unlock(&s->payload_lock);
	zs_free(memcomp_pool, t->handle);
	atomic64_sub(t->len, &mc_bytes);
	atomic64_inc(&mc_wb);
}

static void mc_write_batch(struct work_struct *work)
{
	static unsigned long reset_at, day_reset, retry;
	static unsigned int issued, failures;
	unsigned int limit = READ_ONCE(mc_wb_per_hour);
	unsigned int daily = READ_ONCE(mc_wb_per_day);
	struct mc_target batch[24];
	struct mc_extent *e;
	struct file *file;
	unsigned int n, used, i, saved;
	int ret;

	if (mc_zread)
		mc_cold_batch();
	if (!day_reset || time_after_eq(jiffies, day_reset)) {
		day_reset = jiffies + 86400UL * HZ;
		WRITE_ONCE(mc_wb_today, 0);
	}
	file = smp_load_acquire(&mc_disk.file);
	if (!file || !READ_ONCE(mc_writeback) || !limit || mc_wb_today >= daily ||
	    elish_fast_frame_active() || (retry && time_before(jiffies, retry)))
		return;
	if (!reset_at || time_after_eq(jiffies, reset_at)) {
		reset_at = jiffies + 3600 * HZ;
		issued = 0;
	}
	if (issued >= limit)
		return;
	n = mc_collect(batch, ARRAY_SIZE(batch), &used);
	if (!n || used < MC_DISK_DATA * 3 / 4) {
		atomic64_inc(&mc_disk.empty);
		retry = jiffies + 4 * HZ;
		goto out;
	}
	if (elish_fast_frame_active() || !READ_ONCE(mc_writeback))
		goto out;
	e = mc_extent_new();
	if (!e) {
		retry = jiffies + 8 * HZ;
		goto out;
	}
	memset(mc_disk.writer.buf + used, 0, MC_DISK_DATA - used);
	issued++;
	WRITE_ONCE(mc_wb_today, mc_wb_today + 1);
	saved = memalloc_noio_save();
	ret = mc_disk_io(file, &mc_disk.writer, e, true);
	/* Authenticate the written record before releasing any RAM. */
	if (!ret)
		ret = mc_disk_io(file, &mc_disk.writer, e, false);
	memalloc_noio_restore(saved);
	if (!ret) {
		atomic64_inc(&mc_disk.writes);
		failures = 0;
		retry = 0;
		for (i = 0; i < n; i++)
			mc_commit_target(&batch[i], e);
	} else {
		atomic64_inc(&mc_disk.errors);
		failures = min(failures + 1, 8U);
		retry = jiffies + (HZ << failures);
	}
	mc_extent_put(e);
out:
	for (i = 0; i < n; i++)
		memcomp_slot_put(batch[i].slot);
}

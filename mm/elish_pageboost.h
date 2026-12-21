/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/elish_v7.h>
#include <linux/moduleparam.h>
#include <linux/hash.h>
#include <linux/elish_frame.h>

static bool pageboost = true;
module_param(pageboost, bool, 0600);
struct pb_entry {
	dev_t dev;
	unsigned long ino;
	u32 generation, uid;
	u64 epoch;
	pgoff_t first, next;
	bool valid;
};
static struct pb_entry pb_table[512];
static DEFINE_SPINLOCK(pb_lock);

/* Learn the first discontiguous miss per inode at process start. Only
 * replay through an already opened file. Never retain files or paths. */
static void elish_record_miss(struct file *file, pgoff_t index)
{
	struct inode *inode = file_inode(file);
	u64 epoch = current->group_leader->start_time;
	u32 uid = __kuid_val(current_uid());
	struct pb_entry *e;
	pgoff_t next = 0;
	bool replay = false;

	if (!READ_ONCE(pageboost) || !file->f_ra.ra_pages ||
	    !S_ISREG(inode->i_mode) || !(file->f_mode & FMODE_READ) ||
	    (file->f_mode & FMODE_RANDOM) ||
	    ktime_get_ns() - epoch > 8ULL * NSEC_PER_SEC ||
	    !elish_foreground())
		return;
	e = &pb_table[hash_long(inode->i_ino ^ uid, 9)];
	if (!spin_trylock(&pb_lock))
		return;
	if (e->ino != inode->i_ino || e->uid != uid ||
	    e->dev != inode->i_sb->s_dev || e->generation != inode->i_generation) {
		*e = (struct pb_entry){ .ino = inode->i_ino, .uid = uid,
			.dev = inode->i_sb->s_dev, .generation = inode->i_generation,
			.first = index, .epoch = epoch };
	} else if (e->epoch != epoch) {
		replay = e->valid && e->first == index;
		next = e->next;
		e->epoch = epoch;
		e->first = index;
		e->valid = false;
	} else if (!e->valid && (index > e->first + 32 || e->first > index + 32)) {
		e->next = index;
		e->valid = true;
	}
	spin_unlock(&pb_lock);
	if (replay && !elish_fast_frame_active() && next > index && next - index >= file->f_ra.ra_pages &&
	    next < DIV_ROUND_UP(i_size_read(inode), PAGE_SIZE) &&
	    global_zone_page_state(NR_FREE_PAGES) > totalram_pages / 16)
		force_page_cache_readahead(file->f_mapping, file, next,
					    min_t(unsigned long, 8, file->f_ra.ra_pages));
}

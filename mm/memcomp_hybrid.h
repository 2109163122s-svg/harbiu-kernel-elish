// SPDX-License-Identifier: GPL-2.0
/* Memcomp's private encrypted cold tier. A registered file is unlinked,
 * exclusively owned and deliberately never exported as a swap device. */
#include <crypto/aead.h>
#include <linux/random.h>
#include <linux/scatterlist.h>
#include <linux/magic.h>
#include <linux/sched/mm.h>
#include <linux/capability.h>
#include <linux/file.h>
#include <linux/cred.h>
#include <linux/bitmap.h>
#include <linux/mmzone.h>

#define MC_DISK_PAGES (1U << (30 - PAGE_SHIFT))
#define MC_DISK_DATA (PAGE_SIZE - 16)
struct mc_extent {
	atomic_t refs;
	u32 block;
	u64 sequence;
};
struct mc_lane {
	struct aead_request *req;
	u8 *buf;
};
static struct {
	struct file *file;
	struct crypto_aead *tfm;
	struct mc_lane reader, writer;
	unsigned long *map;
	u64 sequence;
	u32 cursor;
	atomic_t live;
	atomic64_t reads, errors, writes, restored, stale, empty;
} mc_disk;
static DEFINE_MUTEX(mc_bind_lock);
static DEFINE_MUTEX(mc_disk_read_lock);
static u64 mc_cached_sequence;

/* The key is ephemeral. A block may be recycled only after the final
 * slot drops its reference. The sequence never repeats under a key. */
static int mc_cipher(struct mc_lane *lane, const struct mc_extent *e, bool enc)
{
	DECLARE_CRYPTO_WAIT(wait);
	struct scatterlist sg;
	u8 iv[12];
	int ret;

	memcpy(iv, &e->block, 4);
	memcpy(iv + 4, &e->sequence, 8);
	sg_init_one(&sg, lane->buf, PAGE_SIZE);
	aead_request_set_callback(lane->req, CRYPTO_TFM_REQ_MAY_BACKLOG,
				  crypto_req_done, &wait);
	aead_request_set_ad(lane->req, 0);
	aead_request_set_crypt(lane->req, &sg, &sg,
			       enc ? MC_DISK_DATA : PAGE_SIZE, iv);
	ret = enc ? crypto_aead_encrypt(lane->req) : crypto_aead_decrypt(lane->req);
	return crypto_wait_req(ret, &wait);
}

static int mc_disk_io(struct file *file, struct mc_lane *lane,
		      const struct mc_extent *e, bool write)
{
	loff_t pos = (loff_t)e->block << PAGE_SHIFT;
	const struct cred *saved;
	ssize_t n;
	int ret;

	if (write) {
		ret = mc_cipher(lane, e, true);
		if (ret)
			return ret;
	}
	/* Faults originate in unrelated tasks. Only use the opener's credentials
	 * for this already-pinned private inode, never for pathname lookup. */
	saved = override_creds(file->f_cred);
	if (write)
		n = kernel_write(file, lane->buf, PAGE_SIZE, &pos);
	else
		n = kernel_read(file, lane->buf, PAGE_SIZE, &pos);
	revert_creds(saved);
	if (n != PAGE_SIZE)
		return n < 0 ? n : -EIO;
	return write ? 0 : mc_cipher(lane, e, false);
}

static void mc_lane_free(struct mc_lane *lane)
{
	if (lane->req)
		aead_request_free(lane->req);
	kfree(lane->buf);
	lane->req = NULL;
	lane->buf = NULL;
}

static bool mc_lane_init(struct mc_lane *lane)
{
	lane->req = aead_request_alloc(mc_disk.tfm, GFP_KERNEL);
	lane->buf = kmalloc(PAGE_SIZE, GFP_KERNEL);
	return lane->req && lane->buf;
}

static int mc_probe_disk(struct file *file)
{
	struct mc_extent e = { };
	struct mc_lane *w = &mc_disk.writer, *r = &mc_disk.reader;
	int i, ret;
	static const u32 positions[] = { 0, MC_DISK_PAGES / 2, MC_DISK_PAGES - 1 };

	for (i = 0; i < ARRAY_SIZE(positions); i++) {
		e.block = positions[i];
		e.sequence = ++mc_disk.sequence;
		memset(w->buf, 0x35 + i, MC_DISK_DATA);
		ret = mc_disk_io(file, w, &e, true);
		if (ret)
			return ret;
		ret = mc_disk_io(file, r, &e, false);
		if (ret)
			return ret;
		if (memchr_inv(r->buf, 0x35 + i, MC_DISK_DATA))
			return -EIO;
	}
	/* The last write buffer is still ciphertext, including its tag. */
	w->buf[PAGE_SIZE - 1] ^= 1;
	if (mc_cipher(w, &e, false) != -EBADMSG)
		return -EIO;
	return vfs_fsync(file, 0);
}

static int mc_bind_disk(const char *val, const struct kernel_param *kp)
{
	struct file *file;
	struct inode *inode;
	u8 key[32];
	unsigned int fd;
	int ret;

	if (!capable(CAP_SYS_ADMIN) || !smp_load_acquire(&memcomp_ready))
		return -EPERM;
	if (kstrtouint(val, 10, &fd))
		return -EINVAL;
	file = fget(fd);
	if (!file)
		return -EBADF;
	inode = file_inode(file);
	ret = -EINVAL;
	if (!S_ISREG(inode->i_mode) || inode->i_nlink || (inode->i_mode & 077) ||
	    !uid_eq(inode->i_uid, GLOBAL_ROOT_UID) ||
	    !uid_eq(file->f_cred->fsuid, GLOBAL_ROOT_UID) ||
	    inode->i_sb->s_magic != F2FS_SUPER_MAGIC ||
	    i_size_read(inode) != (1LL << 30) || inode->i_blocks < (1UL << 21) ||
	    !(file->f_flags & O_DIRECT) || (file->f_flags & O_APPEND) ||
	    (file->f_flags & O_ACCMODE) != O_RDWR || !file->f_mapping->a_ops->direct_IO)
		goto put;
	mutex_lock(&mc_bind_lock);
	ret = -EBUSY;
	if (mc_disk.file)
		goto unlock;
	mc_disk.tfm = crypto_alloc_aead("gcm(aes)", 0, 0);
	if (IS_ERR(mc_disk.tfm)) {
		ret = PTR_ERR(mc_disk.tfm);
		goto unlock;
	}
	ret = -EINVAL;
	if (crypto_aead_ivsize(mc_disk.tfm) != 12)
		goto free;
	ret = get_random_bytes_wait(key, sizeof(key));
	if (!ret)
		ret = crypto_aead_setkey(mc_disk.tfm, key, sizeof(key));
	memzero_explicit(key, sizeof(key));
	if (ret)
		goto free;
	ret = crypto_aead_setauthsize(mc_disk.tfm, 16);
	if (ret)
		goto free;
	ret = -ENOMEM;
	mc_disk.map = bitmap_zalloc(MC_DISK_PAGES, GFP_KERNEL);
	if (!mc_disk.map || !mc_lane_init(&mc_disk.writer) ||
	    !mc_lane_init(&mc_disk.reader))
		goto free;
	ret = mc_probe_disk(file);
	if (ret)
		goto free;
	smp_store_release(&mc_disk.file, file);
	mutex_unlock(&mc_bind_lock);
	return 0;
free:
	mc_lane_free(&mc_disk.reader);
	mc_lane_free(&mc_disk.writer);
	bitmap_free(mc_disk.map);
	crypto_free_aead(mc_disk.tfm);
unlock:
	mutex_unlock(&mc_bind_lock);
put:
	fput(file);
	return ret;
}
static const struct kernel_param_ops mc_disk_ops = { .set = mc_bind_disk };
module_param_cb(memcomp_backing_fd, &mc_disk_ops, NULL, 0200);

static void mc_extent_put(struct mc_extent *e)
{
	if (!e || !atomic_dec_and_test(&e->refs))
		return;
	clear_bit_unlock(e->block, mc_disk.map);
	atomic_dec(&mc_disk.live);
	kfree(e);
}

/* Called with a slot reference, never a payload spinlock. */
static int mc_disk_read(struct memcomp_slot *slot, u8 *dst)
{
	struct mc_extent *e = slot->extent;
	unsigned int len = slot->cold_len ?: slot->bytes;
	unsigned int saved;
	int ret;

	if (!e || len > MC_DISK_DATA || slot->index > MC_DISK_DATA - len)
		return -EIO;
	mutex_lock(&mc_disk_read_lock);
	if (mc_cached_sequence == e->sequence) {
		atomic64_inc(&mc_disk.restored);
		ret = 0;
	} else {
		mc_cached_sequence = 0;
		saved = memalloc_noio_save();
		ret = mc_disk_io(mc_disk.file, &mc_disk.reader, e, false);
		memalloc_noio_restore(saved);
		if (!ret)
			mc_cached_sequence = e->sequence;
	}
	if (!ret) {
		memcpy(dst, mc_disk.reader.buf + slot->index, len);
		atomic64_inc(&mc_disk.reads);
	} else {
		atomic64_inc(&mc_disk.errors);
	}
	mutex_unlock(&mc_disk_read_lock);
	return ret;
}

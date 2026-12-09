// SPDX-License-Identifier: GPL-2.0
/*
 * toepages -- a tmpfs file's own pages, for a DMA master to fill.
 *
 * The VC707 ROM-Linux offload engine (synthgui, vc707_romlinux_toe) writes TCP
 * payload straight into DDR memory, a list of 4 KB pages at a time.  Given
 * pages of the receiving program, the data then has to be copied into the
 * file, and on a 100 MHz soft core that copy is the whole cost of a download.
 * This driver gives the engine the file's pages instead, so that what it
 * writes is the file.  The interface is in include/uapi/linux/toepages.h.
 *
 * Three things here are what user space cannot do for itself:
 *
 *  - the pages are added to the file without being cleared first (as write()
 *    does for a page it is about to fill), which would cost a pass over
 *    memory as well;
 *  - they are added many at a time (shmem_add_new_folios(), which
 *    toepages_shmem.c adds to mm/shmem.c).  One at a time, tmpfs takes some
 *    90 microseconds a page on the 100 MHz VexRiscv, 2.4 s for 100 MB, however
 *    the page is asked for (write(), fallocate()); together, a small part of
 *    that;
 *  - they are held by reference, so they cannot move while the engine has
 *    their addresses.
 *
 * The engine is not a device Linux knows: the program drives it with packets
 * on the Ethernet interface, and tells this driver when the pages are full.
 * A page that the program reports as written and the engine did not write
 * shows whatever the page held before, which is why the device wants
 * CAP_SYS_RAWIO.
 *
 * Caches.  The SoC has a cache between the CPU and memory (LiteX's L2,
 * direct mapped, write back) that the engine's writes go round.  Before the
 * engine writes a page, no line of it may be waiting in that cache to be
 * written back later, and before the CPU reads the page, no line of it may be
 * in the cache at all.  Reading a contiguous block of other memory as large
 * as the cache does both, for every page at once, and TOEPAGES_GET does that
 * after it has collected the pages.  From then until TOEPAGES_DONE nothing
 * touches them.  toepages.scrub_kb= on the kernel command line is the block's
 * size (default 128; 0 for a machine with no such cache).
 */
#include <linux/capability.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <uapi/linux/toepages.h>

struct toepages {
	struct mutex lock;
	struct file *file;              /* whose pages are held, or NULL */
	pgoff_t first;
	unsigned int count;
	struct folio **folio;
};

static unsigned int scrub_kb = 128;
module_param(scrub_kb, uint, 0444);
MODULE_PARM_DESC(scrub_kb, "size of the cache between the CPU and memory, KB");

static const u8 *scrub_mem;

static void toepages_scrub(void)
{
	const unsigned long n = (unsigned long)scrub_kb << 10;
	unsigned long i;
	unsigned int pass;
	u8 sink = 0;

	if (!scrub_mem)
		return;
	for (pass = 0; pass < 2; pass++)
		for (i = 0; i < n; i += 32)
			sink += READ_ONCE(scrub_mem[i]);
	(void)sink;
}

static int toepages_folio(struct inode *inode, pgoff_t index, struct folio **foliop)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
	return shmem_get_folio(inode, index, 0, foliop, SGP_WRITE);
#else
	return shmem_get_folio(inode, index, foliop, SGP_WRITE);
#endif
}

/* End the hold: the first @bytes bytes of the range are data. */
static void toepages_end(struct toepages *tp, u64 bytes)
{
	struct inode *inode = file_inode(tp->file);
	const loff_t start = (loff_t)tp->first << PAGE_SHIFT;
	const loff_t range = (loff_t)tp->count << PAGE_SHIFT;
	const loff_t kept = round_up(bytes, PAGE_SIZE);
	unsigned int i;

	inode_lock(inode);
	for (i = 0; i < tp->count; i++) {
		struct folio *folio = tp->folio[i];
		const u64 at = (u64)i << PAGE_SHIFT;

		if (at < bytes) {
			if (bytes - at < PAGE_SIZE)
				folio_zero_segment(folio, bytes - at, PAGE_SIZE);
			folio_mark_uptodate(folio);
			folio_mark_dirty(folio);
		}
		folio_put(folio);
	}
	if (bytes) {
		if (start + (loff_t)bytes > i_size_read(inode))
			i_size_write(inode, start + bytes);
		inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
	}
	if (kept < range)
		shmem_truncate_range(inode, start + kept, start + range - 1);
	inode_unlock(inode);

	kvfree(tp->folio);
	tp->folio = NULL;
	fput(tp->file);
	tp->file = NULL;
}

static long toepages_get(struct toepages *tp, const struct toepages_get *arg)
{
	struct file *file;
	struct inode *inode;
	u32 *pfn = NULL;
	unsigned int i, got = 0;
	long err;

	if (tp->file)
		return -EBUSY;
	if (!arg->count || arg->count > TOEPAGES_MAX || (arg->offset & ~PAGE_MASK))
		return -EINVAL;
	file = fget(arg->fd);
	if (!file)
		return -EBADF;
	inode = file_inode(file);
	err = -EBADF;
	if (!(file->f_mode & FMODE_WRITE))
		goto out_file;
	err = -EOPNOTSUPP;                  /* not a tmpfs file */
	if (!S_ISREG(inode->i_mode) || !shmem_mapping(file->f_mapping))
		goto out_file;
	err = -EFBIG;
	if (arg->offset + ((u64)arg->count << PAGE_SHIFT) > inode->i_sb->s_maxbytes)
		goto out_file;
	err = -ENOMEM;
	tp->folio = kvcalloc(arg->count, sizeof(*tp->folio), GFP_KERNEL);
	pfn = kvmalloc_array(arg->count, sizeof(*pfn), GFP_KERNEL);
	if (!tp->folio || !pfn)
		goto out_mem;

	inode_lock(inode);
	err = 0;
	while (got < arg->count && !err) {
		const pgoff_t index = (arg->offset >> PAGE_SHIFT) + got;
		const pgoff_t last = (arg->offset >> PAGE_SHIFT) + arg->count - 1;
		unsigned long present = index;
		struct folio *folio;

		/* the pages up to the next one the file already has, together */
		if (!xa_find(&file->f_mapping->i_pages, &present, last, XA_PRESENT))
			present = last + 1;
		if (present > index) {
			err = shmem_add_new_folios(inode, index, present - index, tp->folio + got);
			if (!err) {
				got += present - index;
				continue;
			}
			if (err != -EEXIST)
				break;
		}
		err = toepages_folio(inode, index, &folio);
		if (err)
			break;
		folio_unlock(folio);
		tp->folio[got++] = folio;
		if (folio_test_large(folio))    /* its pages cannot become valid one by one */
			err = -EOPNOTSUPP;
	}
	inode_unlock(inode);
	for (i = 0; i < got; i++)
		pfn[i] = folio_pfn(tp->folio[i]);
	if (!err && copy_to_user(u64_to_user_ptr(arg->pfns), pfn, arg->count * sizeof(*pfn)))
		err = -EFAULT;

	tp->file = file;
	tp->first = arg->offset >> PAGE_SHIFT;
	tp->count = got;
	kvfree(pfn);
	if (err) {
		toepages_end(tp, 0);
		return err;
	}
	toepages_scrub();
	return 0;

out_mem:
	kvfree(tp->folio);
	tp->folio = NULL;
	kvfree(pfn);
out_file:
	fput(file);
	return err;
}

static long toepages_ioctl(struct file *filp, unsigned int cmd, unsigned long param)
{
	struct toepages *tp = filp->private_data;
	struct toepages_get get;
	u64 bytes;
	long err = 0;

	switch (cmd) {
	case TOEPAGES_GET:
		if (copy_from_user(&get, (void __user *)param, sizeof(get)))
			return -EFAULT;
		mutex_lock(&tp->lock);
		err = toepages_get(tp, &get);
		mutex_unlock(&tp->lock);
		return err;
	case TOEPAGES_DONE:
		if (copy_from_user(&bytes, (void __user *)param, sizeof(bytes)))
			return -EFAULT;
		mutex_lock(&tp->lock);
		if (!tp->file)
			err = -EINVAL;
		else if (bytes > (u64)tp->count << PAGE_SHIFT)
			err = -EINVAL;
		else
			toepages_end(tp, bytes);
		mutex_unlock(&tp->lock);
		return err;
	case TOEPAGES_SCRUB:
		toepages_scrub();
		return 0;
	}
	return -ENOTTY;
}

static int toepages_open(struct inode *inode, struct file *filp)
{
	struct toepages *tp;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	tp = kzalloc(sizeof(*tp), GFP_KERNEL);
	if (!tp)
		return -ENOMEM;
	mutex_init(&tp->lock);
	filp->private_data = tp;
	return 0;
}

static int toepages_release(struct inode *inode, struct file *filp)
{
	struct toepages *tp = filp->private_data;

	if (tp->file)
		toepages_end(tp, 0);
	kfree(tp);
	return 0;
}

static const struct file_operations toepages_fops = {
	.owner          = THIS_MODULE,
	.open           = toepages_open,
	.release        = toepages_release,
	.unlocked_ioctl = toepages_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
	.llseek         = noop_llseek,
};

static struct miscdevice toepages_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "toepages",
	.fops  = &toepages_fops,
	.mode  = 0600,
};

static int __init toepages_init(void)
{
	if (scrub_kb) {
		/* one block, so that it covers every line of a direct-mapped cache */
		scrub_mem = (const u8 *)__get_free_pages(GFP_KERNEL | __GFP_ZERO, get_order((unsigned long)scrub_kb << 10));
		if (!scrub_mem)
			return -ENOMEM;
	}
	return misc_register(&toepages_dev);
}
device_initcall(toepages_init);

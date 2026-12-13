// SPDX-License-Identifier: GPL-2.0-only
/*
 * The foreign kernel's framebuffer for Linux user processes (fki.h): /dev/xnu-fb.
 *
 * The foreign kernel says where its framebuffer is (fki_fb_export: physical memory outside Linux's, in the region of
 * fki_contig_alloc) and a process maps it read-only and shared, cacheable like the foreign kernel's own mapping, so a
 * viewer reads the pixels where they are drawn: no copy, no file. read() gives the geometry and sequence numbers
 * (struct fki_fb_info; older readers that ask for the first 32 bytes still get them); poll() sleeps until a new frame
 * (fki_fb_notify) or cursor (fki_fb_set_cursor) arrives; ioctl(FKI_FB_GET_CURSOR) copies out the current cursor image.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/irqflags.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define FKI_FB_GET_CURSOR _IOWR('F', 1, struct fki_fb_cursor_req)

struct fb_client {
	u64 seen_seq;
	u64 seen_cursor_seq;
	u64 seen_pos_seq;
	u64 seen_gen;
	u64 mapped_gen;
	bool tracks_pos;
};

struct fb_cursor_store {
	u32 width, height;
	s32 hot_x, hot_y;
	s32 pos_x, pos_y;
	u32 visible;
	u64 seq;
	u64 pos_seq;
	u8 pixels[FKI_FB_CURSOR_MAX * FKI_FB_CURSOR_MAX * 4];
};

static DEFINE_MUTEX(fb_lock);
static struct fki_fb_info fb_info;	/* size 0: nothing exported */
static unsigned long fb_pa;
static atomic64_t fb_seq;
static atomic64_t fb_gen;
static atomic_t fb_live;
static DECLARE_WAIT_QUEUE_HEAD(fb_wait);

static DEFINE_SPINLOCK(fb_cur_lock);
static struct fb_cursor_store fb_cur;

static void fb_wake_body(void *p)
{
	(void)p;
	wake_up_interruptible(&fb_wait);
}

static void fb_wake(void)
{
	if (!wq_has_sleeper(&fb_wait))
		return;
	if (irqs_disabled())
		fki_linux_runs_ext(fb_wake_body, NULL);
	else
		fb_wake_body(NULL);
}

void fki_fb_export(unsigned long pa, unsigned long size, unsigned int width, unsigned int height, unsigned int stride)
{
	mutex_lock(&fb_lock);
	fb_pa = pa;
	fb_info = (struct fki_fb_info){ .magic = FKI_FB_MAGIC, .width = width, .height = height, .stride = stride,
					.format = FKI_FB_BGRA8888, .size = PAGE_ALIGN(size) };
	atomic64_set(&fb_seq, 0);	/* stays 0 until the guest actually calls fki_fb_notify() */
	atomic64_inc(&fb_gen);
	atomic_set(&fb_live, 1);
	mutex_unlock(&fb_lock);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_export);

void fki_fb_unexport(void)
{
	mutex_lock(&fb_lock);
	fb_info.size = 0;
	fb_pa = 0;
	atomic64_inc(&fb_gen);
	atomic_set(&fb_live, 0);
	mutex_unlock(&fb_lock);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_unexport);

void fki_fb_notify(void)
{
	atomic64_inc(&fb_seq);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_notify);

void fki_fb_set_cursor(unsigned int width, unsigned int height, int hot_x, int hot_y, int visible, const void *bgra)
{
	unsigned long flags;

	if (width > FKI_FB_CURSOR_MAX)
		width = FKI_FB_CURSOR_MAX;
	if (height > FKI_FB_CURSOR_MAX)
		height = FKI_FB_CURSOR_MAX;

	spin_lock_irqsave(&fb_cur_lock, flags);
	fb_cur.visible = (visible & 1) ? 1u : 0u;
	if (bgra && width && height) {
		fb_cur.width = width;
		fb_cur.height = height;
		fb_cur.hot_x = hot_x;
		fb_cur.hot_y = hot_y;
		memcpy(fb_cur.pixels, bgra, (size_t)width * (size_t)height * 4u);
		fb_cur.seq++;
	} else if (visible & 2) {
		/* Position-only update: hot_x/hot_y carry guest hotspot coordinates in framebuffer pixels. */
		fb_cur.pos_x = hot_x;
		fb_cur.pos_y = hot_y;
		fb_cur.pos_seq++;
	} else {
		fb_cur.seq++;
		fb_cur.pos_seq++;
	}
	spin_unlock_irqrestore(&fb_cur_lock, flags);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_set_cursor);

static int fb_open(struct inode *inode, struct file *f)
{
	struct fb_client *cli = kzalloc(sizeof(*cli), GFP_KERNEL);

	if (!cli)
		return -ENOMEM;
	f->private_data = cli;
	return 0;
}

static int fb_release(struct inode *inode, struct file *f)
{
	kfree(f->private_data);
	f->private_data = NULL;
	return 0;
}

static ssize_t fb_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	struct fb_client *cli = f->private_data;
	struct fki_fb_info info;
	unsigned long flags;
	u64 seq, cseq, pseq, gen;
	s32 cx, cy;
	u32 cvis;

	mutex_lock(&fb_lock);
	info = fb_info;
	gen = (u64)atomic64_read(&fb_gen);
	mutex_unlock(&fb_lock);
	seq = (u64)atomic64_read(&fb_seq);
	if (!info.size) {
		if (cli) {
			cli->seen_seq = seq;
			cli->seen_gen = gen;
			cli->mapped_gen = 0;
		}
		return -ENODEV;
	}
	spin_lock_irqsave(&fb_cur_lock, flags);
	cseq = fb_cur.seq;
	pseq = fb_cur.pos_seq;
	cx = fb_cur.pos_x;
	cy = fb_cur.pos_y;
	cvis = fb_cur.visible;
	spin_unlock_irqrestore(&fb_cur_lock, flags);
	info.seq = seq;
	info.cursor_seq = cseq;
	info.cursor_pos_seq = pseq;
	info.cursor_x = cx;
	info.cursor_y = cy;
	info.cursor_visible = cvis;
	info.cursor_pad = 0;

	if (*pos >= sizeof(info))
		return 0;
	len = min_t(size_t, len, sizeof(info) - *pos);
	if (copy_to_user(buf, (char *)&info + *pos, len))
		return -EFAULT;
	if (cli && *pos == 0) {
		cli->seen_gen = gen;
		if (len >= offsetof(struct fki_fb_info, seq) + sizeof(info.seq))
			cli->seen_seq = seq;
		if (len >= offsetof(struct fki_fb_info, cursor_seq) + sizeof(info.cursor_seq))
			cli->seen_cursor_seq = cseq;
		if (len >= offsetof(struct fki_fb_info, cursor_pos_seq) + sizeof(info.cursor_pos_seq)) {
			cli->seen_pos_seq = pseq;
			cli->tracks_pos = true;
		}
	}
	*pos += len;
	return len;
}

static __poll_t fb_poll(struct file *f, poll_table *pt)
{
	struct fb_client *cli = f->private_data;
	unsigned long flags;
	u64 seq, cseq, pseq, gen;

	poll_wait(f, &fb_wait, pt);
	gen = (u64)atomic64_read(&fb_gen);
	if (cli && cli->mapped_gen &&
	    (!atomic_read(&fb_live) || cli->mapped_gen != gen))
		return EPOLLHUP | EPOLLIN | EPOLLRDNORM;
	seq = (u64)atomic64_read(&fb_seq);
	spin_lock_irqsave(&fb_cur_lock, flags);
	cseq = fb_cur.seq;
	pseq = fb_cur.pos_seq;
	spin_unlock_irqrestore(&fb_cur_lock, flags);
	if (!cli || gen != cli->seen_gen || seq != cli->seen_seq ||
	    cseq != cli->seen_cursor_seq || (cli->tracks_pos && pseq != cli->seen_pos_seq))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long fb_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fb_client *cli = f->private_data;
	struct fki_fb_cursor_req req;
	struct fb_cursor_store *tmp;
	unsigned long flags;
	size_t bytes = 0;

	if (cmd != FKI_FB_GET_CURSOR)
		return -ENOTTY;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	tmp = kvmalloc(sizeof(*tmp), GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	spin_lock_irqsave(&fb_cur_lock, flags);
	*tmp = fb_cur;
	spin_unlock_irqrestore(&fb_cur_lock, flags);
	req.width = tmp->width;
	req.height = tmp->height;
	req.hot_x = tmp->hot_x;
	req.hot_y = tmp->hot_y;
	req.visible = tmp->visible;
	req.seq = tmp->seq;
	if (tmp->visible && tmp->width && tmp->height) {
		bytes = (size_t)tmp->width * (size_t)tmp->height * 4u;
		if (req.pixels_ptr && bytes <= req.max_bytes) {
			if (copy_to_user((void __user *)(uintptr_t)req.pixels_ptr, tmp->pixels, bytes)) {
				kvfree(tmp);
				return -EFAULT;
			}
		}
	}
	if (copy_to_user((void __user *)arg, &req, sizeof(req))) {
		kvfree(tmp);
		return -EFAULT;
	}
	if (cli)
		cli->seen_cursor_seq = tmp->seq;
	kvfree(tmp);
	return 0;
}

static int fb_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct fb_client *cli = f->private_data;
	unsigned long len = vma->vm_end - vma->vm_start, off = vma->vm_pgoff << PAGE_SHIFT;
	int err = -ENODEV;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	mutex_lock(&fb_lock);
	if (fb_info.size) {
		err = -EINVAL;
		if (off <= fb_info.size && len <= fb_info.size - off) {
			unsigned long n = len >> PAGE_SHIFT, i;
			struct page *pg0 = fki_foreign_page(fb_pa + off);

			if (pg0 && !is_zone_device_page(pg0)) {
				/*
				 * Refcounted normal-cacheable mapping so dynamically allocated guest DRAM
				 * (ZONE_MOVABLE / CMA / alloc_contig) cannot be recycled while mapped.
				 * Static carve-out (ZONE_DEVICE) falls through to remap_pfn_range().
				 */
				put_page(pg0);
				vm_flags_set(vma, VM_MIXEDMAP | VM_DONTEXPAND | VM_DONTDUMP);
				err = 0;
				for (i = 0; i < n; i++) {
					struct page *pg = fki_foreign_page(fb_pa + off + (i << PAGE_SHIFT));

					if (!pg) {
						err = -ENODEV;
						break;
					}
					err = vm_insert_page(vma, vma->vm_start + (i << PAGE_SHIFT), pg);
					put_page(pg);
					if (err)
						break;
				}
			} else {
				if (pg0)
					put_page(pg0);
				/* Normal cacheable mapping for static carve-out (ZONE_DEVICE) or untracked regions */
				err = remap_pfn_range(vma, vma->vm_start, (fb_pa + off) >> PAGE_SHIFT, len, vma->vm_page_prot);
			}
			if (!err && cli)
				cli->mapped_gen = (u64)atomic64_read(&fb_gen);
		}
	}
	mutex_unlock(&fb_lock);
	return err;
}

static const struct file_operations fb_fops = {
	.owner = THIS_MODULE,
	.open = fb_open,
	.release = fb_release,
	.read = fb_read,
	.poll = fb_poll,
	.unlocked_ioctl = fb_ioctl,
	.mmap = fb_mmap,
	.llseek = default_llseek,
};

static struct miscdevice fb_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-fb",
	.fops = &fb_fops,
	.mode = 0600,
};

int fki_fb_init(void)
{
	int err = misc_register(&fb_dev);

	if (err)
		fb_dev.this_device = NULL;
	return err;
}

void fki_fb_exit(void)
{
	if (fb_dev.this_device)
		misc_deregister(&fb_dev);
	fb_dev.this_device = NULL;
}

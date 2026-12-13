// SPDX-License-Identifier: GPL-2.0-only
/*
 * The foreign kernel's framebuffer for Linux user processes (fki.h): /dev/xnu-fb.
 *
 * Supports both:
 *  - Legacy contiguous boot framebuffer mapped at offset 0 (for boot console, xnu-vnc, fb2png.py).
 *  - Zero-copy IOSurface slots 0..FKI_FB_SLOTS-1 mapped at offset (slot + 1) * FKI_FB_SLOT_STRIDE: while a host
 *    program counts present_beat in XnuDisplay's control words (ioctl FKI_FB_BEAT), XnuDisplay names the pages of
 *    each surface WindowServer swaps there instead of copying it (FramebufferControl in XnuDisplay.cpp), and
 *    fki_fb_notify() maps a surface into a slot the first time it is named and flips active_slot after that.
 *
 * read() returns struct fki_fb_info (backward-compatible with 32/48/72/88-byte readers);
 * poll() wakes on new frames, cursor image/position changes, or slot/framebuffer invalidation (EPOLLHUP);
 * ioctl(FKI_FB_GET_CURSOR) copies out the current cursor BGRA bitmap.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/highmem.h>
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
#include <linux/vmalloc.h>
#include <linux/wait.h>

#define FKI_FB_GET_CURSOR _IOWR('F', 1, struct fki_fb_cursor_req)
#define FKI_FB_BEAT _IO('F', FKI_FB_BEAT_IOCTL)

/* The start of XnuDisplay's FramebufferControl (xnu.ko's struct fb_ctl); ranges[] at 128 */
struct fb_ctl {
	u32 magic, max_width, max_height, want_width, want_height, want_density, width, height;
	u32 present_beat;
	u32 frame_seq, frame_id, frame_width, frame_height, frame_row_bytes;	/* frame_id 0: the framebuffer */
	u64 frame_offset;
	u32 frame_ranges, frame_submits, frame_serial, reserved[13];
	struct fki_fb_extent ranges[];
};
#define FB_CTL_MAGIC 0x4d424658u	/* "XFBM" */
/* XnuDisplay keeps the last four surfaces it named (kPublished), least recently named out first: so do the slots */
#define FB_NAMED_SLOTS 4

struct fb_client {
	struct list_head node;	/* on fb_clients, under fb_lock */
	struct file *file;
	u64 seen_seq;
	u64 seen_cursor_seq;
	u64 seen_pos_seq;
	u64 seen_gen;
	u64 mapped_gen;
	u64 mapped_slot_gen[FKI_FB_SLOTS];
	bool tracks_pos;
	int legacy_vmas;	/* this file's offset-0 mappings (fb_legacy_vmas counts all) */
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

struct fb_slot {
	bool valid;
	u32 width, height, stride, base_offset;
	u64 size;
	u64 gen;
	unsigned long npages;
	struct page **pages;
};

static DEFINE_MUTEX(fb_lock);
static struct fki_fb_info fb_info;	/* size 0: nothing exported */
static unsigned long fb_pa;
static atomic64_t fb_seq;
static atomic64_t fb_gen;
static atomic64_t fb_slot_gen_seq;
static atomic_t fb_live;
static atomic_t fb_legacy_vmas;
static DECLARE_WAIT_QUEUE_HEAD(fb_wait);

static DEFINE_SPINLOCK(fb_cur_lock);
static struct fb_cursor_store fb_cur;

static DEFINE_SPINLOCK(fb_slot_lock);
static struct fb_slot fb_slots[FKI_FB_SLOTS];
static int fb_active_slot = -1;
/* under fb_slot_lock: the framebuffer's current mode, and which surface (XnuDisplay's frame ID) each slot holds */
static u32 fb_mode_width, fb_mode_height, fb_mode_stride;
static u32 fb_slot_id[FKI_FB_SLOTS];
static u64 fb_slot_used[FKI_FB_SLOTS], fb_used_clock;
/* XnuDisplay's control words, while the foreign kernel's memory is there (cleared under fb_lock) */
static struct fb_ctl *fb_ctl;
static unsigned long fb_ctl_size;
static unsigned long fb_beat_off_until;	/* jiffies: a surface could not be mapped, let XnuDisplay copy for a while */

/*
 * Open files of /dev/xnu-fb, under fb_lock. A mapping holds its file, so every live slot VMA is linked into the
 * f_mapping of a file on this list; all opens through one device node share that inode's mapping, but another node
 * (mknod elsewhere, a container's /dev) has its own inode, hence a list rather than one address_space.
 */
static LIST_HEAD(fb_clients);
static struct page *fb_zero_page;	/* what a slot mapping shows once its slot is gone */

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

static void fb_slot_free_pages(struct page **pages, unsigned long npages)
{
	unsigned long i;

	if (!pages)
		return;
	for (i = 0; i < npages; i++) {
		if (pages[i])
			put_page(pages[i]);
	}
	kvfree(pages);
}

/*
 * Take a slot's pages out of every user mapping, before the slot's page references go and the foreign kernel reuses
 * the memory. fb_lock held, sleeping allowed. The slot must already be invalid or carry a new generation:
 * fb_slot_vm_fault() then maps fb_zero_page on the next access, never the old pages, and never raises SIGBUS (the
 * viewer may still be copying from the mapping until it sees EPOLLHUP and maps again).
 */
static void fb_slot_zap_locked(unsigned int slot)
{
	struct fb_client *cli;

	lockdep_assert_held(&fb_lock);
	might_sleep();
	list_for_each_entry(cli, &fb_clients, node)
		unmap_mapping_range(cli->file->f_mapping, (loff_t)(slot + 1) * FKI_FB_SLOT_STRIDE,
				    FKI_FB_SLOT_STRIDE, 1);
}

static void fb_slots_clear_all_locked(void)
{
	struct page **old_pages[FKI_FB_SLOTS] = { NULL };
	unsigned long old_npages[FKI_FB_SLOTS] = { 0 };
	unsigned long flags;
	unsigned int s;

	spin_lock_irqsave(&fb_slot_lock, flags);
	fb_active_slot = -1;
	for (s = 0; s < FKI_FB_SLOTS; s++) {
		fb_slot_id[s] = 0;
		fb_slot_used[s] = 0;
		old_pages[s] = fb_slots[s].pages;
		old_npages[s] = fb_slots[s].npages;
		fb_slots[s].valid = false;
		fb_slots[s].pages = NULL;
		fb_slots[s].npages = 0;
		fb_slots[s].size = 0;
		fb_slots[s].gen = (u64)atomic64_inc_return(&fb_slot_gen_seq);
	}
	spin_unlock_irqrestore(&fb_slot_lock, flags);

	for (s = 0; s < FKI_FB_SLOTS; s++) {
		if (old_pages[s])
			fb_slot_zap_locked(s);
		fb_slot_free_pages(old_pages[s], old_npages[s]);
	}
}

void fki_fb_export(unsigned long pa, unsigned long size, unsigned int width, unsigned int height, unsigned int stride)
{
	mutex_lock(&fb_lock);
	fb_slots_clear_all_locked();
	fb_pa = pa;
	fb_info = (struct fki_fb_info){ .magic = FKI_FB_MAGIC, .width = width, .height = height, .stride = stride,
					.format = FKI_FB_BGRA8888, .size = PAGE_ALIGN(size), .active_slot = -1 };
	spin_lock_irq(&fb_slot_lock);
	fb_mode_width = width;
	fb_mode_height = height;
	fb_mode_stride = stride;
	spin_unlock_irq(&fb_slot_lock);
	atomic64_set(&fb_seq, 0);	/* stays 0 until the guest actually calls fki_fb_notify() or present() */
	atomic64_inc(&fb_gen);
	atomic_set(&fb_live, 1);
	mutex_unlock(&fb_lock);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_export);

void fki_fb_export_ctl(void *ctl, unsigned long size)
{
	struct fb_ctl *c = ctl;

	mutex_lock(&fb_lock);
	fb_ctl = NULL;
	fb_ctl_size = 0;
	if (c && size >= sizeof(*c) && READ_ONCE(c->magic) == FB_CTL_MAGIC) {
		fb_ctl = c;
		fb_ctl_size = size;
	}
	mutex_unlock(&fb_lock);
}
EXPORT_SYMBOL(fki_fb_export_ctl);

void fki_fb_unexport(void)
{
	mutex_lock(&fb_lock);
	fb_slots_clear_all_locked();
	fb_info.size = 0;
	fb_pa = 0;
	fb_ctl = NULL;
	fb_ctl_size = 0;
	atomic64_inc(&fb_gen);
	atomic_set(&fb_live, 0);
	mutex_unlock(&fb_lock);
	fb_wake();
}
EXPORT_SYMBOL(fki_fb_unexport);

/* The framebuffer is the frame (XnuDisplay copied into it): its mode is the frame's. */
static void fb_take_framebuffer(u32 width, u32 height, u32 stride)
{
	unsigned long flags;
	bool changed = false;

	spin_lock_irqsave(&fb_slot_lock, flags);
	fb_active_slot = -1;
	if (width && height && stride >= width * 4 && (u64)stride * height <= fb_info.size &&
	    (width != fb_mode_width || height != fb_mode_height || stride != fb_mode_stride)) {
		fb_mode_width = width;
		fb_mode_height = height;
		fb_mode_stride = stride;
		changed = true;
	}
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (changed)
		atomic64_inc(&fb_gen);	/* a reader maps it again for the new mode */
}

/* A surface is the frame: the slot that holds it, mapped into one (the least recently shown) when it is new. */
static void fb_take_surface(struct fb_ctl *c, u32 id, u32 width, u32 height, u32 stride, u64 offset, u32 count)
{
	unsigned long flags;
	unsigned int s, slot = 0;
	bool found = false;
	long err;

	spin_lock_irqsave(&fb_slot_lock, flags);
	for (s = 0; s < FB_NAMED_SLOTS; s++) {
		if (fb_slot_id[s] == id && fb_slots[s].valid) {
			slot = s;
			found = true;
			break;
		}
		if (fb_slot_used[s] < fb_slot_used[slot])
			slot = s;
	}
	if (found) {
		fb_slot_used[slot] = ++fb_used_clock;
		fb_active_slot = (int)slot;
	}
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (found)
		return;
	/* the ranges are read where XnuDisplay wrote them: it names no other frame before this call returns */
	err = offset > U32_MAX ? -EINVAL : fki_fb_surface_register(slot, width, height, stride, (u32)offset, c->ranges, count);
	spin_lock_irqsave(&fb_slot_lock, flags);
	fb_slot_id[slot] = err ? 0 : id;
	fb_slot_used[slot] = err ? 0 : ++fb_used_clock;
	fb_active_slot = err ? -1 : (int)slot;
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (err) {
		WRITE_ONCE(fb_beat_off_until, jiffies + 5 * HZ);
		pr_warn_ratelimited("fki: surface %u (%ux%u, %u ranges) not mapped (%ld): frames are copied for 5 s\n",
				    id, width, height, count, err);
	}
}

/*
 * XnuDisplay has a new frame: copied into the framebuffer (frame_id 0, while it copies or after), or a surface of its
 * own that it named. Called by the foreign kernel only, while its memory is there.
 */
void fki_fb_notify(void)
{
	struct fb_ctl *c = READ_ONCE(fb_ctl);

	if (c) {
		u32 seq = READ_ONCE(c->frame_seq), id, width, height, stride, count;
		u64 offset;

		smp_rmb();
		id = READ_ONCE(c->frame_id);
		width = READ_ONCE(c->frame_width);
		height = READ_ONCE(c->frame_height);
		stride = READ_ONCE(c->frame_row_bytes);
		offset = READ_ONCE(c->frame_offset);
		count = READ_ONCE(c->frame_ranges);
		smp_rmb();
		if (!id)
			fb_take_framebuffer(width, height, stride);
		else if (!(seq & 1) && READ_ONCE(c->frame_seq) == seq && count <= (fb_ctl_size - sizeof(*c)) / sizeof(c->ranges[0]))
			fb_take_surface(c, id, width, height, stride, offset, count);
	} else {
		unsigned long flags;

		spin_lock_irqsave(&fb_slot_lock, flags);
		fb_active_slot = -1;
		spin_unlock_irqrestore(&fb_slot_lock, flags);
	}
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
		/* Position-only update: hot_x/hot_y carry guest cursor top-left coordinates in framebuffer pixels. */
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

struct fb_reg_args {
	unsigned int slot, width, height, stride, base_offset, nextents;
	const struct fki_fb_extent *extents;
	bool from_foreign;
	long ret;
};

static void fb_surface_register_body(void *p)
{
	struct fb_reg_args *a = p;
	/* When called from foreign context via fki_linux_runs_ext(), both *a (on the foreign stack)
	 * and a->extents (in the foreign kernel's VA space) must only be accessed with IRQs and
	 * preemption off, while sleeping allocations/locks must run with them on. */
	unsigned int slot = a->slot;
	unsigned int width = a->width;
	unsigned int height = a->height;
	unsigned int stride = a->stride;
	unsigned int base_offset = a->base_offset;
	unsigned int nextents = a->nextents;
	const struct fki_fb_extent *foreign_extents = a->extents;
	bool from_foreign = a->from_foreign;
	struct fki_fb_extent *extents = NULL;
	struct page **pages = NULL;
	struct page **old_pages = NULL;
	unsigned long old_npages = 0;
	unsigned long total_bytes = 0, npages, idx = 0;
	unsigned long flags;
	unsigned int i;
	long ret = 0;

	if (slot >= FKI_FB_SLOTS || !width || !height || !stride ||
	    width > 16384 || height > 16384 || stride < width * 4u ||
	    !foreign_extents || !nextents || nextents > FKI_FB_MAX_EXTENTS) {
		a->ret = -EINVAL;
		return;
	}

	if (from_foreign) {
		local_irq_enable();
		preempt_enable();
	}

	extents = kvcalloc(nextents, sizeof(*extents), GFP_KERNEL);
	if (!extents) {
		ret = -ENOMEM;
		goto out;
	}
	if (from_foreign) {
		preempt_disable();
		local_irq_disable();
		memcpy(extents, foreign_extents, (size_t)nextents * sizeof(*extents));
		local_irq_enable();
		preempt_enable();
	} else {
		memcpy(extents, foreign_extents, (size_t)nextents * sizeof(*extents));
	}

	for (i = 0; i < nextents; i++) {
		u64 pa = extents[i].pa;
		u64 len = extents[i].len;

		if (!pa || !len || ((pa | len) & ~PAGE_MASK) || len > FKI_FB_SLOT_STRIDE - total_bytes) {
			ret = -EINVAL;
			goto out;
		}
		total_bytes += len;
	}
	if ((u64)base_offset + (u64)stride * (u64)height > total_bytes) {
		ret = -EINVAL;
		goto out;
	}
	npages = total_bytes >> PAGE_SHIFT;
	if (!npages) {
		ret = -EINVAL;
		goto out;
	}
	pages = kvcalloc(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < nextents; i++) {
		u64 pa = extents[i].pa;
		u64 len = extents[i].len;
		u64 off;

		for (off = 0; off < len; off += PAGE_SIZE) {
			struct page *pg = fki_foreign_page(pa + off);

			if (!pg) {
				fb_slot_free_pages(pages, idx);
				ret = -EFAULT;
				goto out;
			}
			pages[idx++] = pg;
		}
	}

	mutex_lock(&fb_lock);
	spin_lock_irqsave(&fb_slot_lock, flags);
	old_pages = fb_slots[slot].pages;
	old_npages = fb_slots[slot].npages;
	fb_slots[slot].valid = true;
	fb_slots[slot].width = width;
	fb_slots[slot].height = height;
	fb_slots[slot].stride = stride;
	fb_slots[slot].base_offset = base_offset;
	fb_slots[slot].size = total_bytes;
	fb_slots[slot].npages = npages;
	fb_slots[slot].pages = pages;
	fb_slots[slot].gen = (u64)atomic64_inc_return(&fb_slot_gen_seq);
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (old_pages)
		fb_slot_zap_locked(slot);
	mutex_unlock(&fb_lock);

	fb_slot_free_pages(old_pages, old_npages);
	if (old_pages)
		wake_up_interruptible(&fb_wait);

out:
	kvfree(extents);
	if (from_foreign) {
		preempt_disable();
		local_irq_disable();
	}
	a->ret = ret;
}

long fki_fb_surface_register(unsigned int slot, unsigned int width, unsigned int height, unsigned int stride,
			     unsigned int base_offset, const struct fki_fb_extent *extents, unsigned int nextents)
{
	bool foreign = irqs_disabled();
	struct fb_reg_args a = {
		.slot = slot, .width = width, .height = height, .stride = stride,
		.base_offset = base_offset, .nextents = nextents, .extents = extents,
		.from_foreign = foreign, .ret = -EINVAL,
	};

	if (foreign)
		fki_linux_runs_ext(fb_surface_register_body, &a);
	else
		fb_surface_register_body(&a);
	return a.ret;
}
EXPORT_SYMBOL(fki_fb_surface_register);

struct fb_unreg_args {
	unsigned int slot;
	bool from_foreign;
	long ret;
};

static void fb_surface_unregister_body(void *p)
{
	struct fb_unreg_args *a = p;
	unsigned int slot = a->slot;
	bool from_foreign = a->from_foreign;
	struct page **old_pages = NULL;
	unsigned long old_npages = 0;
	unsigned long flags;

	if (slot >= FKI_FB_SLOTS) {
		a->ret = -EINVAL;
		return;
	}
	if (from_foreign) {
		local_irq_enable();
		preempt_enable();
	}

	mutex_lock(&fb_lock);
	spin_lock_irqsave(&fb_slot_lock, flags);
	old_pages = fb_slots[slot].pages;
	old_npages = fb_slots[slot].npages;
	fb_slots[slot].valid = false;
	fb_slots[slot].pages = NULL;
	fb_slots[slot].npages = 0;
	fb_slots[slot].size = 0;
	fb_slots[slot].gen = (u64)atomic64_inc_return(&fb_slot_gen_seq);
	if (fb_active_slot == (int)slot)
		fb_active_slot = -1;
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (old_pages)
		fb_slot_zap_locked(slot);
	mutex_unlock(&fb_lock);

	fb_slot_free_pages(old_pages, old_npages);
	wake_up_interruptible(&fb_wait);

	if (from_foreign) {
		preempt_disable();
		local_irq_disable();
	}
	a->ret = 0;
}

long fki_fb_surface_unregister(unsigned int slot)
{
	bool foreign = irqs_disabled();
	struct fb_unreg_args a = { .slot = slot, .from_foreign = foreign, .ret = -EINVAL };

	if (foreign)
		fki_linux_runs_ext(fb_surface_unregister_body, &a);
	else
		fb_surface_unregister_body(&a);
	return a.ret;
}
EXPORT_SYMBOL(fki_fb_surface_unregister);

/* Shows a registered slot (its frames come with fki_fb_notify() or from the caller): 0, or -ENOENT. */
long fki_fb_surface_present(unsigned int slot)
{
	unsigned long flags;
	bool ok;

	if (slot >= FKI_FB_SLOTS)
		return -EINVAL;
	spin_lock_irqsave(&fb_slot_lock, flags);
	ok = fb_slots[slot].valid;
	if (ok)
		fb_active_slot = (int)slot;
	spin_unlock_irqrestore(&fb_slot_lock, flags);
	if (!ok)
		return -ENOENT;
	atomic64_inc(&fb_seq);
	fb_wake();
	return 0;
}
EXPORT_SYMBOL(fki_fb_surface_present);

/* Copy the currently active zero-copy slot into legacy linear FB so one-shot legacy readers (e.g. fb2png.py) see the latest frame. */
static void fb_sync_active_to_legacy_locked(void)
{
	struct fb_slot *s;
	unsigned long copy_bytes, done = 0;
	unsigned long flags;
	struct page **src_pages = NULL;
	unsigned long src_npages = 0;
	u32 base_off = 0, src_stride = 0, src_h = 0;

	if (!fb_info.size || !fb_pa)
		return;
	spin_lock_irqsave(&fb_slot_lock, flags);
	if (fb_active_slot >= 0 && fb_active_slot < FKI_FB_SLOTS && fb_slots[fb_active_slot].valid) {
		s = &fb_slots[fb_active_slot];
		if (s->width == fb_mode_width && s->height == fb_mode_height &&
		    s->stride == fb_mode_stride && s->base_offset == 0) {
			src_pages = s->pages;
			src_npages = s->npages;
			base_off = s->base_offset;
			src_stride = s->stride;
			src_h = s->height;
		}
	}
	spin_unlock_irqrestore(&fb_slot_lock, flags);

	if (!src_pages || !src_npages || base_off)
		return;
	copy_bytes = min_t(unsigned long, (unsigned long)src_stride * src_h, (unsigned long)fb_info.size);
	copy_bytes = min_t(unsigned long, copy_bytes, src_npages << PAGE_SHIFT);
	while (done < copy_bytes) {
		unsigned long pidx = done >> PAGE_SHIFT;
		struct page *dst_pg = fki_foreign_page(fb_pa + done);
		struct page *src_pg = src_pages[pidx];
		size_t chunk = min_t(size_t, PAGE_SIZE, copy_bytes - done);

		if (!dst_pg)
			break;
		if (!is_zone_device_page(dst_pg) && !is_zone_device_page(src_pg)) {
			void *dst = kmap_local_page(dst_pg);
			void *src = kmap_local_page(src_pg);

			memcpy(dst, src, chunk);
			kunmap_local(src);
			kunmap_local(dst);
		}
		put_page(dst_pg);
		done += chunk;
	}
}

static void fb_legacy_vm_open(struct vm_area_struct *vma)
{
	struct fb_client *cli = vma->vm_file->private_data;

	atomic_inc(&fb_legacy_vmas);
	if (cli)
		WRITE_ONCE(cli->legacy_vmas, cli->legacy_vmas + 1);
}

static void fb_legacy_vm_close(struct vm_area_struct *vma)
{
	struct fb_client *cli = vma->vm_file->private_data;

	atomic_dec(&fb_legacy_vmas);
	if (cli)
		WRITE_ONCE(cli->legacy_vmas, cli->legacy_vmas - 1);
}

static const struct vm_operations_struct fb_legacy_vm_ops = {
	.open = fb_legacy_vm_open,
	.close = fb_legacy_vm_close,
};

static int fb_open(struct inode *inode, struct file *f)
{
	struct fb_client *cli = kzalloc(sizeof(*cli), GFP_KERNEL);

	if (!cli)
		return -ENOMEM;
	cli->file = f;
	f->private_data = cli;
	mutex_lock(&fb_lock);
	list_add(&cli->node, &fb_clients);
	mutex_unlock(&fb_lock);
	return 0;
}

static int fb_release(struct inode *inode, struct file *f)
{
	struct fb_client *cli = f->private_data;

	if (cli) {
		mutex_lock(&fb_lock);
		list_del(&cli->node);
		mutex_unlock(&fb_lock);
	}
	kfree(cli);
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
			memset(cli->mapped_slot_gen, 0, sizeof(cli->mapped_slot_gen));
		}
		return -ENODEV;
	}

	spin_lock_irqsave(&fb_slot_lock, flags);
	if (fb_active_slot >= 0 && fb_active_slot < FKI_FB_SLOTS && fb_slots[fb_active_slot].valid) {
		struct fb_slot *s = &fb_slots[fb_active_slot];

		info.width = s->width;
		info.height = s->height;
		info.stride = s->stride;
		info.size = s->size;
		info.active_slot = fb_active_slot;
		info.active_offset = s->base_offset;
		info.active_gen = s->gen;
	} else {
		info.width = fb_mode_width;
		info.height = fb_mode_height;
		info.stride = fb_mode_stride;
		info.active_slot = -1;
		info.active_offset = 0;
		info.active_gen = 0;
	}
	spin_unlock_irqrestore(&fb_slot_lock, flags);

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
		unsigned int s;

		if (cli->mapped_gen && cli->mapped_gen != gen)
			cli->mapped_gen = 0;
		spin_lock_irqsave(&fb_slot_lock, flags);
		for (s = 0; s < FKI_FB_SLOTS; s++) {
			if (cli->mapped_slot_gen[s] &&
			    (!fb_slots[s].valid || fb_slots[s].gen != cli->mapped_slot_gen[s]))
				cli->mapped_slot_gen[s] = 0;
		}
		spin_unlock_irqrestore(&fb_slot_lock, flags);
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
	bool hup = false;

	poll_wait(f, &fb_wait, pt);
	gen = (u64)atomic64_read(&fb_gen);
	if (cli && cli->mapped_gen &&
	    (!atomic_read(&fb_live) || cli->mapped_gen != gen))
		return EPOLLHUP | EPOLLIN | EPOLLRDNORM;
	if (cli) {
		unsigned int s;

		spin_lock_irqsave(&fb_slot_lock, flags);
		for (s = 0; s < FKI_FB_SLOTS; s++) {
			if (cli->mapped_slot_gen[s] &&
			    (!atomic_read(&fb_live) || !fb_slots[s].valid || fb_slots[s].gen != cli->mapped_slot_gen[s])) {
				hup = true;
				break;
			}
		}
		spin_unlock_irqrestore(&fb_slot_lock, flags);
		if (hup)
			return EPOLLHUP | EPOLLIN | EPOLLRDNORM;
	}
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

	if (cmd == FKI_FB_BEAT) {
		long ret = -ENODEV;

		/*
		 * Counted while no other file maps the framebuffer (a reader of the copy) and surfaces could be mapped:
		 * 1, or 0 when XnuDisplay is left copying. Under fb_lock: the words go with the foreign kernel's memory.
		 */
		mutex_lock(&fb_lock);
		if (fb_ctl) {
			ret = 0;
			if (atomic_read(&fb_legacy_vmas) == (cli ? READ_ONCE(cli->legacy_vmas) : 0) &&
			    !time_before(jiffies, READ_ONCE(fb_beat_off_until))) {
				WRITE_ONCE(fb_ctl->present_beat, READ_ONCE(fb_ctl->present_beat) + 1);
				ret = 1;
			}
		}
		mutex_unlock(&fb_lock);
		return ret;
	}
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

#define FB_FAULT_AROUND 512UL	/* pages inserted per fault: a 4K-page 2 MiB window */

static vm_fault_t fb_slot_insert(struct vm_area_struct *vma, unsigned long addr, struct page *pg)
{
	if (vma->vm_flags & VM_PFNMAP)
		return vmf_insert_pfn(vma, addr, page_to_pfn(pg));
	return vmf_insert_page(vma, addr, pg);
}

/*
 * Slot mappings fill on fault. While the slot still has the generation the VMA was made for, its pages appear
 * (a window around the faulting address); once the slot is gone or replaced (fb_slot_zap_locked() took the old pages
 * out), every access maps fb_zero_page: a read-only, all-zero page, so a viewer that has not remapped yet reads
 * black instead of unrelated foreign memory, and is not killed by SIGBUS.
 */
static vm_fault_t fb_slot_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	u64 gen = (u64)(uintptr_t)vma->vm_private_data;
	unsigned long off = vmf->pgoff << PAGE_SHIFT;
	unsigned long slot = off / FKI_FB_SLOT_STRIDE - 1;
	unsigned long idx = (off % FKI_FB_SLOT_STRIDE) >> PAGE_SHIFT;
	unsigned long fault_va = vmf->address & PAGE_MASK;
	unsigned long vpage = (fault_va - vma->vm_start) >> PAGE_SHIFT;	/* page of the VMA; idx >= vpage */
	unsigned long first, last, j;
	struct fb_slot *s;
	vm_fault_t ret;

	mutex_lock(&fb_lock);
	if (slot >= FKI_FB_SLOTS || !fb_slots[slot].valid || fb_slots[slot].gen != gen ||
	    idx >= fb_slots[slot].npages) {
		ret = fb_slot_insert(vma, fault_va, fb_zero_page);
		mutex_unlock(&fb_lock);
		return ret;
	}
	s = &fb_slots[slot];
	ret = fb_slot_insert(vma, fault_va, s->pages[idx]);
	if (ret & VM_FAULT_ERROR) {
		mutex_unlock(&fb_lock);
		return ret;
	}
	/* fault-around, so a frame copy does not fault once per page; PTEs already present are left alone */
	first = vpage & ~(FB_FAULT_AROUND - 1);
	last = min(first + FB_FAULT_AROUND, vma_pages(vma));
	for (j = first; j < last; j++) {
		unsigned long i = idx - vpage + j;

		if (j == vpage)
			continue;
		if (i >= s->npages)
			break;
		if (fb_slot_insert(vma, vma->vm_start + (j << PAGE_SHIFT), s->pages[i]) & VM_FAULT_ERROR)
			break;
	}
	mutex_unlock(&fb_lock);
	return VM_FAULT_NOPAGE;
}

static const struct vm_operations_struct fb_slot_vm_ops = {
	.fault = fb_slot_vm_fault,
};

static int fb_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct fb_client *cli = f->private_data;
	unsigned long len = vma->vm_end - vma->vm_start, off = vma->vm_pgoff << PAGE_SHIFT;
	int err = -ENODEV;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);

	mutex_lock(&fb_lock);
	if (off >= FKI_FB_SLOT_STRIDE) {
		unsigned long slot = (off / FKI_FB_SLOT_STRIDE) - 1;
		unsigned long soff = off % FKI_FB_SLOT_STRIDE;

		if (slot < FKI_FB_SLOTS && fb_slots[slot].valid) {
			struct fb_slot *s = &fb_slots[slot];

			err = -EINVAL;
			if (soff <= s->size && len <= s->size - soff) {
				/*
				 * Populated on fault (fb_slot_vm_fault), not here: the VMA joins f_mapping's i_mmap only after
				 * ->mmap returns, so pages inserted here could escape an fb_slot_zap_locked() that runs in
				 * between. A fault comes after the link and takes fb_lock.
				 */
				if (is_zone_device_page(s->pages[soff >> PAGE_SHIFT]))
					vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
				else
					vm_flags_set(vma, VM_MIXEDMAP | VM_DONTEXPAND | VM_DONTDUMP);
				vma->vm_ops = &fb_slot_vm_ops;
				vma->vm_private_data = (void *)(uintptr_t)s->gen;
				err = 0;
				if (cli)
					cli->mapped_slot_gen[slot] = s->gen;
			}
		}
		mutex_unlock(&fb_lock);
		return err;
	}

	if (fb_info.size) {
		err = -EINVAL;
		if (off <= fb_info.size && len <= fb_info.size - off) {
			unsigned long n = len >> PAGE_SHIFT, i;
			struct page *pg0 = fki_foreign_page(fb_pa + off);

			fb_sync_active_to_legacy_locked();

			if (pg0 && !is_zone_device_page(pg0)) {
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
				err = remap_pfn_range(vma, vma->vm_start, (fb_pa + off) >> PAGE_SHIFT, len, vma->vm_page_prot);
			}
			if (!err) {
				vma->vm_ops = &fb_legacy_vm_ops;
				atomic_inc(&fb_legacy_vmas);
				if (cli)
					cli->legacy_vmas++;
				if (cli)
					cli->mapped_gen = (u64)atomic64_read(&fb_gen);
			}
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
	int err;

	fb_zero_page = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!fb_zero_page)
		return -ENOMEM;
	err = misc_register(&fb_dev);
	if (err) {
		fb_dev.this_device = NULL;
		__free_page(fb_zero_page);
		fb_zero_page = NULL;
	}
	return err;
}

void fki_fb_exit(void)
{
	if (fb_dev.this_device)
		misc_deregister(&fb_dev);
	fb_dev.this_device = NULL;
	/* a mapping holds its file and the file this module, so no slot VMA can still reach the page here */
	if (fb_zero_page)
		__free_page(fb_zero_page);
	fb_zero_page = NULL;
}

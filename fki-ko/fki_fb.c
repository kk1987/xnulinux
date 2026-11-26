// SPDX-License-Identifier: GPL-2.0-only
/*
 * The foreign kernel's framebuffer for Linux user processes (fki.h): /dev/xnu-fb.
 *
 * The foreign kernel says where its framebuffer is (fki_fb_export: physical memory outside Linux's, in the region of
 * fki_contig_alloc) and a process maps it read-only and shared, cacheable like the foreign kernel's own mapping, so a
 * viewer reads the pixels where they are drawn: no copy, no file. read() gives the geometry (struct fki_fb_info); both
 * fail with ENODEV until a framebuffer is exported, and a mapping made before fki_fb_unexport keeps the pages, which
 * stay the foreign kernel's region's until fki.ko is unloaded.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/uaccess.h>

static DEFINE_MUTEX(fb_lock);
static struct fki_fb_info fb_info;	/* size 0: nothing exported */
static unsigned long fb_pa;

void fki_fb_export(unsigned long pa, unsigned long size, unsigned int width, unsigned int height, unsigned int stride)
{
	mutex_lock(&fb_lock);
	fb_pa = pa;
	fb_info = (struct fki_fb_info){ .magic = FKI_FB_MAGIC, .width = width, .height = height, .stride = stride,
					.format = FKI_FB_BGRA8888, .size = PAGE_ALIGN(size) };
	mutex_unlock(&fb_lock);
}
EXPORT_SYMBOL(fki_fb_export);

void fki_fb_unexport(void)
{
	mutex_lock(&fb_lock);
	fb_info.size = 0;
	fb_pa = 0;
	mutex_unlock(&fb_lock);
}
EXPORT_SYMBOL(fki_fb_unexport);

static ssize_t fb_read(struct file *f, char __user *buf, size_t len, loff_t *pos)
{
	struct fki_fb_info info;

	mutex_lock(&fb_lock);
	info = fb_info;
	mutex_unlock(&fb_lock);
	if (!info.size)
		return -ENODEV;
	if (*pos >= sizeof(info))
		return 0;
	len = min_t(size_t, len, sizeof(info) - *pos);
	if (copy_to_user(buf, (char *)&info + *pos, len))
		return -EFAULT;
	*pos += len;
	return len;
}

static int fb_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start, off = vma->vm_pgoff << PAGE_SHIFT;
	int err = -ENODEV;

	if (vma->vm_flags & (VM_WRITE | VM_EXEC))
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE | VM_MAYEXEC);
	mutex_lock(&fb_lock);
	if (fb_info.size) {
		err = -EINVAL;
		if (off <= fb_info.size && len <= fb_info.size - off)
			/* Normal cacheable, as the foreign kernel maps the same pages: the reader sees its stores coherently */
			err = remap_pfn_range(vma, vma->vm_start, (fb_pa + off) >> PAGE_SHIFT, len, vma->vm_page_prot);
	}
	mutex_unlock(&fb_lock);
	return err;
}

static const struct file_operations fb_fops = {
	.owner = THIS_MODULE,
	.read = fb_read,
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

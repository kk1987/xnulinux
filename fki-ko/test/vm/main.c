// SPDX-License-Identifier: GPL-2.0-only
/*
 * Targeted checks of fki_arch_linux_runs() and of the zero-copy framebuffer slots (checks.sh runs them in the guest).
 * Foreign context is made as ../iface/main.c makes it: fki_enter(), Linux's keys back, and a stack that is neither the
 * task's nor fki's. One group per load (t=); every check is one line "vmcheck: ok|FAIL: ...". All groups but fbzap
 * report from their init and return an error (the module never stays); fbzap stays loaded and takes commands on
 * /proc/vmcheck_fb until it is unloaded.
 *   migrate  sleeping bodies (fki_idle_until) while user space hammers sched_setaffinity() on this task: the task must
 *            come back to foreign context on the CPU it entered on
 *   bind     fki_bind_cpu(), then the same hammer: the binding must hold (PF_NO_SETAFFINITY)
 *   daif     DAIF at the entry of the body (a kprobe on fki_runs_then_forget) and back in foreign context, entered with
 *            fki_enter()'s own DAIF and with D|A|I|F (0x3c0) masked
 *   nested   a body (fki_file_rw() of /proc/vmcheck_nest) whose read calls fki_idle_until()/fki_yield() again: it must
 *            run in place below the outer frame, the outer frames and the data intact
 *   fbzap    slots backed by fki_contig_alloc() memory, for fbmap.c to map
 */
#include <linux/delay.h>
#include <linux/kprobes.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/uio.h>
#include <linux/vmalloc.h>
#include <asm/daifflags.h>
#include <asm/sysreg.h>
#include "fki.h"

static char *t = "";
static int rounds = 50, idles = 10, sleep_us = 2000, cpu = -1;
module_param(t, charp, 0);
module_param(rounds, int, 0);
module_param(idles, int, 0);
module_param(sleep_us, int, 0);
module_param(cpu, int, 0);

static int bad;
#define CHECK(cond, fmt, ...) do {						\
	int ok_ = !!(cond);							\
	pr_info("vmcheck: %s: " fmt "\n", ok_ ? "ok" : "FAIL", ##__VA_ARGS__);	\
	bad |= !ok_;								\
} while (0)

long vmcheck_on_stack(long (*fn)(void *), void *arg, void *top);

#define NO_PAC __attribute__((target("branch-protection=none")))
static const struct fki_pac_keys foreign = { { 0x11, 0x12 }, { 0x21, 0x22 }, { 0x31, 0x32 }, { 0x41, 0x42 }, { 0x51, 0x52 }, ~0ULL };
static void *stack_mem, *stack_top;

static NO_PAC long in_foreign(long (*fn)(void *), void *arg)
{
	struct fki_pac_keys saved, mine, tmp;
	unsigned long cookie;
	long r;

	cookie = fki_enter(&foreign, &saved);
	fki_pac_swap(&saved, &mine);
	r = vmcheck_on_stack(fn, arg, stack_top);
	fki_pac_swap(&mine, &tmp);
	fki_leave(cookie, &saved);
	return r;
}

static bool on_foreign_stack(unsigned long sp)
{
	return sp >= (unsigned long)stack_top - THREAD_SIZE && sp < (unsigned long)stack_top;
}

static bool on_my_task_stack(unsigned long sp)
{
	unsigned long lo = (unsigned long)task_stack_page(current);

	return sp >= lo && sp < lo + THREAD_SIZE;
}

/* a sleeping body: fki_idle_until() for ns, from foreign context (or with interrupts and preemption off) */
static void idle_ns(u64 ns)
{
	u64 f = fki_counter_frequency();

	fki_idle_until(fki_counter() + div64_u64(ns * f, NSEC_PER_SEC), ns, NULL);
}

/* ---- the body's entry, seen by a kprobe ---- */

struct hit { unsigned long pstate, sp; int cpu; };
#define NHITS 64
static struct hit hits[NHITS];
static atomic_t nhits;
static struct task_struct *watched;

static int kp_pre(struct kprobe *p, struct pt_regs *regs)
{
	int i;

	if (current != watched)
		return 0;
	i = atomic_inc_return(&nhits) - 1;
	if (i < NHITS) {
		hits[i].pstate = regs->pstate;
		hits[i].sp = regs->sp;
		hits[i].cpu = raw_smp_processor_id();
	}
	return 0;
}

static struct kprobe kp = { .symbol_name = "fki_runs_then_forget", .pre_handler = kp_pre };

static int kp_start(void)
{
	int err;

	atomic_set(&nhits, 0);
	watched = current;
	err = register_kprobe(&kp);
	if (err)
		pr_info("vmcheck: FAIL: no kprobe on fki_runs_then_forget (%d)\n", err);
	return err;
}

static void kp_stop(void)
{
	unregister_kprobe(&kp);
	watched = NULL;
	kp.addr = NULL;
	kp.flags = 0;
}

/* D and A clear, I set */
static bool body_daif_ok(unsigned long pstate)
{
	return !(pstate & (PSR_D_BIT | PSR_A_BIT)) && (pstate & PSR_I_BIT);
}

/* ---- migrate ---- */

struct mig { int moved, entered_mask, first_from, first_to; };

static long mig_fn(void *p)
{
	struct mig *m = p;
	int k;

	for (k = 0; k < idles; k++) {
		int c0 = raw_smp_processor_id(), c1;

		m->entered_mask |= 1 << (c0 & 31);
		idle_ns((u64)sleep_us * 1000);
		c1 = raw_smp_processor_id();
		if (c1 != c0 && !m->moved++) {
			m->first_from = c0;
			m->first_to = c1;
		}
	}
	return 0;
}

static void t_migrate(void)
{
	struct mig m = {};
	int i;

	for (i = 0; i < rounds; i++) {
		in_foreign(mig_fn, &m);
		cond_resched();
	}
	CHECK(!m.moved, "%d of %d sleeping bodies came back to foreign context on another CPU%s (first: %d -> %d); "
	      "entered on CPUs %#x", m.moved, rounds * idles, m.moved ? "" : "", m.first_from, m.first_to, m.entered_mask);
}

/* ---- bind ---- */

static void t_bind(void)
{
	int c = cpu >= 0 ? cpu : cpumask_last(cpu_online_mask);
	int r = fki_bind_cpu(c);
	bool flag = current->flags & PF_NO_SETAFFINITY;

	CHECK(!r && raw_smp_processor_id() == c, "fki_bind_cpu(%d) = %d, now on CPU %d", c, r, raw_smp_processor_id());
	CHECK(flag, "the bound task %s PF_NO_SETAFFINITY", flag ? "has" : "does NOT have");
	msleep(1500);	/* the hammer tries meanwhile */
	CHECK(cpumask_equal(current->cpus_ptr, cpumask_of(c)) && raw_smp_processor_id() == c,
	      "after 1.5 s of sched_setaffinity() from user space: allowed CPUs %*pbl, on CPU %d", cpumask_pr_args(current->cpus_ptr),
	      raw_smp_processor_id());
}

/* ---- daif ---- */

struct daif_s { unsigned long entry, plain_after, masked_after_yield, masked_after_idle; };

static long daif_fn(void *p)
{
	struct daif_s *s = p;

	s->entry = read_sysreg(daif);
	fki_yield();
	s->plain_after = read_sysreg(daif);
	write_sysreg(PSR_D_BIT | PSR_A_BIT | PSR_I_BIT | PSR_F_BIT, daif);
	isb();
	fki_yield();
	s->masked_after_yield = read_sysreg(daif);
	idle_ns(1000000);
	s->masked_after_idle = read_sysreg(daif);
	write_sysreg(s->entry, daif);
	isb();
	return 0;
}

static void t_daif(void)
{
	struct daif_s s = {};
	int i, n;

	if (kp_start()) {
		bad = 1;
		return;
	}
	in_foreign(daif_fn, &s);
	kp_stop();
	n = atomic_read(&nhits);
	CHECK(n == 3, "the body was entered %d times (3 calls)", n);
	for (i = 0; i < n && i < 3; i++) {
		static const char *const what[] = { "fki_yield() as entered", "fki_yield() entered with 0x3c0",
						    "fki_idle_until() (sleeps) entered with 0x3c0" };
		CHECK(body_daif_ok(hits[i].pstate) && !on_foreign_stack(hits[i].sp) && !on_my_task_stack(hits[i].sp),
		      "%s: DAIF at the body's entry %#lx (D and A clear, I set), on fki's stack (not the foreign one, not the task's): %s",
		      what[i], hits[i].pstate & DAIF_MASK,
		      on_foreign_stack(hits[i].sp) ? "foreign" : on_my_task_stack(hits[i].sp) ? "task" : "yes");
	}
	CHECK(s.plain_after == s.entry, "entered with %#lx (fki_enter's): %#lx after fki_yield()", s.entry, s.plain_after);
	CHECK(s.masked_after_yield == DAIF_MASK && s.masked_after_idle == DAIF_MASK,
	      "entered with 0x3c0: %#lx after fki_yield(), %#lx after a sleeping fki_idle_until()", s.masked_after_yield,
	      s.masked_after_idle);
}

/* ---- nested ---- */

#define NEST_LEN 4096
struct nest_s {
	unsigned long outer_sp, daif_in, daif_out;
	int outer_cpu, inner_cpu, canary_bad, hit0, hit1;
};
static struct nest_s nest;

static ssize_t nest_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	volatile unsigned long canary[16];
	unsigned long flags;
	size_t n = min_t(size_t, iov_iter_count(to), NEST_LEN), i;
	u8 *buf;

	for (i = 0; i < 16; i++)
		canary[i] = 0xc0ffee00UL + i * 0x10001UL;
	nest.outer_sp = current_stack_pointer;
	nest.outer_cpu = raw_smp_processor_id();
	nest.hit0 = atomic_read(&nhits);
	preempt_disable();
	local_irq_save(flags);
	nest.daif_in = read_sysreg(daif);
	idle_ns((u64)sleep_us * 1000);	/* nested and sleeping */
	fki_yield();
	nest.daif_out = read_sysreg(daif);
	nest.inner_cpu = raw_smp_processor_id();
	local_irq_restore(flags);
	preempt_enable();
	nest.hit1 = atomic_read(&nhits);
	for (i = 0; i < 16; i++)
		if (canary[i] != 0xc0ffee00UL + i * 0x10001UL)
			nest.canary_bad++;
	buf = kmalloc(n, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	for (i = 0; i < n; i++)
		buf[i] = (u8)(i * 7 + 3);
	n = copy_to_iter(buf, n, to);
	kfree(buf);
	return n;
}

static const struct proc_ops nest_ops = { .proc_read_iter = nest_read_iter, .proc_lseek = default_llseek };

struct nest_call { void *h; u8 *buf; long r; int canary_bad, cpu_in, cpu_out; };

static long nest_fn(void *p)
{
	struct nest_call *c = p;
	volatile unsigned long canary[16];
	int i;

	for (i = 0; i < 16; i++)
		canary[i] = 0xfeed0000UL + i;
	c->cpu_in = raw_smp_processor_id();
	c->r = fki_file_rw(c->h, 0, c->buf, NEST_LEN, 0);
	c->cpu_out = raw_smp_processor_id();
	for (i = 0; i < 16; i++)
		if (canary[i] != 0xfeed0000UL + i)
			c->canary_bad++;
	return 0;
}

static void t_nested(void)
{
	struct proc_dir_entry *pe = proc_create("vmcheck_nest", 0444, NULL, &nest_ops);
	int i, j, wrong = 0, data_bad = 0, inplace_bad = 0, daif_bad = 0, moved = 0, canaries = 0, nhit_bad = 0;
	unsigned long worst_depth = 0;
	struct nest_call c = {};
	u64 size;

	c.buf = kmalloc(NEST_LEN, GFP_KERNEL);
	if (!pe || !c.buf) {
		CHECK(0, "no /proc/vmcheck_nest or buffer");
		goto out;
	}
	c.h = fki_file_open("/proc/vmcheck_nest", 0, &size);
	if (!c.h) {
		CHECK(0, "fki_file_open(/proc/vmcheck_nest) failed");
		goto out;
	}
	if (kp_start()) {
		bad = 1;
		goto out_close;
	}
	for (i = 0; i < rounds; i++) {
		memset(c.buf, 0, NEST_LEN);
		c.r = -1; c.canary_bad = 0;
		memset(&nest, 0, sizeof(nest));
		in_foreign(nest_fn, &c);
		if (c.r != NEST_LEN)
			wrong++;
		for (j = 0; j < NEST_LEN; j++)
			if (c.buf[j] != (u8)(j * 7 + 3)) {
				data_bad++;
				break;
			}
		canaries += c.canary_bad + nest.canary_bad;
		if (c.cpu_in != c.cpu_out || nest.outer_cpu != nest.inner_cpu)
			moved++;
		/* the nested bodies (2 hits after the outer one) ran below the outer frame on the same stack */
		if (nest.hit1 - nest.hit0 != 2) {
			nhit_bad++;
		} else {
			for (j = nest.hit0; j < nest.hit1 && j < NHITS; j++) {
				unsigned long d = nest.outer_sp - hits[j].sp;

				if (hits[j].sp >= nest.outer_sp || d >= THREAD_SIZE)
					inplace_bad++;
				else
					worst_depth = max(worst_depth, d);
				if (!body_daif_ok(hits[j].pstate))
					daif_bad++;
			}
		}
		if (nest.daif_out != nest.daif_in)
			daif_bad++;
		atomic_set(&nhits, 0);
	}
	kp_stop();
	CHECK(!wrong && !data_bad, "%d nested reads through fki_file_rw(): %d returned the wrong length, %d brought wrong bytes",
	      rounds, wrong, data_bad);
	CHECK(!canaries, "outer locals (the foreign frame's, the outer body's): %d words changed", canaries);
	CHECK(!nhit_bad && !inplace_bad, "the nested bodies ran in place, below the outer body's frame on its stack: %d rounds "
	      "with a wrong count of entries, %d entries elsewhere (deepest %lu bytes below)", nhit_bad, inplace_bad, worst_depth);
	CHECK(!daif_bad, "DAIF in the nested bodies (D and A clear, I set) and after them (as before): %d wrong", daif_bad);
	CHECK(!moved, "the task changed CPU in %d of %d rounds", moved, rounds);
out_close:
	fki_file_close(c.h);
out:
	kfree(c.buf);
	proc_remove(pe);
}

/* ---- fbzap: the module stays, /proc/vmcheck_fb takes "fill B P", "reg S B", "regf S B", "unreg S" ---- */

#define FB_BUF (4UL << 20)	/* buffer B is at B * FB_BUF in the region */
#define FB_LEN (3UL << 20)	/* a slot: 3 MiB, 1024 bytes a line (256 BGRA pixels), 3072 lines */
#define FB_NBUF 4
static struct fki_region fbreg;
static struct proc_dir_entry *fb_pe;

static void fb_fill(unsigned int b, u32 p)	/* every word of page k of buffer b: p << 24 | k */
{
	u32 *w = fbreg.va + b * FB_BUF;
	unsigned long i;

	for (i = 0; i < FB_LEN / 4; i++)
		w[i] = (p << 24) | (u32)(i * 4 / PAGE_SIZE);
}

struct fb_reg { unsigned int slot, buf; long r; };

static long fb_reg_fn(void *p)
{
	struct fb_reg *a = p;
	struct fki_fb_extent e = { .pa = fbreg.pa + a->buf * FB_BUF, .len = FB_LEN };

	a->r = fki_fb_surface_register(a->slot, 256, FB_LEN / 1024, 1024, 0, &e, 1);
	return 0;
}

/*
 * fbctl: XnuDisplay's control words (as fki_fb.c reads them) at CTL_OFF in the region, the framebuffer after them. Also
 * on /proc/vmcheck_fb: "ctl" exports both, "name ID B" names buffer B as surface ID, "nameb ID" a surface whose range is
 * not whole pages, "scan W H" makes the framebuffer the frame in mode W x H, "unctl" unexports; a read gives the beat.
 */
#define CTL_OFF (32UL << 20)
#define CTL_SIZE 0x40000UL
struct vm_fb_ctl {
	u32 magic, max_width, max_height, want_width, want_height, want_density, width, height;
	u32 present_beat;
	u32 frame_seq, frame_id, frame_width, frame_height, frame_row_bytes;
	u64 frame_offset;
	u32 frame_ranges, frame_submits, frame_serial, reserved[13];
	struct fki_fb_extent ranges[];
};

static long fb_notify_fn(void *p)
{
	(void)p;
	fki_fb_notify();
	return 0;
}

static void fb_frame(u32 id, u32 w, u32 h, u32 row, u64 pa, u64 len)
{
	struct vm_fb_ctl *c = fbreg.va + CTL_OFF;

	WRITE_ONCE(c->frame_seq, c->frame_seq | 1);
	smp_wmb();
	c->frame_id = id;
	c->frame_width = w;
	c->frame_height = h;
	c->frame_row_bytes = row;
	c->frame_offset = 0;
	c->frame_ranges = id ? 1 : 0;
	c->ranges[0].pa = pa;
	c->ranges[0].len = len;
	smp_wmb();
	if (id)		/* a named surface is whole when notified; the framebuffer is notified while it is copied */
		WRITE_ONCE(c->frame_seq, c->frame_seq + 1);
	in_foreign(fb_notify_fn, NULL);
	if (!id)
		WRITE_ONCE(c->frame_seq, c->frame_seq + 1);
}

static ssize_t fb_read(struct file *f, char __user *ubuf, size_t len, loff_t *pos)
{
	struct vm_fb_ctl *c = fbreg.va + CTL_OFF;
	char b[32];
	int n = scnprintf(b, sizeof(b), "beat %u\n", READ_ONCE(c->present_beat));

	return simple_read_from_buffer(ubuf, len, pos, b, n);
}

static ssize_t fb_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	char cmd[64];
	unsigned int a, b;
	struct fb_reg r;
	long ret = -EINVAL;

	if (len >= sizeof(cmd) || copy_from_user(cmd, ubuf, len))
		return -EINVAL;
	cmd[len] = 0;
	if (sscanf(cmd, "fill %u %x", &a, &b) == 2 && a < FB_NBUF) {
		fb_fill(a, b);
		ret = 0;
	} else if (sscanf(cmd, "reg %u %u", &a, &b) == 2 && b < FB_NBUF) {
		r = (struct fb_reg){ a, b, -1 };
		fb_reg_fn(&r);
		ret = r.r;
	} else if (sscanf(cmd, "regf %u %u", &a, &b) == 2 && b < FB_NBUF) {
		r = (struct fb_reg){ a, b, -1 };
		in_foreign(fb_reg_fn, &r);
		ret = r.r;
	} else if (sscanf(cmd, "unreg %u", &a) == 1) {
		ret = fki_fb_surface_unregister(a);
	} else if (!strcmp(strim(cmd), "ctl")) {
		struct vm_fb_ctl *c = fbreg.va + CTL_OFF;

		memset(c, 0, CTL_SIZE);
		c->magic = 0x4d424658;
		c->max_width = c->want_width = c->width = 1024;
		c->max_height = c->want_height = c->height = 768;
		c->want_density = 1;
		fki_fb_export(fbreg.pa + CTL_OFF + CTL_SIZE, 1024 * 768 * 4, 1024, 768, 4096);
		fki_fb_export_ctl(c, CTL_SIZE);
		ret = 0;
	} else if (sscanf(cmd, "nameb %u", &a) == 1 && a) {
		fb_frame(a, 256, FB_LEN / 1024, 1024, fbreg.pa, FB_LEN - 100);
		ret = 0;
	} else if (sscanf(cmd, "name %u %u", &a, &b) == 2 && a && b < FB_NBUF) {
		fb_frame(a, 256, FB_LEN / 1024, 1024, fbreg.pa + b * FB_BUF, FB_LEN);
		ret = 0;
	} else if (sscanf(cmd, "scan %u %u", &a, &b) == 2) {
		fb_frame(0, a, b, a * 4, 0, 0);
		ret = 0;
	} else if (!strcmp(strim(cmd), "unctl")) {
		fki_fb_unexport();
		ret = 0;
	}
	pr_info("vmcheck: fb: %s -> %ld\n", strim(cmd), ret);
	return ret < 0 ? ret : len;
}

static const struct proc_ops fb_ops = { .proc_write = fb_write, .proc_read = fb_read };

static int t_fbzap(void)
{
	int err = fki_contig_alloc(64UL << 20, &fbreg);

	if (err) {
		pr_info("vmcheck: FAIL: fki_contig_alloc(64 MiB) = %d\n", err);
		return err;
	}
	pr_info("vmcheck: fb region %llu MiB at pa %#llx\n", fbreg.size >> 20, fbreg.pa);
	fb_pe = proc_create("vmcheck_fb", 0600, NULL, &fb_ops);
	if (!fb_pe) {
		fki_contig_free(&fbreg);
		return -ENOMEM;
	}
	return 0;
}

static int __init vmcheck_init(void)
{
	int ret = -EAGAIN;	/* reported: not to stay */

	stack_mem = vzalloc(4 * THREAD_SIZE);
	if (!stack_mem)
		return -ENOMEM;
	stack_top = PTR_ALIGN(stack_mem, 2 * THREAD_SIZE) + THREAD_SIZE;
	if (!strcmp(t, "migrate"))
		t_migrate();
	else if (!strcmp(t, "bind"))
		t_bind();
	else if (!strcmp(t, "daif"))
		t_daif();
	else if (!strcmp(t, "nested"))
		t_nested();
	else if (!strcmp(t, "fbzap")) {
		ret = t_fbzap();
		if (!ret)
			return 0;
	} else {
		pr_info("vmcheck: FAIL: no such test '%s'\n", t);
		bad = 1;
	}
	pr_info("vmcheck: %s: %s\n", t, bad ? "FAIL" : "ok");
	vfree(stack_mem);
	return ret;
}

static void __exit vmcheck_exit(void)
{
	unsigned int s;

	for (s = 0; s < FKI_FB_SLOTS; s++)
		fki_fb_surface_unregister(s);
	fki_fb_unexport();
	proc_remove(fb_pe);
	fki_contig_free(&fbreg);
	vfree(stack_mem);
}

module_init(vmcheck_init);
module_exit(vmcheck_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("fki: targeted checks of linux_runs and the fb slots, in a VM");

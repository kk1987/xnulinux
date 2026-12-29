// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface, version 1 (architecture-independent core).
 * See fki.h.
 *
 * Exports are plain EXPORT_SYMBOL on purpose: this file defines a narrow,
 * stable, semantic interface of its own, and nothing behind it is
 * re-exported.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/etherdevice.h>
#include <linux/falloc.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/irqflags.h>
#include <linux/kobject.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/suspend.h>
#include <linux/timekeeping.h>
#include <linux/uio.h>
#include <linux/workqueue.h>

int fki_version(void)
{
	return FKI_VERSION;
}
EXPORT_SYMBOL(fki_version);

void fki_log(const char *s, unsigned long len)
{
	pr_info("fki: %.*s\n", (int)len, s);
}
EXPORT_SYMBOL(fki_log);

/* what an operator must see even with the console quiet (an XNU panic, a CPU gone silent): KERN_ALERT */
void fki_log_alert(const char *s, unsigned long len)
{
	pr_alert("fki: %.*s\n", (int)len, s);
}
EXPORT_SYMBOL(fki_log_alert);

int fki_blob_get(const char *name, const void **data, unsigned long *size, void **handle)
{
	const struct firmware *fw;
	int err = request_firmware(&fw, name, NULL);

	if (err)
		return err;
	*data = fw->data;
	*size = fw->size;
	*handle = (void *)fw;
	return 0;
}
EXPORT_SYMBOL(fki_blob_get);

void fki_blob_put(void *handle)
{
	release_firmware(handle);
}
EXPORT_SYMBOL(fki_blob_put);

void fki_random(void *buf, unsigned long len)
{
	get_random_bytes(buf, len);
}
EXPORT_SYMBOL(fki_random);

int fki_random_wait(void)
{
	return wait_for_random_bytes();
}
EXPORT_SYMBOL(fki_random_wait);

static int cpu_list[NR_CPUS];
static int cpu_list_n;
module_param_array(cpu_list, int, &cpu_list_n, 0444);

int fki_cpu_map(int cpu)
{
	if (!cpu_list_n)
		return cpu;
	return cpu >= 0 && cpu < cpu_list_n ? cpu_list[cpu] : -1;
}

int fki_bind_cpu(int cpu)
{
	cpu = fki_cpu_map(cpu);
	int ret;

	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	ret = set_cpus_allowed_ptr(current, cpumask_of(cpu));
	/*
	 * The calling task (insmod, running foreign CPU0) must stay on this CPU like the kthread_bind()'ed ones:
	 * refuse sched_setaffinity() (taskset) and moves to another cpuset up front instead of having them wait on
	 * fki_arch_linux_runs()'s migrate_disable() windows.
	 */
	if (!ret)
		current->flags |= PF_NO_SETAFFINITY;
	return ret;
}
EXPORT_SYMBOL(fki_bind_cpu);

int fki_num_cpus(void)
{
	return cpu_list_n ? cpu_list_n : num_online_cpus();
}
EXPORT_SYMBOL(fki_num_cpus);

void *fki_thread_start(int (*fn)(void *), void *arg, int cpu, const char *name)
{
	struct task_struct *t;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return NULL;
	t = kthread_create(fn, arg, "%s", name);
	if (IS_ERR(t))
		return NULL;
	kthread_bind(t, cpu);
	get_task_struct(t);
	wake_up_process(t);
	return t;
}
EXPORT_SYMBOL(fki_thread_start);

void fki_thread_stop(void *thread)
{
	if (thread) {
		kthread_stop(thread);
		put_task_struct(thread);
	}
}
EXPORT_SYMBOL(fki_thread_stop);

int fki_thread_should_stop(void)
{
	return kthread_should_stop();
}
EXPORT_SYMBOL(fki_thread_should_stop);

int fki_fatal_signal_pending(void)
{
	return fatal_signal_pending(current);
}
EXPORT_SYMBOL(fki_fatal_signal_pending);

void fki_thread_wait(const volatile unsigned long *flag)
{
	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (READ_ONCE(*flag) || kthread_should_stop())
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
}
EXPORT_SYMBOL(fki_thread_wait);

void fki_msleep(unsigned int ms)
{
	unsigned long t = msecs_to_jiffies(ms) + 1;

	while (t)
		t = schedule_timeout_idle(t);
}
EXPORT_SYMBOL(fki_msleep);

/* ---- running Linux from inside fki_enter() ---- */

struct fki_runs {
	void (*fn)(void *);
	void *arg;
};

/*
 * A wakeup, from any context: called on the foreign kernel's stack, it runs on one of Linux's, as the scheduler's call
 * tree is not for the rest of a stack that is already deep in the foreign kernel. Interrupts stay as they are.
 */
static void fki_wakes(void (*fn)(void *), void *arg)
{
	preempt_disable();	/* fki_arch_linux_runs() takes this CPU's stack */
	fki_arch_linux_runs(fn, arg);
	preempt_enable();
}

static void fki_thread_wake_body(void *thread) { wake_up_process(thread); }

void fki_thread_wake(void *thread)
{
	if (thread)
		fki_wakes(fki_thread_wake_body, thread);
}
EXPORT_SYMBOL(fki_thread_wake);

struct fki_queued { struct workqueue_struct *wq; struct work_struct *work; };

static void fki_queue_work_body(void *p)
{
	struct fki_queued *q = p;

	if (q->wq)
		queue_work(q->wq, q->work);
	else
		schedule_work(q->work);
}

void fki_queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	struct fki_queued q = { wq, work };

	fki_wakes(fki_queue_work_body, &q);
}

/* fn runs with interrupts on and turns them off again; then, before the foreign kernel resumes, fki_fpsimd_forget */
static void fki_runs_then_forget(void *p)
{
	struct fki_runs *r = p;

	r->fn(r->arg);
	local_irq_enable();
	fki_fpsimd_forget();
	local_irq_disable();
}

static void fki_linux_runs(void (*fn)(void *), void *arg)
{
	struct fki_runs r = { fn, arg };

	fki_arch_linux_runs(fki_runs_then_forget, &r);
}

void fki_linux_runs_ext(void (*fn)(void *), void *arg)
{
	fki_linux_runs(fn, arg);
}

struct fki_idle_args { fki_u64 ns; const volatile unsigned int *wake; };

static struct task_struct *fki_idle_task[NR_CPUS];	/* the task sleeping in fki_idle_until on each CPU, for wakeups */
static atomic_t fki_event_bits;				/* host events raised and not taken yet (fki_events) */

static void fki_idle_body(void *p)
{
	struct fki_idle_args *a = p;
	ktime_t t = ns_to_ktime(a->ns);
	/* fki_arch_linux_runs() keeps the task on this CPU (migrate_disable); clear the same slot it set */
	int cpu = smp_processor_id();

	local_irq_enable();
	preempt_enable();
	set_current_state(TASK_IDLE);
	WRITE_ONCE(fki_idle_task[cpu], current);
	smp_mb();	/* pairs with fki_kick_cpu: it sees this task, or this sees the word (or the host event) it set first */
	if ((!a->wake || !READ_ONCE(*a->wake)) && !(cpu == fki_cpu_map(0) && atomic_read(&fki_event_bits)))
		schedule_hrtimeout_range(&t, 50000, HRTIMER_MODE_REL);
	__set_current_state(TASK_RUNNING);
	WRITE_ONCE(fki_idle_task[cpu], NULL);
	preempt_disable();
	local_irq_disable();
}

static void fki_yield_body(void *p)
{
	local_irq_enable();
	preempt_enable();
	cond_resched();
	preempt_disable();
	local_irq_disable();
}

void fki_idle_until(fki_u64 counter_deadline, fki_u64 max_ns, const volatile unsigned int *wake)
{
	u64 now = fki_counter(), freq = fki_counter_frequency(), sec, rem, ns;
	struct fki_idle_args a;

	if (counter_deadline <= now) {
		/* already due: still let Linux take its interrupts and reschedule (an idle loop that never sleeps starves it) */
		fki_linux_runs(fki_yield_body, NULL);
		return;
	}
	/* whole seconds, then the rest (rem < freq < 2^32): the ticks of a few hours times 10^6 already overflow 64 bits */
	max_ns = min_t(u64, max_ns, KTIME_MAX);
	sec = div64_u64_rem(counter_deadline - now, freq, &rem);
	if (sec > div_u64(max_ns, NSEC_PER_SEC))
		ns = max_ns;
	else
		ns = min_t(u64, max_ns, sec * NSEC_PER_SEC + div64_u64(rem * NSEC_PER_SEC, freq));
	a.ns = ns;
	a.wake = wake;
	fki_linux_runs(fki_idle_body, &a);
}
EXPORT_SYMBOL(fki_idle_until);

void fki_yield(void)
{
	fki_linux_runs(fki_yield_body, NULL);
}
EXPORT_SYMBOL(fki_yield);

/*
 * Make the foreign kernel on a CPU look at what another CPU left for it: wake it if it sleeps in fki_idle_until,
 * otherwise interrupt that CPU (its user code runs with interrupts on; its kernel looks where it enables its own).
 * Callable with interrupts off.
 */
static atomic_t fki_kick_claimed[NR_CPUS];
static void fki_kick_fn(void *unused) { atomic_set_release(&fki_kick_claimed[smp_processor_id()], 0); }
static DEFINE_PER_CPU(call_single_data_t, fki_kick_csd);

static void fki_kick_body(void *arg)
{
	int cpu = *(int *)arg;
	struct task_struct *t;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	smp_mb();	/* the caller's pending word before the idle task: pairs with fki_idle_body */
	t = READ_ONCE(fki_idle_task[cpu]);
	if (t)
		wake_up_process(t);
	else if (cpu != smp_processor_id() && atomic_cmpxchg_acquire(&fki_kick_claimed[cpu], 0, 1) == 0) {
		/* irq_work_queue_on is not exported; an IPI already on its way (claimed) is just as good */
		if (smp_call_function_single_async(cpu, per_cpu_ptr(&fki_kick_csd, cpu)))
			atomic_set_release(&fki_kick_claimed[cpu], 0);
	}
}

void fki_kick_cpu(int cpu)
{
	fki_wakes(fki_kick_body, &cpu);
}
EXPORT_SYMBOL(fki_kick_cpu);

/* ---- host events ---- */

/*
 * From any Linux context: the events are pending, and the foreign kernel's first CPU is made to look. Raised on that
 * CPU itself there is nothing to wake or interrupt: the foreign kernel is off it, inside a call of fki's that let Linux
 * run, and asks for its events (fki_events) when that call returns.
 */
void fki_event_raise(unsigned int events)
{
	atomic_or(events, &fki_event_bits);
	preempt_disable();	/* fki_kick_cpu() asks which CPU this is */
	fki_kick_cpu(0);
	preempt_enable();
}

unsigned int fki_events(void)
{
	return atomic_read(&fki_event_bits) ? atomic_xchg(&fki_event_bits, 0) : 0;
}
EXPORT_SYMBOL(fki_events);

void fki_realtime(fki_u64 *sec, fki_u64 *nsec)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	*sec = ts.tv_sec;
	*nsec = ts.tv_nsec;
}
EXPORT_SYMBOL(fki_realtime);

/*
 * A virtual Ethernet link to the foreign kernel: the Linux netdev "xnu0". What Linux transmits on xnu0 is queued for
 * the foreign kernel (fki_net_recv); what the foreign kernel sends (fki_net_send) arrives on xnu0 as received frames.
 */
#define FKI_NET_QLEN 4096
#define FKI_NET_MAX_MTU 9000
#define FKI_NET_MAX_FRAME (FKI_NET_MAX_MTU + ETH_HLEN + 4)
static struct net_device *fki_netdev;
static struct sk_buff_head fki_net_rxq;	/* Linux -> foreign */
static atomic_t fki_net_notified;

static netdev_tx_t fki_net_xmit(struct sk_buff *skb, struct net_device *dev)
{
	if (skb_queue_len(&fki_net_rxq) >= FKI_NET_QLEN) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += skb->len;
	skb_queue_tail(&fki_net_rxq, skb);
	if (atomic_xchg(&fki_net_notified, 1) == 0)
		fki_event_raise(FKI_EVENT_NET);
	return NETDEV_TX_OK;
}

static int fki_net_up(struct net_device *dev) { netif_start_queue(dev); return 0; }
static int fki_net_down(struct net_device *dev) { netif_stop_queue(dev); return 0; }

static const struct net_device_ops fki_net_ops = {
	.ndo_open = fki_net_up,
	.ndo_stop = fki_net_down,
	.ndo_start_xmit = fki_net_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

struct fki_net_io { const void *in; void *out; unsigned long len; long result; };

static void fki_net_send_body(void *p)
{
	struct fki_net_io *io = p;
	struct sk_buff *skb;

	io->result = -ENODEV;
	if (!fki_netdev || io->len < ETH_HLEN || io->len > FKI_NET_MAX_FRAME)
		return;
	skb = netdev_alloc_skb(fki_netdev, io->len + NET_IP_ALIGN);
	if (!skb) {
		fki_netdev->stats.rx_dropped++;
		io->result = -ENOMEM;
		return;
	}
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, io->in, io->len);
	skb->protocol = eth_type_trans(skb, fki_netdev);
	skb->ip_summed = CHECKSUM_UNNECESSARY;
	fki_netdev->stats.rx_packets++;
	fki_netdev->stats.rx_bytes += io->len;
	local_irq_enable();	/* netif_rx re-enables bottom halves, which must not happen with interrupts off */
	netif_rx(skb);
	local_irq_disable();
	io->result = io->len;
}

long fki_net_send(const void *frame, unsigned long len)
{
	struct fki_net_io io = { .in = frame, .len = len };

	fki_linux_runs(fki_net_send_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_send);

/*
 * Unpack and deliver a batch of Ethernet frames ([u32 length, bytes...] 4-byte aligned) in one host transition.
 * Runs netif_rx() under a single BH-disabled burst so Linux processes the whole batch in one softirq pass.
 * Returns number of frames delivered, or -ENODEV.
 */
static void fki_net_send_batch_body(void *p)
{
	struct fki_net_io *io = p;
	unsigned long off = 0;
	long sent = 0;

	if (!fki_netdev) {
		io->result = -ENODEV;
		return;
	}
	local_irq_enable();
	local_bh_disable();
	while (off + 4 <= io->len) {
		u32 flen;
		struct sk_buff *skb;

		memcpy(&flen, (const u8 *)io->in + off, 4);
		off += 4;
		if (flen < ETH_HLEN || flen > FKI_NET_MAX_FRAME || off + flen > io->len)
			break;
		skb = netdev_alloc_skb(fki_netdev, flen + NET_IP_ALIGN);
		if (!skb) {
			fki_netdev->stats.rx_dropped++;
			off = (off + flen + 3UL) & ~3UL;
			continue;
		}
		skb_reserve(skb, NET_IP_ALIGN);
		skb_put_data(skb, (const u8 *)io->in + off, flen);
		skb->protocol = eth_type_trans(skb, fki_netdev);
		skb->ip_summed = CHECKSUM_UNNECESSARY;
		fki_netdev->stats.rx_packets++;
		fki_netdev->stats.rx_bytes += flen;
		netif_rx(skb);
		sent++;
		off = (off + flen + 3UL) & ~3UL;
	}
	local_bh_enable();
	local_irq_disable();
	io->result = sent;
}

long fki_net_send_batch(const void *buf, unsigned long len)
{
	struct fki_net_io io = { .in = buf, .len = len };

	fki_linux_runs(fki_net_send_batch_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_send_batch);

/* The foreign kernel took the last frame: the next one raises its event again, as does one that came meanwhile. */
static void fki_net_rearm(void)
{
	if (!skb_queue_empty(&fki_net_rxq))
		return;
	atomic_set(&fki_net_notified, 0);
	smp_mb();
	if (!skb_queue_empty(&fki_net_rxq) && atomic_xchg(&fki_net_notified, 1) == 0)
		fki_event_raise(FKI_EVENT_NET);
}

static void fki_net_recv_body(void *p)
{
	struct fki_net_io *io = p;
	struct sk_buff *skb = skb_dequeue(&fki_net_rxq);

	fki_net_rearm();
	io->result = 0;
	if (!skb)
		return;
	if (skb->len > io->len) {
		io->result = -EMSGSIZE;
	} else if (skb_copy_bits(skb, 0, io->out, skb->len) == 0) {
		io->result = skb->len;
	} else {
		io->result = -EIO;
	}
	dev_consume_skb_any(skb);
}

long fki_net_recv(void *buf, unsigned long len)
{
	struct fki_net_io io = { .out = buf, .len = len };

	fki_linux_runs(fki_net_recv_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_recv);

/*
 * Pack up to 64 queued frames into buf in one host transition.
 * Record format: u32 length followed by `length` bytes, padded to a 4-byte boundary.
 * Returns total bytes written into buf, or 0 if no frame waits.
 */
static void fki_net_recv_batch_body(void *p)
{
	struct fki_net_io *io = p;
	unsigned long done = 0;
	unsigned int count = 0;
	const unsigned long max_frame = FKI_NET_MAX_FRAME + 64;

	while (count < 64 && done + 4 + max_frame <= io->len) {
		struct sk_buff *skb = skb_dequeue(&fki_net_rxq);

		if (!skb) {
			atomic_set(&fki_net_notified, 0);
			smp_mb();
			skb = skb_dequeue(&fki_net_rxq);
			if (!skb)
				break;
			atomic_set(&fki_net_notified, 1);
		}
		if (skb->len <= max_frame && done + 4 + skb->len <= io->len) {
			u32 flen = skb->len;
			u8 *dst = (u8 *)io->out + done;

			memcpy(dst, &flen, 4);
			if (skb_copy_bits(skb, 0, dst + 4, flen) == 0) {
				done += (4 + (unsigned long)flen + 3UL) & ~3UL;
				count++;
			}
		}
		dev_consume_skb_any(skb);
	}
	fki_net_rearm();
	io->result = (long)done;
}

long fki_net_recv_batch(void *buf, unsigned long len)
{
	struct fki_net_io io = { .out = buf, .len = len };

	fki_linux_runs(fki_net_recv_batch_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_recv_batch);

long fki_net_pending(void)
{
	return skb_queue_len(&fki_net_rxq);
}
EXPORT_SYMBOL(fki_net_pending);

/* ---- host file backing store ---- */

void *fki_file_open(const char *path, int writable, fki_u64 *size)
{
	struct file *f = filp_open(path, (writable ? O_RDWR : O_RDONLY) | O_LARGEFILE, 0);

	if (IS_ERR(f))
		return NULL;
	if (size)	/* the mapping's host: a block device's own size (a device node's inode says 0) */
		*size = i_size_read(f->f_mapping->host);
	return f;
}
EXPORT_SYMBOL(fki_file_open);

#define FKI_FILE_CHUNK (512UL << 10)
#define FKI_FILE_POOL  16

static void *fki_file_pool[FKI_FILE_POOL];
static unsigned long fki_file_pool_free;
static DEFINE_RAW_SPINLOCK(fki_file_pool_lock);

static void *fki_bounce_get(unsigned long len, int *slot_out)
{
	unsigned long flags;
	int slot = -1;

	*slot_out = -1;
	if (len <= FKI_FILE_CHUNK) {
		raw_spin_lock_irqsave(&fki_file_pool_lock, flags);
		if (fki_file_pool_free) {
			slot = __ffs(fki_file_pool_free);
			fki_file_pool_free &= ~(1UL << slot);
		}
		raw_spin_unlock_irqrestore(&fki_file_pool_lock, flags);
		if (slot >= 0) {
			*slot_out = slot;
			return fki_file_pool[slot];
		}
	}
	return kvmalloc(min(len, FKI_FILE_CHUNK), GFP_KERNEL);
}

static void fki_bounce_put(void *bounce, int slot)
{
	unsigned long flags;

	if (slot >= 0) {
		raw_spin_lock_irqsave(&fki_file_pool_lock, flags);
		fki_file_pool_free |= (1UL << slot);
		raw_spin_unlock_irqrestore(&fki_file_pool_lock, flags);
	} else if (bounce) {
		kvfree(bounce);
	}
}

static long fki_file_rw_body(void *file, int write, void *buf, unsigned long len, fki_u64 off);
struct fki_file_args { void *file; int write; void *buf; unsigned long len; fki_u64 off; long ret; };
static void fki_file_rw_thunk(void *p)
{
	struct fki_file_args *a = p;
	a->ret = fki_file_rw_body(a->file, a->write, a->buf, a->len, a->off);
}

long fki_file_rw(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	struct fki_file_args a = { file, write, buf, len, off, -EIO };

	if (!file || (write && !(((struct file *)file)->f_mode & FMODE_WRITE)))
		return -EBADF;		/* (a file opened to read: kernel_write() says so with a WARN) */
	fki_linux_runs(fki_file_rw_thunk, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_rw);

static long fki_file_rw_body(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	struct file *f = file;
	unsigned long done = 0;
	long ret = 0;
	int slot = -1;
	void *bounce;

	local_irq_enable();
	preempt_enable();
	bounce = fki_bounce_get(min(len, FKI_FILE_CHUNK), &slot);
	if (!bounce)
		ret = -ENOMEM;
	while (bounce && done < len) {
		unsigned long n = min(len - done, FKI_FILE_CHUNK);
		loff_t pos = off + done;
		ssize_t r;

		if (write) {
			preempt_disable(); local_irq_disable();
			memcpy(bounce, (char *)buf + done, n);
			local_irq_enable(); preempt_enable();
			r = kernel_write(f, bounce, n, &pos);
		} else {
			r = kernel_read(f, bounce, n, &pos);
			if (r > 0) {
				preempt_disable(); local_irq_disable();
				memcpy((char *)buf + done, bounce, r);
				local_irq_enable(); preempt_enable();
			}
		}
		if (r < 0) {
			ret = r;
			break;
		}
		done += r;
		if ((unsigned long)r < n)
			break;
	}
	fki_bounce_put(bounce, slot);
	preempt_disable();
	local_irq_disable();
	return ret < 0 && !done ? ret : (long)done;
}

static struct workqueue_struct *fki_disk_wq;

/* The arguments are on the foreign stack: read before Linux runs and written after, with IRQs and preemption off. */
static void fki_file_sync_thunk(void *p)
{
	struct fki_file_args *a = p;
	struct file *f = a->file;
	long ret;

	local_irq_enable();
	preempt_enable();
	if (fki_disk_wq)
		flush_workqueue(fki_disk_wq);
	ret = vfs_fsync(f, 0);
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

long fki_file_sync(void *file)
{
	struct fki_file_args a = { .file = file, .ret = -EIO };

	if (!file)
		return -EBADF;
	fki_linux_runs(fki_file_sync_thunk, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_sync);

static struct file *fki_sync_behind_file;

static void fki_sync_behind_fn(struct work_struct *w)
{
	int ret = vfs_fsync(READ_ONCE(fki_sync_behind_file), 0);

	if (ret)
		pr_err_ratelimited("fki: a queued fsync failed (%d)\n", ret);
}
static DECLARE_WORK(fki_sync_behind_work, fki_sync_behind_fn);

long fki_file_sync_behind(void *file)
{
	if (!file)
		return -EBADF;
	if (!fki_disk_wq)
		return fki_file_sync(file);
	WRITE_ONCE(fki_sync_behind_file, file);
	fki_queue_work(fki_disk_wq, &fki_sync_behind_work);	/* one still queued has not started: it covers this one too */
	return 0;
}
EXPORT_SYMBOL(fki_file_sync_behind);

static void fki_file_discard_thunk(void *p)
{
	struct fki_file_args *a = p;
	struct file *f = a->file;
	loff_t off = (loff_t)a->off;
	loff_t len = (loff_t)a->len;
	long ret;

	local_irq_enable();
	preempt_enable();
	if (fki_disk_wq)
		flush_workqueue(fki_disk_wq);
	ret = vfs_fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
	if (ret == -ENOSYS || ret == -EROFS)
		ret = -EOPNOTSUPP;
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

long fki_file_discard(void *file, fki_u64 off, unsigned long len)
{
	struct fki_file_args a = { .file = file, .off = off, .len = len, .ret = -EIO };

	if (!file || !(((struct file *)file)->f_mode & FMODE_WRITE))
		return -EOPNOTSUPP;
	if (!len)
		return 0;
	fki_linux_runs(fki_file_discard_thunk, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_discard);

/* ---- async zero-copy scatter-gather disk I/O (workqueue + completion ring) ---- */

#define FKI_DISK_QUEUE_DEPTH 64
#define FKI_DISK_CQ_SIZE     128	/* power of two */

struct fki_disk_req {
	struct work_struct work;
	struct file *file;
	int op;		/* FKI_DISK_* */
	int slot;
	fki_u64 off;
	fki_u64 tag;
	unsigned int nsegs;
	size_t total;
	ssize_t nowait_res;
	struct kvec kvec[FKI_DISK_MAX_SEGS];
};

static struct fki_disk_req fki_disk_pool[FKI_DISK_QUEUE_DEPTH];
static u64 fki_disk_free_mask = ~0ULL;
static DEFINE_RAW_SPINLOCK(fki_disk_pool_lock);
static atomic_t fki_disk_writes_inflight;

static struct fki_disk_cqe fki_disk_cq[FKI_DISK_CQ_SIZE];
static u32 fki_disk_cq_head, fki_disk_cq_tail;
static DEFINE_RAW_SPINLOCK(fki_disk_cq_lock);
static atomic_t fki_disk_notified;

static void fki_disk_nowait_thunk(void *p)
{
	struct fki_disk_req *req = p;
	struct iov_iter iter;
	loff_t pos = (loff_t)req->off;

	local_irq_enable();
	preempt_enable();
	iov_iter_kvec(&iter, ITER_DEST, req->kvec, req->nsegs, req->total);
	req->nowait_res = vfs_iter_read(req->file, &iter, &pos, RWF_NOWAIT);
	preempt_disable();
	local_irq_disable();
}

static void fki_disk_work_fn(struct work_struct *w)
{
	struct fki_disk_req *req = container_of(w, struct fki_disk_req, work);
	struct iov_iter iter;
	loff_t pos = (loff_t)req->off;
	ssize_t res;
	unsigned long flags;
	fki_u64 tag = req->tag;
	int slot = req->slot;

	switch (req->op) {
	case FKI_DISK_SYNC:
		res = vfs_fsync(req->file, 0);
		break;
	case FKI_DISK_DISCARD:
		res = vfs_fallocate(req->file, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, pos, (loff_t)req->total);
		if (res == -ENOSYS || res == -EROFS)
			res = -EOPNOTSUPP;
		break;
	case FKI_DISK_WRITE:
		iov_iter_kvec(&iter, ITER_SOURCE, req->kvec, req->nsegs, req->total);
		file_start_write(req->file);
		res = vfs_iter_write(req->file, &iter, &pos, 0);
		file_end_write(req->file);
		atomic_dec(&fki_disk_writes_inflight);
		break;
	default:
		iov_iter_kvec(&iter, ITER_DEST, req->kvec, req->nsegs, req->total);
		res = vfs_iter_read(req->file, &iter, &pos, 0);
		break;
	}

	raw_spin_lock_irqsave(&fki_disk_cq_lock, flags);
	if (fki_disk_cq_head - fki_disk_cq_tail < FKI_DISK_CQ_SIZE) {
		struct fki_disk_cqe *c = &fki_disk_cq[fki_disk_cq_head & (FKI_DISK_CQ_SIZE - 1)];

		c->tag = tag;
		c->result = (long)res;
		fki_disk_cq_head++;
	}
	raw_spin_unlock_irqrestore(&fki_disk_cq_lock, flags);

	raw_spin_lock_irqsave(&fki_disk_pool_lock, flags);
	fki_disk_free_mask |= (1ULL << slot);
	raw_spin_unlock_irqrestore(&fki_disk_pool_lock, flags);

	if (atomic_xchg(&fki_disk_notified, 1) == 0)
		fki_event_raise(FKI_EVENT_DISK);
}

long fki_disk_submit(void *file, int op, fki_u64 off, fki_u64 tag,
		     const struct fki_disk_seg *segs, unsigned int nsegs)
{
	struct file *f = file;
	struct fki_disk_req *req;
	unsigned long flags;
	size_t total = 0;
	unsigned int i;
	int slot;

	if (!fki_disk_wq)
		return -EOPNOTSUPP;
	if (op < FKI_DISK_READ || op > FKI_DISK_DISCARD)
		return -EINVAL;
	if (!f || (op != FKI_DISK_READ && !(f->f_mode & FMODE_WRITE)))
		return -EBADF;
	if (op == FKI_DISK_SYNC ? nsegs != 0 : (!segs || !nsegs || nsegs > FKI_DISK_MAX_SEGS))
		return -EINVAL;
	if (op == FKI_DISK_DISCARD && nsegs != 1)
		return -EINVAL;

	raw_spin_lock_irqsave(&fki_disk_pool_lock, flags);
	if (!fki_disk_free_mask) {
		raw_spin_unlock_irqrestore(&fki_disk_pool_lock, flags);
		return -EAGAIN;
	}
	slot = __ffs64(fki_disk_free_mask);
	fki_disk_free_mask &= ~(1ULL << slot);
	raw_spin_unlock_irqrestore(&fki_disk_pool_lock, flags);

	req = &fki_disk_pool[slot];
	req->file = f;
	req->op = op;
	req->slot = slot;
	req->off = off;
	req->tag = tag;
	req->nsegs = nsegs;
	for (i = 0; i < nsegs; i++) {
		req->kvec[i].iov_base = segs[i].host_va;
		req->kvec[i].iov_len = segs[i].len;
		total += segs[i].len;
	}
	req->total = total;
	/*
	 * Fast path: try an inline zero-copy RWF_NOWAIT read directly from the Linux page cache
	 * when no async writes are in flight. Page-cache hits complete in ~1 us without kworker/IPI
	 * hops (returns 1); cold NVMe misses (-EAGAIN) and everything else fall through to fki_disk_wq.
	 */
	if (op == FKI_DISK_READ && atomic_read(&fki_disk_writes_inflight) == 0) {
		req->nowait_res = -EAGAIN;
		fki_linux_runs(fki_disk_nowait_thunk, req);
		if (req->nowait_res == (ssize_t)total) {
			raw_spin_lock_irqsave(&fki_disk_pool_lock, flags);
			fki_disk_free_mask |= (1ULL << slot);
			raw_spin_unlock_irqrestore(&fki_disk_pool_lock, flags);
			return 1;
		}
	}
	if (op == FKI_DISK_WRITE)
		atomic_inc(&fki_disk_writes_inflight);
	INIT_WORK(&req->work, fki_disk_work_fn);
	fki_queue_work(fki_disk_wq, &req->work);
	return 0;
}
EXPORT_SYMBOL(fki_disk_submit);

unsigned int fki_disk_poll(struct fki_disk_cqe *out, unsigned int max)
{
	unsigned long flags;
	unsigned int n = 0;

	if (!out || !max)
		return 0;
	raw_spin_lock_irqsave(&fki_disk_cq_lock, flags);
	while (n < max && fki_disk_cq_tail != fki_disk_cq_head) {
		out[n++] = fki_disk_cq[fki_disk_cq_tail & (FKI_DISK_CQ_SIZE - 1)];
		fki_disk_cq_tail++;
	}
	if (fki_disk_cq_tail == fki_disk_cq_head)
		atomic_set(&fki_disk_notified, 0);
	raw_spin_unlock_irqrestore(&fki_disk_cq_lock, flags);
	return n;
}
EXPORT_SYMBOL(fki_disk_poll);

/* Wait for queued I/O to finish; its completions stay queued for the foreign kernel's next fki_disk_poll(). */
void fki_disk_drain(void)
{
	if (fki_disk_wq)
		flush_workqueue(fki_disk_wq);
}
EXPORT_SYMBOL(fki_disk_drain);

/* As fki_disk_drain(), then forget the completions: the run has ended, and the next one's tags start over. */
void fki_disk_reset(void)
{
	unsigned long flags;

	fki_disk_drain();
	atomic_set(&fki_disk_writes_inflight, 0);
	raw_spin_lock_irqsave(&fki_disk_cq_lock, flags);
	fki_disk_cq_head = fki_disk_cq_tail = 0;
	atomic_set(&fki_disk_notified, 0);
	raw_spin_unlock_irqrestore(&fki_disk_cq_lock, flags);
}
EXPORT_SYMBOL(fki_disk_reset);

long fki_file_pread(void *file, void *buf, unsigned long len, fki_u64 off)
{
	loff_t pos = off;

	if (!file)
		return -EBADF;
	return kernel_read(file, buf, len, &pos);
}
EXPORT_SYMBOL(fki_file_pread);

long fki_file_pwrite(void *file, const void *buf, unsigned long len, fki_u64 off)
{
	loff_t pos = off;

	if (!file || !(((struct file *)file)->f_mode & FMODE_WRITE))
		return -EBADF;
	return kernel_write(file, buf, len, &pos);
}
EXPORT_SYMBOL(fki_file_pwrite);

void fki_file_close(void *file)
{
	if (file)
		filp_close(file, NULL);
}
EXPORT_SYMBOL(fki_file_close);

/* ---- in-memory input device (/dev/xnu-input) ---- */
#define FKI_INPUT_RING (1U << 16)	/* 64 KiB = 8192 8-byte evdev records */
static u8 fki_input_buf[FKI_INPUT_RING];
static u32 fki_input_head, fki_input_tail;
static DEFINE_RAW_SPINLOCK(fki_input_lock);

static ssize_t fki_input_dev_write(struct file *f, const char __user *buf, size_t len, loff_t *off)
{
	unsigned long flags;
	u8 tmp[512];
	size_t done = 0;
	bool was_empty = false;

	len &= ~7UL;	/* whole 8-byte evdev records only */
	if (!len)
		return 0;
	while (done < len) {
		size_t chunk = min_t(size_t, len - done, sizeof(tmp)) & ~7UL;
		u32 used, room, take, o, first;

		if (copy_from_user(tmp, buf + done, chunk))
			return done ? (ssize_t)done : -EFAULT;
		raw_spin_lock_irqsave(&fki_input_lock, flags);
		used = fki_input_head - fki_input_tail;
		if (used == 0)
			was_empty = true;
		room = FKI_INPUT_RING - used;
		if (chunk > room) {
			/* drop oldest whole records so input never blocks a viewer */
			u32 drop = (u32)(chunk - room);
			fki_input_tail += (drop + 7u) & ~7u;
		}
		take = (u32)chunk;
		o = fki_input_head & (FKI_INPUT_RING - 1);
		first = min(take, FKI_INPUT_RING - o);
		memcpy(fki_input_buf + o, tmp, first);
		if (take > first)
			memcpy(fki_input_buf, tmp + first, take - first);
		fki_input_head += take;
		raw_spin_unlock_irqrestore(&fki_input_lock, flags);
		done += chunk;
	}
	if (was_empty)
		fki_event_raise(FKI_EVENT_INPUT);
	return (ssize_t)done;
}

static const struct file_operations fki_input_fops = {
	.owner = THIS_MODULE,
	.write = fki_input_dev_write,
	.llseek = noop_llseek,
};

static struct miscdevice fki_input_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-input",
	.fops = &fki_input_fops,
	.mode = 0600,
};

long fki_input_read(void *buf, unsigned long len)
{
	unsigned long flags;
	u32 avail, take, o, first;

	len &= ~7UL;
	if (!buf || !len)
		return 0;
	raw_spin_lock_irqsave(&fki_input_lock, flags);
	avail = fki_input_head - fki_input_tail;
	take = min_t(u32, avail, (u32)len) & ~7u;
	if (take) {
		o = fki_input_tail & (FKI_INPUT_RING - 1);
		first = min(take, FKI_INPUT_RING - o);
		memcpy(buf, fki_input_buf + o, first);
		if (take > first)
			memcpy((u8 *)buf + first, fki_input_buf, take - first);
		fki_input_tail += take;
	}
	raw_spin_unlock_irqrestore(&fki_input_lock, flags);
	return (long)take;
}
EXPORT_SYMBOL(fki_input_read);

/* ---- module init / exit ---- */

/* ---- host suspend/resume (s2idle) coordination ---- */

static DEFINE_MUTEX(fki_pm_lock);
static int (*fki_pm_on_suspend)(void);
static void (*fki_pm_on_resume)(void);
static bool fki_pm_paused;	/* parked by the parameter "pause", not for a host suspend */
static atomic_t fki_pm_quiesce;
static atomic_t fki_pm_parked;
static DECLARE_WAIT_QUEUE_HEAD(fki_pm_resume_wq);

static void fki_pm_park_body(void *p)
{
	int cpu = raw_smp_processor_id();
	unsigned long saved = fki_arch_pm_save();

	(void)p;
	local_irq_enable();
	preempt_enable();
	atomic_inc(&fki_pm_parked);
	/*
	 * fki_arch_linux_runs() keeps the task here with migrate_disable(), and taking a CPU down waits until no task
	 * is pinned to it (balance_hotplug_wait()): a deep suspend (PSCI SYSTEM_SUSPEND), which takes every secondary
	 * CPU down, would hang on the parked CPUs. Drop the pin for the sleep. A sleeping task is left alone when its
	 * CPU goes down, and the task wakes only after PM_POST_SUSPEND, with the CPUs back up, so it wakes on this CPU.
	 */
	migrate_enable();
	/*
	 * TASK_IDLE: no signal ends the wait (the loading task cannot take one inside a foreign kernel's call, so an
	 * interruptible wait would spin on a pending one) and the hung-task check leaves it alone. TASK_FREEZABLE: the
	 * freezer counts the task frozen while it sleeps here, so freeze_processes() does not wait for it.
	 */
	wait_event_state(fki_pm_resume_wq, !atomic_read(&fki_pm_quiesce), (TASK_IDLE | TASK_FREEZABLE));
	/*
	 * The foreign kernel's per-CPU state is this CPU's. Had the task woken while the CPU was down, the scheduler
	 * would have moved it and widened its affinity: put it back before going on.
	 */
	if (raw_smp_processor_id() != cpu || !cpumask_equal(current->cpus_ptr, cpumask_of(cpu)))
		WARN_ONCE(set_cpus_allowed_ptr(current, cpumask_of(cpu)), "fki: cannot return to CPU %d after suspend\n",
			  cpu);
	migrate_disable();
	WARN_ON_ONCE(raw_smp_processor_id() != cpu);
	atomic_dec(&fki_pm_parked);
	preempt_disable();
	local_irq_disable();
	fki_arch_pm_restore(saved);
}

void fki_pm_park_cpu(void)
{
	fki_linux_runs(fki_pm_park_body, NULL);
}
EXPORT_SYMBOL(fki_pm_park_cpu);

int fki_pm_parked_count(void)
{
	return atomic_read(&fki_pm_parked);
}
EXPORT_SYMBOL(fki_pm_parked_count);

void fki_pm_register(int (*on_suspend)(void), void (*on_resume)(void))
{
	mutex_lock(&fki_pm_lock);
	fki_pm_on_suspend = on_suspend;
	fki_pm_on_resume = on_resume;
	mutex_unlock(&fki_pm_lock);
}
EXPORT_SYMBOL(fki_pm_register);

void fki_pm_unregister(void)
{
	mutex_lock(&fki_pm_lock);
	fki_pm_on_suspend = NULL;
	fki_pm_on_resume = NULL;
	fki_pm_paused = false;
	atomic_set(&fki_pm_quiesce, 0);
	wake_up_all(&fki_pm_resume_wq);
	mutex_unlock(&fki_pm_lock);
}
EXPORT_SYMBOL(fki_pm_unregister);

/* Both under fki_pm_lock */
static int fki_pm_park_all(void)
{
	int err;

	if (!fki_pm_on_suspend)
		return 0;
	/* Ensure any CPUs waking from a prior resume have exited fki_pm_park_body. */
	for (int t = 0; atomic_read(&fki_pm_parked) > 0 && t < 200; t++)
		msleep(5);
	atomic_set(&fki_pm_quiesce, 1);
	err = fki_pm_on_suspend();
	if (err) {
		atomic_set(&fki_pm_quiesce, 0);
		wake_up_all(&fki_pm_resume_wq);
	}
	return err;
}

static void fki_pm_unpark_all(void)
{
	if (fki_pm_on_resume)
		fki_pm_on_resume();
	atomic_set(&fki_pm_quiesce, 0);
	wake_up_all(&fki_pm_resume_wq);
}

/* The parameter "pause": 1 parks the foreign kernel's CPUs and leaves Linux running, 0 lets them go on */
static int fki_pause_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int err = kstrtobool(val, &on);

	if (err)
		return err;
	mutex_lock(&fki_pm_lock);
	if (on && !fki_pm_on_suspend) {
		err = -ENODEV;	/* no foreign kernel runs */
	} else if (on && !fki_pm_paused) {
		err = fki_pm_park_all();
		fki_pm_paused = !err;
	} else if (!on && fki_pm_paused) {
		fki_pm_paused = false;
		fki_pm_unpark_all();
	}
	mutex_unlock(&fki_pm_lock);
	return err;
}
static const struct kernel_param_ops fki_pause_ops = { .set = fki_pause_set, .get = param_get_bool };
module_param_cb(pause, &fki_pause_ops, &fki_pm_paused, 0644);

static void fki_sleep_work_fn(struct work_struct *work)
{
	char *env[] = { "FKI_EVENT=sleep", NULL };
	int err = kobject_uevent_env(&THIS_MODULE->mkobj.kobj, KOBJ_CHANGE, env);

	if (err)
		pr_err("fki: the sleep request reached nobody: %d\n", err);
}
static DECLARE_WORK(fki_sleep_work, fki_sleep_work_fn);

void fki_sleep_request(void)
{
	fki_queue_work(NULL, &fki_sleep_work);
}
EXPORT_SYMBOL(fki_sleep_request);

static int fki_pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	int err = 0;

	(void)nb;
	(void)data;
	switch (action) {
	case PM_SUSPEND_PREPARE:
		mutex_lock(&fki_pm_lock);
		if (!fki_pm_paused)	/* paused: its CPUs are parked already, and stay so after the resume */
			err = fki_pm_park_all();
		mutex_unlock(&fki_pm_lock);
		return err ? notifier_from_errno(err) : NOTIFY_DONE;
	case PM_POST_SUSPEND:
		mutex_lock(&fki_pm_lock);
		if (!fki_pm_paused)
			fki_pm_unpark_all();
		mutex_unlock(&fki_pm_lock);
		return NOTIFY_DONE;
	case PM_HIBERNATION_PREPARE:
		mutex_lock(&fki_pm_lock);
		if (fki_pm_on_suspend) {
			pr_warn("fki: refusing hibernation while hosted kernel is running (stop xnulinux first)\n");
			err = -EBUSY;
		}
		mutex_unlock(&fki_pm_lock);
		return err ? notifier_from_errno(err) : NOTIFY_DONE;
	default:
		return NOTIFY_DONE;
	}
}

static struct notifier_block fki_pm_nb = {
	.notifier_call = fki_pm_notify,
};

static int __init fki_init(void)
{
	struct net_device *dev;
	int err, cpu;

	for_each_possible_cpu(cpu)
		INIT_CSD(per_cpu_ptr(&fki_kick_csd, cpu), fki_kick_fn, NULL);
	for (int i = 0; i < FKI_FILE_POOL; i++) {
		fki_file_pool[i] = kvmalloc(FKI_FILE_CHUNK, GFP_KERNEL);
		if (fki_file_pool[i])
			fki_file_pool_free |= (1UL << i);
	}
	fki_disk_wq = alloc_workqueue("fki-disk", WQ_UNBOUND | WQ_HIGHPRI, 32);
	if (!fki_disk_wq)
		pr_warn("fki: no async disk workqueue; falling back to sync disk I/O\n");
	err = fki_arch_init();
	if (err) {
		if (fki_disk_wq) {
			destroy_workqueue(fki_disk_wq);
			fki_disk_wq = NULL;
		}
		return err;
	}
	err = fki_chan_init();
	if (err) {
		pr_err("fki: no byte channels (%d)\n", err);
		if (fki_disk_wq) {
			destroy_workqueue(fki_disk_wq);
			fki_disk_wq = NULL;
		}
		fki_arch_exit();
		return err;
	}
	err = fki_shm_init();
	if (err) {
		pr_err("fki: no /dev/xnu-shm (%d)\n", err);
		fki_chan_exit();
		fki_arch_exit();
		return err;
	}
	skb_queue_head_init(&fki_net_rxq);
	err = fki_hostcall_init();
	if (err)
		pr_warn("fki: no /dev/xnu-hostcall (%d)\n", err);
	err = fki_fb_init();
	if (err)
		pr_warn("fki: no /dev/xnu-fb (%d)\n", err);
	fki_power_init();
	fki_sensors_init();
	err = misc_register(&fki_input_dev);
	if (err) {
		fki_input_dev.this_device = NULL;
		pr_warn("fki: no /dev/xnu-input (%d)\n", err);
	}
	dev = alloc_etherdev(0);
	if (!dev)
		return 0;	/* no link; the rest of fki still works */
	strscpy(dev->name, "xnu0", IFNAMSIZ);
	dev->netdev_ops = &fki_net_ops;
	eth_hw_addr_random(dev);
	dev->min_mtu = 68;
	dev->max_mtu = FKI_NET_MAX_MTU;
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		pr_warn("fki: no xnu0 link (%d)\n", err);
		return 0;
	}
	fki_netdev = dev;
	register_pm_notifier(&fki_pm_nb);
	return 0;
}

static void __exit fki_exit(void)
{
	unregister_pm_notifier(&fki_pm_nb);
	cancel_work_sync(&fki_sleep_work);
	if (fki_input_dev.this_device) {
		misc_deregister(&fki_input_dev);
		fki_input_dev.this_device = NULL;
	}
	fki_sensors_exit();
	fki_power_exit();
	fki_fb_exit();
	fki_hostcall_exit();
	fki_shm_exit();
	fki_chan_exit();
	if (fki_netdev) {
		unregister_netdev(fki_netdev);
		free_netdev(fki_netdev);
		fki_netdev = NULL;
	}
	skb_queue_purge(&fki_net_rxq);
	if (fki_disk_wq) {
		destroy_workqueue(fki_disk_wq);
		fki_disk_wq = NULL;
	}
	for (int i = 0; i < FKI_FILE_POOL; i++) {
		kvfree(fki_file_pool[i]);
		fki_file_pool[i] = NULL;
	}
	fki_file_pool_free = 0;
	fki_arch_exit();
}
module_init(fki_init);
module_exit(fki_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Foreign kernel interface v1");

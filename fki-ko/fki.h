/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Foreign kernel interface (FKI), version 6.
 *
 * The only interface between Linux and a foreign-kernel module. It is
 * semantic and shaped like a hypervisor interface: plain integer types and
 * opaque handles, no Linux structure crosses it. A foreign module includes
 * this header only.
 */
#ifndef _LINUX_FKI_H
#define _LINUX_FKI_H

#define FKI_VERSION 6

#ifndef __KERNEL__
#include <stdint.h>
typedef uint64_t fki_u64;
#else
#include <linux/types.h>
typedef u64 fki_u64;
#endif

/* Host capability bits returned by fki_caps(). */
#define FKI_CAP_EL0         (1UL << 0)	/* hosted kernel runs at EL0 */
#define FKI_CAP_HIGH_WINDOW (1UL << 1)	/* host manages TTBR1 high window */
#define FKI_CAP_PAC         (1UL << 2)	/* per-context PAC keys supported */
#define FKI_CAP_EXEC_ONLY   (1UL << 3)	/* execute-only (--x) user mappings supported */

/* Page mapping protection bits for fki_high_map() and fki_as_map(). */
#define FKI_PROT_READ       (1 << 0)
#define FKI_PROT_WRITE      (1 << 1)
#define FKI_PROT_EXEC       (1 << 2)

/* Physically contiguous memory, mapped contiguously and executable. */
struct fki_region {
	void *va;
	fki_u64 pa;
	fki_u64 size;
	void *handle;
};

/* Pointer authentication keys (each 128 bits: lo, hi). */
struct fki_pac_keys {
	fki_u64 ia[2], ib[2], da[2], db[2], ga[2];
	fki_u64 sctlr_en;	/* SCTLR_EL1 EnIA|EnIB|EnDA|EnDB bits */
};

/* User-context register state and stop info (FKI_CAP_EL0 hosts). */
struct fki_utcb_regs {
	fki_u64 x[31];
	fki_u64 sp, pc, pstate, tpidr, tpidrro;
};

enum {
	FKI_STOP_SYSCALL   = 1,
	FKI_STOP_PAGEFAULT = 2,
	FKI_STOP_EXCEPTION = 3,
	FKI_STOP_INTERRUPT = 4,
};

struct fki_utcb_stop {
	int kind;
	fki_u64 fault_addr, fault_ip, esr;
};

#ifdef __cplusplus
extern "C" {
#endif
int fki_version(void);
unsigned long fki_caps(void);
int fki_cpu_id(void);
void fki_log(const char *s, unsigned long len);
void fki_log_alert(const char *s, unsigned long len);	/* KERN_ALERT: on the console even when it is quiet */
int fki_region_alloc(unsigned long size, struct fki_region *r);
void fki_region_free(struct fki_region *r);
/* A named blob from the firmware search path. */
int fki_blob_get(const char *name, const void **data, unsigned long *size, void **handle);
void fki_blob_put(void *handle);
/* Enter and leave a foreign context on this CPU: no preemption, no interrupts, foreign PAC keys; the FP/SIMD registers are
 * the foreign kernel's to use (the current task's state saved first). */
unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved);
void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved);
/* Swap PAC keys only (caller already in a foreign context): save current into *save, load *load. */
int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save);
fki_u64 fki_counter_frequency(void);
fki_u64 fki_counter(void);
void fki_random(void *buf, unsigned long len);
/* sleeps until Linux's generator is seeded (process context): 0, or -errno when a signal comes first */
int fki_random_wait(void);
/*
 * Physically contiguous memory with real physical addresses (for a foreign kernel whose own page tables
 * the hardware walks). va is a kernel linear-map address (RW, not executable). size rounds up to a power of two.
 */
int fki_contig_alloc(unsigned long size, struct fki_region *r);
void fki_contig_free(struct fki_region *r);
/*
 * The top foreign window: the L1 table that Linux's TTBR1 L0 entry for va points to. On a 4K, 4-level (48-bit)
 * TTBR1 host, if the top L0 entry (index 511) is empty, fki_window_l1() asks Linux to allocate and install that
 * PUD/L1 table; Linux owns the table permanently (at most one 4 KiB page) and later loads reuse it. A foreign
 * kernel may own L1 entries Linux leaves empty in that table; fki_window_set installs one (then a full TLB flush).
 */
int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa);
void fki_window_set(unsigned long long *slot, fki_u64 desc);
/*
 * Host-managed foreign kernel memory and high-window mappings (FKI_CAP_HIGH_WINDOW):
 * fki_kmem_alloc allocates backing memory (no multi-GB physical contiguity required), maps it at high_va
 * as RWX, associates synthetic physical addresses starting at pa_base, and binds the high window on all CPUs.
 * fki_high_map/unmap/flush mirror additional kernel-VA mappings backed by xpa in [pa_base, pa_base + size).
 * fki_high_map only supports new mappings or in-place same-PFN re-protection; cross-PFN replacement
 * returns -EBUSY and requires the caller to fki_high_unmap while quiescent first.
 * fki_kmem_alias maps the first size bytes of the memory a second time, at va, in the same frames and as RWX and
 * as permanent as at high_va (2 MiB aligned, apart from the first mapping, nothing else mapped there). A later
 * call with the same va and another size grows or shrinks it. Only before the foreign kernel runs.
 */
int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r);
int fki_kmem_alias(struct fki_region *r, unsigned long va, unsigned long size);
void fki_kmem_free(struct fki_region *r);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot);
void fki_high_unmap(unsigned long va, unsigned long size);
void fki_high_flush(void);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out);
void fki_high_txn_restore(void *txn);
void fki_high_txn_end(void *txn);
int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1);
void fki_icache_flush(unsigned long va, unsigned long size);
/*
 * Host-managed user address spaces and user execution contexts (FKI_CAP_EL0).
 * Passing as == NULL to fki_as_unmap() broadcasts the unmap of [va, va + size)
 * across all active user address spaces (for shared/nested page tables).
 */
void *fki_as_create(void);
void fki_as_destroy(void *as);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot);
void fki_as_unmap(void *as, unsigned long va, unsigned long size);
void fki_as_flush(void *as);
void *fki_utcb_create(void *as);
void fki_utcb_destroy(void *utcb);
int fki_utcb_set_as(void *utcb, void *as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len);
/*
 * Called from inside fki_enter() (preemption and IRQs off): let Linux run (IRQs and preemption on)
 * until the counter reaches deadline or max_ns pass, or fki_kick_cpu() is called for this CPU, then return with them off
 * again. Not at all if *wake (when given) is already nonzero: the kicker sets it before kicking.
 */
void fki_idle_until(fki_u64 counter_deadline, fki_u64 max_ns, const volatile unsigned int *wake);
/*
 * Called from inside fki_enter() while the hosted kernel is busy: let Linux take its pending interrupts and
 * reschedule if it must (RCU, other tasks on this CPU), then return with IRQs and preemption off again.
 */
void fki_yield(void);
/* The host's wall clock (UTC): seconds and nanoseconds since 1970. */
void fki_realtime(fki_u64 *sec, fki_u64 *nsec);
/*
 * A virtual Ethernet link to Linux (the netdev "xnu0"): send one frame or a packed batch (header included, no FCS);
 * receive the next frame or packed batch Linux sent (its length, 0 when none waits); how many frames wait.
 */
long fki_net_send(const void *frame, unsigned long len);
long fki_net_send_batch(const void *buf, unsigned long len);
long fki_net_recv(void *buf, unsigned long len);
long fki_net_recv_batch(void *buf, unsigned long len);
long fki_net_pending(void);
/* Keep the calling task on one CPU (the hosted kernel sees that CPU's MPIDR). */
int fki_bind_cpu(int cpu);
/* CPUs: how many are online, and a CPU's MPIDR (from ordinary Linux context) */
int fki_num_cpus(void);
int fki_cpu_mpidr(int cpu, fki_u64 *mpidr);
/* Make the foreign kernel on a CPU look at its pending work: wake its idle call, or interrupt it (interrupts may be off) */
void fki_kick_cpu(int cpu);
/*
 * A helper kernel thread bound to one CPU: fn(arg) runs until it returns or fki_thread_stop() is called;
 * fn should loop on !fki_thread_should_stop() and sleep with fki_msleep().
 */
void *fki_thread_start(int (*fn)(void *), void *arg, int cpu, const char *name);
void fki_thread_stop(void *thread);
int fki_thread_should_stop(void);
/*
 * The calling task has a fatal signal pending (SIGKILL, or a fatal signal without a handler): it is being killed, as at
 * shutdown, and its file I/O fails with -EINTR from now on. Callable with interrupts off.
 */
int fki_fatal_signal_pending(void);
/* In a helper thread: sleep until *flag is non-zero or the thread is told to stop; fki_thread_wake() wakes it (callable
 * with interrupts off, after setting the flag) */
void fki_thread_wait(const volatile unsigned long *flag);
void fki_thread_wake(void *thread);
void fki_msleep(unsigned int ms);
/*
 * Foreign kernel faults: a kernel-mode data or instruction abort whose address or faulting pc is in [lo, hi) is offered
 * to handler (far, esr, the faulting registers) before Linux's own handling; handler returns 0 when the exception should
 * return (the faulting instruction runs again, or wherever fki_regs_set_pc points it), nonzero to let Linux handle it as
 * usual. One registration at a time.
 */
unsigned long fki_regs_pc(void *regs);
unsigned long fki_regs_lr(void *regs);
unsigned long fki_regs_pstate(void *regs);	/* the interrupted PSTATE (SPSR) */
void fki_regs_set_pc(void *regs, unsigned long pc);
void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v);	/* x0..x30 */
unsigned long fki_regs_reg(void *regs, unsigned int n);			/* x0..x30 */
int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs));
void fki_fault_unregister(void);
/* Read 8 bytes of RAM by physical address (debugging: walking a foreign page table). */
fki_u64 fki_phys_peek(fki_u64 pa);
/*
 * A host file as backing store (a foreign block device's image). fki_file_open is called from ordinary Linux context
 * and returns an opaque handle (NULL on failure) and the file's size. fki_file_rw is called from inside fki_enter():
 * it lets Linux run (IRQs and preemption on) for the I/O, copies through a Linux bounce buffer to or from buf
 * (with IRQs off again), and returns the bytes moved or a negative errno.
 */
void *fki_file_open(const char *path, int writable, fki_u64 *size);
long fki_file_rw(void *file, int write, void *buf, unsigned long len, fki_u64 off);
/*
 * Async zero-copy scatter-gather disk I/O directly into Linux linear-map guest DRAM addresses
 * (workqueue-backed, raises FKI_EVENT_DISK on completion). fki_disk_drain() waits for queued I/O and keeps
 * its completions (host suspend); fki_disk_reset() also drops them: call it before freeing guest DRAM or
 * closing the backing file.
 *
 * FKI_DISK_SYNC (vfs_fsync; no segments) and FKI_DISK_DISCARD (punch a hole; one segment, only its len is read) go the
 * same way, result 0 or a negative errno: either can take seconds, and a CPU that waited for it inside a host call would
 * take no IPI meanwhile. A sync covers the writes that had completed when it was submitted, as a disk's flush does.
 */
#define FKI_DISK_READ    0
#define FKI_DISK_WRITE   1
#define FKI_DISK_SYNC    2
#define FKI_DISK_DISCARD 3
#define FKI_DISK_MAX_SEGS 32
struct fki_disk_seg {
	void *host_va;
	unsigned long len;
};
struct fki_disk_cqe {
	fki_u64 tag;
	long result;
};
long fki_disk_submit(void *file, int op, fki_u64 off, fki_u64 tag,
		     const struct fki_disk_seg *segs, unsigned int nsegs);
unsigned int fki_disk_poll(struct fki_disk_cqe *out, unsigned int max);
void fki_disk_drain(void);
void fki_disk_reset(void);
/*
 * What was written to a host file to stable storage (vfs_fsync, data and metadata); from inside fki_enter(), as
 * fki_file_rw. 0 or a negative errno (an I/O error of an earlier write-back included).
 */
long fki_file_sync(void *file);
/*
 * The same without waiting: 0 once it is queued, a failure goes to the host's log. For one file (the NVRAM image), whose
 * writer has no use for the result. fki_disk_reset() waits for it.
 */
long fki_file_sync_behind(void *file);
long fki_file_discard(void *file, fki_u64 off, unsigned long len);
void fki_file_close(void *file);
/* Read/write a host file from ordinary Linux context (not inside fki_enter()); bytes moved or -errno. */
long fki_file_pread(void *file, void *buf, unsigned long len, fki_u64 off);
long fki_file_pwrite(void *file, const void *buf, unsigned long len, fki_u64 off);
/*
 * A host call (from inside fki_enter()): len bytes at req to the Linux service reading /dev/xnu-hostcall, its reply into
 * reply (at most max bytes). Returns the reply's length or a negative errno (-ETIMEDOUT: no service answered).
 */
long fki_hostcall(const void *req, unsigned long len, void *reply, unsigned long max);
/*
 * Byte channels to Linux user processes: FKI_CHANNELS of them, numbered from 0. Each is a ring of bytes each way between
 * the foreign kernel's end and a character device (/dev/xnu-chan0, /dev/xnu-chan1: read, write and poll, blocking or
 * not; one open at a time, another is refused with -EBUSY).
 *
 * An end that opens has nothing to read: what was written to it before is dropped. Bytes written to an end that is not
 * open are refused (-EPIPE). A stream is two ends open together, and it is over when one of them closes: the other
 * reads what was written before the close and then the end of the stream (the device: 0 bytes and EPOLLHUP; the foreign
 * kernel: FKI_CHAN_HUP), and its writes are refused (-EPIPE), until it closes and opens again itself. That holds
 * whoever opens the closed end meanwhile: the new opener's writes find no room until then, so no byte of one stream is
 * read in another, and a reader that comes late still reads where its stream ended. Until the other end has been open
 * at all there is no end of the stream, only nothing to read yet.
 *
 * The foreign kernel's calls never wait: they move what fits now. From inside fki_enter() or ordinary Linux context, on
 * any CPU; the foreign kernel has one reader and one writer in a channel at a time.
 */
/*
 * The foreign kernel's framebuffer for Linux user processes: /dev/xnu-fb (fki_fb.c). read() gives struct fki_fb_info,
 * mmap (read-only, shared) the pixels, both -ENODEV until the foreign kernel has said where they are. pa: physical
 * memory outside Linux's (fki_contig_alloc's region); size is rounded up to whole pages.
 */
#define FKI_FB_MAGIC 0x62664b46u	/* "FKfb" */
#define FKI_FB_BGRA8888 1		/* 4 bytes a pixel: blue, green, red, alpha (or unused) */
#define FKI_FB_CURSOR_MAX 128
#define FKI_FB_SLOTS 8
#define FKI_FB_SLOT_STRIDE (64UL << 20)	/* mmap offset for zero-copy slot s is (s + 1) * FKI_FB_SLOT_STRIDE */
#define FKI_FB_MAX_EXTENTS 16376	/* what XnuDisplay's control words hold */
#define FKI_FB_BEAT_IOCTL 2		/* _IO('F', 2): a host program shows the surfaces themselves (see fki_fb_export_ctl) */
struct fki_fb_info {
	unsigned int magic, width, height, stride, format, reserved;
	unsigned long long size;
	unsigned long long seq;		/* incremented each time XnuDisplay completes a frame */
	unsigned long long cursor_seq;	/* incremented each time the guest cursor image changes */
	unsigned long long cursor_pos_seq;	/* incremented each time the guest cursor moves or toggles visibility */
	int cursor_x, cursor_y;		/* guest cursor top-left in framebuffer pixels */
	unsigned int cursor_visible, cursor_pad;
	int active_slot;		/* -1: legacy linear FB only; 0..FKI_FB_SLOTS-1: zero-copy IOSurface slot */
	unsigned int active_offset;	/* byte offset of plane 0 within active_slot's mmap */
	unsigned long long active_gen;	/* generation of active_slot (re-mmap slot when changed) */
};
struct fki_fb_extent {		/* XnuDisplay's FramebufferControl ranges[] */
	unsigned long long pa, len;
};
struct fki_fb_cursor_req {
	unsigned int width, height;
	int hot_x, hot_y;
	unsigned int visible, max_bytes;
	unsigned long long seq;
	unsigned long long pixels_ptr;	/* user pointer to receive width*height*4 BGRA bytes */
};
void fki_fb_export(unsigned long pa, unsigned long size, unsigned int width, unsigned int height, unsigned int stride);
/*
 * XnuDisplay's control words (struct fb_ctl in xnu.ko, FramebufferControl in XnuDisplay), at ctl in Linux's mapping of
 * the foreign kernel's memory, before the pixels: fki_fb_notify() takes the mode and the surface it names from there.
 * ioctl(FKI_FB_BEAT) counts its present_beat: while that moves, XnuDisplay names WindowServer's surfaces instead of
 * copying them into the framebuffer.
 */
void fki_fb_export_ctl(void *ctl, unsigned long size);
void fki_fb_unexport(void);
void fki_fb_notify(void);
void fki_fb_set_cursor(unsigned int width, unsigned int height, int hot_x, int hot_y, int visible, const void *bgra);
long fki_fb_surface_register(unsigned int slot, unsigned int width, unsigned int height, unsigned int stride,
			     unsigned int base_offset, const struct fki_fb_extent *extents, unsigned int nextents);
long fki_fb_surface_unregister(unsigned int slot);
long fki_fb_surface_present(unsigned int slot);
/* In-memory input queue (/dev/xnu-input): evdev 8-byte records from host viewers, event-driven. */
long fki_input_read(void *buf, unsigned long len);
#define FKI_CHANNELS 4
#define FKI_CHAN_OPEN (1U << 0)	/* the device is open */
#define FKI_CHAN_HUP  (1U << 1)	/* this end's stream is over: the device, open with it, has closed (and may be open again) */
/* The foreign kernel's end: 0, -EBUSY when it is open already, -ENODEV when there is no such channel. */
int fki_chan_open(unsigned int chan);
void fki_chan_close(unsigned int chan);
/*
 * The foreign kernel's end, open, closes and opens in one step: what it has not read is dropped and a stream that was
 * over for it is behind it, without the device finding this end closed in between (a process waiting to write to it
 * would be refused there). For an end that stays open across the device's openers, when it has read the end of a
 * stream. 0, -EBADF when the end is not open.
 */
int fki_chan_reopen(unsigned int chan);
/* Bytes moved: fewer than len when no more wait (read) or fit (write), 0 when none; or a negative errno. */
long fki_chan_read(unsigned int chan, void *buf, unsigned long len);
long fki_chan_write(unsigned int chan, const void *buf, unsigned long len);
/*
 * FKI_CHAN_* bits; into *in the bytes that wait to be read, into *out the room to write (0 while a write would not go:
 * the device is not open, or this end's stream or the device's previous one is over and not left yet).
 */
unsigned int fki_chan_state(unsigned int chan, unsigned long *in, unsigned long *out);
/*
 * Shared memory: a run of the foreign kernel's own memory that Linux processes map, from the character device
 * /dev/xnu-shm (mmap, shared). What is in it is the two sides' own; neither is told when the other writes.
 *
 * fki_shm_publish names the run: whole pages of the foreign kernel's contiguous memory at physical address pa, at most
 * FKI_SHM_MAX bytes, which the foreign kernel keeps where they are until the withdrawal. One publication at a time,
 * and the foreign kernel in one of the two calls at a time. From inside fki_enter() or ordinary Linux context. 0, -EINVAL (not whole pages, none, or too many), -EFAULT
 * (not the foreign kernel's memory), -EBUSY (one is published).
 *
 * fki_shm_withdraw ends it (nothing published: nothing happens), from ordinary Linux context: when it returns, no
 * process has the memory mapped. A mapping that was there stays and reads zeros.
 *
 * The device: a file of it maps one publication. mmap() is -ENXIO while nothing is published and -ESTALE once what the
 * file mapped is withdrawn (a new publication takes a new file). poll() says EPOLLIN when there is something this file
 * can map, EPOLLHUP once what it mapped is withdrawn; lseek(SEEK_END) gives its size in bytes.
 */
#define FKI_SHM_MAX (1UL << 20)
int fki_shm_publish(fki_u64 pa, unsigned long len);
void fki_shm_withdraw(void);
/*
 * Host events: what happens on the host's side of something the foreign kernel may be waiting on. FKI_EVENT_CHAN(n):
 * channel n's device opened or closed, wrote to an empty ring or read from a full one (the foreign end being open).
 * Raising one makes the foreign kernel's first CPU look, as fki_kick_cpu() does, and fki_idle_until() on that CPU does
 * not sleep while one is pending. fki_events() returns the pending events and clears them: the foreign kernel asks on
 * that CPU when a call of fki's that let Linux run returns (idle, yield, file I/O, a host call), since what raised an
 * event may have run right there. An event says where to look, not what is there: one may come with nothing new
 * behind it.
 */
#define FKI_EVENT_CHAN(n) (1U << (n))
#define FKI_EVENT_NET     (1U << 8)
#define FKI_EVENT_INPUT   (1U << 9)
#define FKI_EVENT_DISK    (1U << 10)
#define FKI_EVENT_POWER   (1U << 11)
unsigned int fki_events(void);

/* Host power supply / battery snapshot (fki_power.c). Safe from atomic foreign context. */
#define FKI_POWER_PRESENT     (1U << 0)
#define FKI_POWER_AC_ONLINE   (1U << 1)
#define FKI_POWER_CHARGING    (1U << 2)
#define FKI_POWER_DISCHARGING (1U << 3)
#define FKI_POWER_FULL        (1U << 4)
#define FKI_POWER_ADAPTER_PD  (1U << 5)

struct fki_power_info {
	unsigned int flags;
	unsigned int capacity_pct;
	unsigned int current_mah;
	unsigned int max_mah;
	unsigned int design_mah;
	unsigned int voltage_mv;
	int amperage_ma;
	int time_remaining_min;
	unsigned int cycle_count;
	int temp_deci_c;
	unsigned int adapter_watts;
	unsigned int adapter_mv;
	unsigned int adapter_ma;
	unsigned int seq;
	char manufacturer[32];
	char model[32];
	char serial[32];
};
long fki_power_read(struct fki_power_info *out);

/*
 * Host hardware-monitoring sensors (fki_sensors.c): Linux hwmon's temperatures, voltages, currents and fan speeds, and on
 * NVIDIA N1X/GB10 hosts the SoC's power page (temperatures and power), found at load.
 * fki_sensor_read() copies sensor index's latest reading (0), or says there is no such sensor (-ENOENT, also past
 * the last one). value is INT_MIN while the sensor cannot be read. Safe from atomic foreign context.
 */
#define FKI_SENSOR_TEMP     1	/* value in millidegrees Celsius */
#define FKI_SENSOR_VOLTAGE  2	/* value in millivolts */
#define FKI_SENSOR_CURRENT  3	/* value in milliamperes */
#define FKI_SENSOR_FAN      4	/* value in revolutions per minute */
#define FKI_SENSOR_POWER    5	/* value in milliwatts */
#define FKI_SENSORS_MAX     24
struct fki_sensor {
	unsigned int kind;
	int value;
	char name[48];		/* "<hwmon device> <label>", e.g. "nvme Composite"; "spbm <field>" for the SoC page */
};
long fki_sensor_read(unsigned int index, struct fki_sensor *out);

/*
 * Host suspend/resume (s2idle) coordination:
 * fki_pm_register() hooks PM_SUSPEND_PREPARE / PM_POST_SUSPEND so the foreign kernel can
 * quiesce all active CPUs into fki_pm_park_cpu() (a freezable Linux sleep with IRQs on)
 * before freeze_processes() freezes the loading task and resume seamlessly after thaw.
 * The same two calls pause the foreign kernel while Linux runs on: 1 in fki.ko's parameter "pause" parks it, 0 lets it
 * go on (scripts/xnulinux-boot.sh pause, resume). A host suspend during a pause leaves it parked.
 */
void fki_pm_register(int (*on_suspend)(void), void (*on_resume)(void));
void fki_pm_unregister(void);
void fki_pm_park_cpu(void);
int fki_pm_parked_count(void);
/*
 * The foreign system's user asked it to sleep. Told to the host's processes as a "change" uevent of this module with
 * FKI_EVENT=sleep; one of them may answer with a pause. Safe from atomic foreign context.
 */
void fki_sleep_request(void);
#ifdef __cplusplus
}
#endif
#endif

/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared between fki's own files (not part of the interface in fki.h). */
#ifndef FKI_INTERNAL_H
#define FKI_INTERNAL_H

/* Run fn(arg) where Linux may run it (a Linux-compliant stack), keeping the caller's exception mask. */
void fki_linux_runs_ext(void (*fn)(void *), void *arg);
struct workqueue_struct;
struct work_struct;
/* queue_work(), or schedule_work() with no wq, on a stack of Linux's as it wakes a worker; interrupts stay as they are */
void fki_queue_work(struct workqueue_struct *wq, struct work_struct *work);

/* Architecture backend hooks (fki_arm64.c). */
int fki_arch_init(void);
void fki_arch_exit(void);
void fki_arch_linux_runs(void (*fn)(void *), void *arg);
/* This CPU's registers that the foreign kernel set once and Linux sets anew when the CPU comes back up. */
unsigned long fki_arch_pm_save(void);
void fki_arch_pm_restore(unsigned long saved);
void fki_fpsimd_forget(void);

/* The page of the foreign kernel's contiguous memory at pa, with a reference; NULL for any other address. */
struct page *fki_foreign_page(unsigned long pa);
int fki_foreign_held(unsigned long pa);

int fki_cpu_map(int cpu);
int fki_hostcall_init(void);
void fki_hostcall_exit(void);
int fki_chan_init(void);
void fki_chan_exit(void);
int fki_shm_init(void);
void fki_shm_exit(void);
/* Raise host events (fki.h: FKI_EVENT_*), from any Linux context. */
void fki_event_raise(unsigned int events);
int fki_fb_init(void);
void fki_fb_exit(void);
int fki_power_init(void);
void fki_power_exit(void);
int fki_sensors_init(void);
void fki_sensors_exit(void);

#endif

// SPDX-License-Identifier: GPL-2.0-only
/*
 * A signal handler finds the faulting address and the syndrome of an exception taken at EL0
 * (xnu-patches/0051). A program for the hosted system (macOS; no privileges):
 *
 *   cc -O2 fault-address.c -o fault-address && ./fault-address        Exit status 1: a case failed.
 *
 * Each case faults once and leaves the handler with siglongjmp. si_addr and __es.__far must be the address touched,
 * and __es.__esr must be of the right exception class. A brk is not an abort: its FAR is not valid and must read 0
 * (sleh_synchronous clears it), never what an earlier fault, perhaps the host's, left in the register.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define EC_IABORT       0x20
#define EC_DABORT       0x24
#define EC_BRK          0x3c

static sigjmp_buf back;
static volatile int got_sig;
static volatile uint64_t got_addr, got_far;
static volatile uint32_t got_esr;

static void
handler(int sig, siginfo_t *info, void *uc)
{
	const ucontext_t *c = uc;

	got_sig = sig;
	got_addr = (uint64_t)info->si_addr;
	got_far = c->uc_mcontext->__es.__far;
	got_esr = c->uc_mcontext->__es.__esr;
	siglongjmp(back, 1);
}

static int
check(const char *name, uint64_t far, unsigned int ec, int wnr)
{
	unsigned int esr = got_esr;
	int ok = got_far == far && esr >> 26 == ec && (ec == EC_BRK || got_addr == far) &&
	    (ec != EC_DABORT || (int)(esr >> 6 & 1) == wnr);

	printf("%-22s sig %2d si_addr 0x%llx far 0x%llx esr 0x%08x: %s\n", name, got_sig, (unsigned long long)got_addr,
	    (unsigned long long)got_far, esr, ok ? "ok" : "FAILED");
	return !ok;
}

int
main(void)
{
	size_t page = (size_t)sysconf(_SC_PAGESIZE);
	struct sigaction sa = { .sa_sigaction = handler, .sa_flags = SA_SIGINFO };
	int failed = 0;

	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGTRAP, &sa, NULL);

	char *none = mmap(NULL, page, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	char *ro = mmap(NULL, page, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	char *gone = mmap(NULL, page, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (none == MAP_FAILED || ro == MAP_FAILED || gone == MAP_FAILED) {
		perror("fault-address: mmap");
		return 2;
	}
	munmap(gone, page);
	(void)*(volatile char *)ro;

	/* the offsets: not only the page, the address itself */
	if (sigsetjmp(back, 1) == 0) {
		(void)*(volatile char *)(none + 0x128);
	}
	failed |= check("read, no access", (uint64_t)none + 0x128, EC_DABORT, 0);
	if (sigsetjmp(back, 1) == 0) {
		*(volatile char *)(ro + 0x231) = 1;
	}
	failed |= check("write, read-only", (uint64_t)ro + 0x231, EC_DABORT, 1);
	if (sigsetjmp(back, 1) == 0) {
		(void)*(volatile char *)(gone + 0x340);
	}
	failed |= check("read, unmapped", (uint64_t)gone + 0x340, EC_DABORT, 0);
	if (sigsetjmp(back, 1) == 0) {
		__asm__ volatile ("blr %0" : : "r"(ro + 0x40) : "x30", "memory");
	}
	failed |= check("execute, no execute", (uint64_t)ro + 0x40, EC_IABORT, 0);
	if (sigsetjmp(back, 1) == 0) {
		__asm__ volatile ("brk #1");
	}
	failed |= check("brk", 0, EC_BRK, 0);
	return failed;
}

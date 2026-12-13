// SPDX-License-Identifier: GPL-2.0-only
/* affhammer MATCH: waits for the process whose command line has MATCH (the insmod of vmcheck.ko), then alternates
 * its allowed CPUs between the lower and the upper half of the online CPUs with sched_setaffinity() until it is gone;
 * prints how the calls went. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int find(const char *match)
{
	DIR *d = opendir("/proc");
	struct dirent *e;
	int pid = 0;

	while (d && (e = readdir(d))) {
		char p[64], buf[4096];
		int n = atoi(e->d_name);
		FILE *f;
		size_t len;

		if (n <= 0 || n == getpid())
			continue;
		snprintf(p, sizeof p, "/proc/%d/cmdline", n);
		if (!(f = fopen(p, "r")))
			continue;
		len = fread(buf, 1, sizeof buf - 1, f);
		fclose(f);
		for (size_t i = 0; i < len; i++)
			if (!buf[i]) buf[i] = ' ';
		buf[len] = 0;
		if (strstr(buf, match) && strstr(buf, "insmod")) { pid = n; break; }
	}
	if (d) closedir(d);
	return pid;
}

int main(int argc, char **argv)
{
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	unsigned long ok = 0, einval = 0, other = 0;
	int pid = 0, lasterr = 0;
	cpu_set_t m[2];

	if (argc < 2) return 2;
	CPU_ZERO(&m[0]); CPU_ZERO(&m[1]);
	for (long c = 0; c < ncpu; c++) CPU_SET(c, &m[c < ncpu / 2 ? 0 : 1]);
	for (int i = 0; i < 20000 && !(pid = find(argv[1])); i++) usleep(1000);
	if (!pid) { printf("affhammer: no process with '%s'\n", argv[1]); return 2; }
	printf("hammering\n"); fflush(stdout);
	for (unsigned long i = 0;; i++) {
		if (!sched_setaffinity(pid, sizeof m[0], &m[i & 1])) ok++;
		else if (errno == ESRCH) break;
		else if (errno == EINVAL) einval++;
		else { other++; lasterr = errno; }
		usleep(300);
	}
	printf("affhammer: sched_setaffinity() on pid %d: %lu took, %lu EINVAL, %lu other%s%s\n", pid, ok, einval, other,
	       other ? ": " : "", other ? strerror(lasterr) : "");
	return 0;
}

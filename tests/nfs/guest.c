// SPDX-License-Identifier: GPL-2.0-only
/*
 * The load that nfs-regress.py runs in macOS, on an NFS mount. It is built there: cc -O1 guest.c -o nfs-regress-guest
 *
 *   nfs-regress-guest WORK DIR NPROCS SECONDS [NFILES [START]]
 *
 * NPROCS processes do WORK in DIR for SECONDS, on NFILES files that they share. An error is printed and makes the exit
 * status 1. The status is 2 when a process is still not back GRACE seconds after its time: it hangs in the kernel.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GRACE 20
#define BLOCK 65536

static const char *dir;
static int id, nfiles, bad, gone_ok;
static double start, end;
static char path[1024];

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void fail(const char *what)
{
	if (gone_ok && (errno == ENOENT || errno == ESTALE))
		return;
	if (bad++ < 3)
		fprintf(stderr, "%s %s: %s\n", what, path + strlen(dir) + 1, strerror(errno));
}

static void on_signal(int s)
{
	fprintf(stderr, "signal %d in %s\n", s, path);
	_exit(1);
}

static const char *name(const char *prefix, long n)
{
	snprintf(path, sizeof(path), "%s/%s%ld", dir, prefix, n);
	return path;
}

static void page_in(int f)
{
	struct stat st;
	if (fstat(f, &st) || !st.st_size)
		return;
	volatile char *m = mmap(0, st.st_size, PROT_READ, MAP_SHARED, f, 0);
	if (m == MAP_FAILED)
		return;
	if (random() & 1) { /* the mapping alone keeps the file open */
		close(f);
		f = -1;
	}
	for (off_t o = 0; o < st.st_size; o += 16384)
		(void)m[o];
	if (random() % 4 == 0)
		msync((void *)m, st.st_size, MS_INVALIDATE);
	munmap((void *)m, st.st_size);
	if (f >= 0)
		close(f);
}

/* Page files in while the host takes their delegations away. Every file has its turn once, for all processes together:
 * nfsd gives no new delegation for a file for a while after it recalled one. */
static void work_race(void)
{
	long k = (now() - start) / (end - start) * nfiles;
	if (k < 0 || k >= nfiles)
		return;
	int f = open(name("f", k), O_RDONLY);
	if (f < 0)
		fail("open");
	else
		page_in(f);
}

/* Create, write, lock, close and (not in work_keep) delete the same few files, as compilers do with a module cache. */
static void create(int delete)
{
	name("c", random() % nfiles);
	int f = open(path, (random() & 1 ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC, 0644);
	if (f < 0) {
		fail("create");
		return;
	}
	if ((random() & 1) && write(f, "x", 1) != 1)
		fail("write");
	if (random() % 8 == 0) {
		if (flock(f, LOCK_EX | LOCK_NB)) {
			if (errno != EWOULDBLOCK)
				fail("lock");
		} else {
			if (write(f, "y", 1) != 1)
				fail("locked write");
			if (fsync(f))
				fail("fsync");
		}
	}
	if (close(f))
		fail("close");
	if (delete && random() % 16 == 0 && unlink(path) && errno != ENOENT)
		fail("unlink");
}

static void work_create(void)
{
	/* A file that is deleted between its creation and the open of it isn't renamed to .nfs.*, as the client looks only
	 * for finished opens. The process that made it then has a file that is gone from the server. */
	gone_ok = 1;
	create(1);
}

static void work_keep(void)
{
	create(0);
}

static void work_readonly(void)
{
	int f = open(name("r", random()), O_RDONLY | O_CREAT, 0644);
	if (f < 0)
		fail("create read-only");
	else if (close(f))
		fail("close");
	unlink(path);
}

/* Cut files that have dirty buffers, one of its own whose content is checked, and one of all processes. */
static void work_truncate(void)
{
	static char out[BLOCK * 2], in[BLOCK * 2];
	int own = random() & 1;
	int f = open(own ? name("own", id) : name("t", random() % nfiles), O_RDWR | O_CREAT, 0644);
	if (f < 0) {
		fail("open");
		return;
	}
	memset(out, 'a' + random() % 26, sizeof(out));
	size_t cut = random() % (sizeof(out) - 1) + 1;
	if (pwrite(f, out, sizeof(out), 0) != sizeof(out))
		fail("write");
	if (ftruncate(f, cut))
		fail("ftruncate");
	if (close(f))
		fail("close");
	if (!own)
		return;
	if ((f = open(path, O_RDONLY)) < 0) {
		fail("open again");
		return;
	}
	ssize_t n = read(f, in, sizeof(in));
	if (n < 0)
		fail("read");
	else if ((size_t)n != cut || memcmp(in, out, cut)) {
		errno = 0;
		fail("WRONG CONTENT");
	}
	close(f);
}

/* Half of the processes cut files to the size that they have, which waits for the WRITE of the file's buffer. The other
 * half makes small files that take over such buffers, and none of those may come out short. */
static void work_reuse(void)
{
	static char out[4096], in[4096];
	int cut = id & 1;
	size_t size = cut ? random() % 2000 + 1 : random() % 1900 + 2100;
	memset(out, 'a' + random() % 26, sizeof(out));
	int f = open(name(cut ? "cut" : "whole", id * 100 + random() % 64), O_RDWR | O_CREAT | O_EXCL, 0644);
	if (f < 0) {
		fail("create");
		return;
	}
	if (pwrite(f, out, size, 0) != (ssize_t)size)
		fail("write");
	if (cut && ftruncate(f, size))
		fail("ftruncate");
	if (close(f))
		fail("close");
	struct stat st;
	if (!cut) {
		if (stat(path, &st)) {
			fail("stat");
		} else if (st.st_size != (off_t)size) {
			errno = 0;
			fail("WRONG SIZE");
		} else if ((f = open(path, O_RDONLY)) < 0) {
			fail("open again");
		} else {
			if (read(f, in, size) != (ssize_t)size || memcmp(in, out, size)) {
				errno = 0;
				fail("WRONG CONTENT");
			}
			close(f);
		}
	}
	if (unlink(path))
		fail("unlink");
}

/* Delete open files, which NFS renames to .nfs.* until the last close, while others list the directory. */
static void work_silly(void)
{
	if (id % 2) {
		snprintf(path, sizeof(path), "%s/.", dir);
		DIR *d = opendir(dir);
		if (!d) {
			fail("opendir");
			return;
		}
		struct dirent *e;
		struct stat st;
		while ((e = readdir(d)))
			if (random() % 4 == 0)
				fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW);
		closedir(d);
		return;
	}
	int f = open(name("s", id * 1000 + random() % nfiles), O_RDWR | O_CREAT, 0644);
	if (f < 0) {
		fail("create");
		return;
	}
	if (write(f, path, 64) != 64)
		fail("write");
	if (unlink(path))
		fail("unlink");
	usleep(random() % 3000);
	if (close(f))
		fail("close");
}

/* Look up, map and read files that the host rewrites. */
static void work_map(void)
{
	struct stat st;
	name("m", random() % nfiles);
	if (random() & 1) {
		if (stat(path, &st))
			fail("stat");
		return;
	}
	int f = open(path, O_RDONLY);
	if (f < 0)
		fail("open");
	else
		page_in(f);
}

/* Read files for their delegations, then delete them, while the host recalls the delegations. */
static void work_churn(void)
{
	char b[16];
	static long n;
	int f = open(name("d", id * 100000L + n % nfiles), O_RDWR | O_CREAT, 0644);
	n++;
	if (f < 0) {
		fail("create");
		return;
	}
	if (write(f, "0123456789", 10) != 10)
		fail("write");
	close(f);
	if ((f = open(path, O_RDONLY)) < 0) {
		fail("open");
		return;
	}
	if (read(f, b, sizeof(b)) < 0)
		fail("read");
	close(f);
	if (unlink(path))
		fail("unlink");
}

/* Read a file past the cache: the READs that the proxy answers with an error. */
static void work_poke(void)
{
	static int f = -1;
	static char b[BLOCK];
	if (f < 0) {
		if ((f = open(name("big", 0), O_RDWR)) < 0) {
			fail("open");
			sleep(1);
			return;
		}
		fcntl(f, F_NOCACHE, 1);
	}
	if (pread(f, b, sizeof(b), (random() % 64) * BLOCK) != sizeof(b))
		fail("read");
	usleep(20000);
}

/* Watch the directory as Finder does, which has the mount look at it every few seconds. */
static void work_watch(void)
{
	static int kq = -1;
	struct kevent e;
	struct timespec t = { .tv_nsec = 200000000 };
	if (kq < 0) {
		kq = kqueue();
		snprintf(path, sizeof(path), "%s/.", dir);
		EV_SET(&e, open(dir, O_EVTONLY), EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_ATTRIB, 0, 0);
		if (kevent(kq, &e, 1, 0, 0, 0))
			fail("watch");
	}
	kevent(kq, 0, 0, &e, 1, &t);
}

static const struct {
	const char *name;
	void (*fn)(void);
} works[] = {
	{ "race", work_race }, { "create", work_create }, { "keep", work_keep }, { "readonly", work_readonly },
	{ "truncate", work_truncate }, { "reuse", work_reuse }, { "silly", work_silly }, { "map", work_map },
	{ "churn", work_churn }, { "poke", work_poke }, { "watch", work_watch },
};

int main(int argc, char **argv)
{
	void (*fn)(void) = 0;
	for (size_t i = 0; argc >= 5 && i < sizeof(works) / sizeof(*works); i++)
		if (!strcmp(works[i].name, argv[1]))
			fn = works[i].fn;
	if (!fn) {
		fprintf(stderr, "usage: %s WORK DIR NPROCS SECONDS [NFILES [START]]\n", argv[0]);
		return 64;
	}
	dir = argv[2];
	int nprocs = atoi(argv[3]), left = nprocs, failed = 0, st;
	nfiles = argc > 5 ? atoi(argv[5]) : 1;
	start = argc > 6 ? atof(argv[6]) : now();
	end = start + atof(argv[4]);
	for (id = 0; id < nprocs; id++) {
		if (fork())
			continue;
		signal(SIGBUS, on_signal);
		signal(SIGSEGV, on_signal);
		srandom(id + 1);
		while (now() < start)
			usleep(1000);
		long loops = 0;
		for (; now() < end; loops++)
			fn();
		fprintf(stderr, "loops %ld\n", loops);
		_exit(bad != 0);
	}
	while (left && now() < end + GRACE) {
		pid_t p = waitpid(-1, &st, WNOHANG);
		if (p > 0) {
			left--;
			failed += st != 0;
		} else {
			usleep(20000);
		}
	}
	if (left) {
		printf("HUNG: %d of %d processes\n", left, nprocs);
		return 2;
	}
	return failed != 0;
}

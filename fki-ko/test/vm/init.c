// SPDX-License-Identifier: GPL-2.0-only
/*
 * /init of the throw-away KVM guest run.sh boots: loads the 9p and overlay modules packed beside it, builds a root of
 * tmpfs with the host's /usr (9p tag "usr", read-only, under a tmpfs overlay so the tests may write /lib/firmware) and
 * the work directory (9p tag "work", read-write), then runs /work/guest.sh in it and powers the guest off. Nothing of
 * the host but those two directories is visible: no host device node can be reached from the guest.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void die(const char *what)
{
	printf("init: %s: %s\nVM_EXIT=2\n", what, strerror(errno));
	fflush(stdout);
	reboot(RB_POWER_OFF);
	_exit(1);
}

static void load(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0 || syscall(SYS_finit_module, fd, "", 0) < 0)
		if (errno != EEXIST)
			die(path);
	close(fd);
}

int main(void)
{
	static const char *mods[] = { "/m/netfs.ko", "/m/9pnet.ko", "/m/9pnet_virtio.ko", "/m/9p.ko", "/m/overlay.ko" };
	const char *opts9p = "trans=virtio,version=9p2000.L,msize=524288";
	pid_t pid;
	int st;

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (unsigned i = 0; i < sizeof mods / sizeof *mods; i++)
		load(mods[i]);
	if (mount("tmpfs", "/r", "tmpfs", 0, "size=1g"))
		die("tmpfs /r");
	mkdir("/r/.lower", 0755); mkdir("/r/.up", 0755); mkdir("/r/.up/u", 0755); mkdir("/r/.up/w", 0755);
	mkdir("/r/usr", 0755); mkdir("/r/work", 0755);
	char o[512];
	snprintf(o, sizeof o, "%s,cache=loose,ro", opts9p);
	if (mount("usr", "/r/.lower", "9p", MS_RDONLY, o))
		die("9p usr");
	if (mount("overlay", "/r/usr", "overlay", 0, "lowerdir=/r/.lower,upperdir=/r/.up/u,workdir=/r/.up/w"))
		die("overlay usr");
	snprintf(o, sizeof o, "%s,cache=none", opts9p);
	if (mount("work", "/r/work", "9p", 0, o))
		die("9p work");
	symlink("usr/bin", "/r/bin"); symlink("usr/bin", "/r/sbin"); symlink("usr/lib", "/r/lib");
	for (const char *d = "dev\0proc\0sys\0tmp\0etc\0root\0run\0var\0"; *d; d += strlen(d) + 1) {
		snprintf(o, sizeof o, "/r/%s", d);
		mkdir(o, 0755);
	}
	mount("/dev", "/r/dev", NULL, MS_MOVE, NULL);
	mount("/proc", "/r/proc", NULL, MS_MOVE, NULL);
	mount("sysfs", "/r/sys", "sysfs", 0, NULL);
	mount("tmpfs", "/r/tmp", "tmpfs", 0, "size=1g");
	mount("tmpfs", "/r/run", "tmpfs", 0, NULL);
	mount("tmpfs", "/r/var", "tmpfs", 0, NULL);
	mkdir("/r/var/tmp", 01777);
	FILE *f = fopen("/r/etc/passwd", "w");
	if (f) { fputs("root:x:0:0:root:/root:/bin/bash\n", f); fclose(f); }
	f = fopen("/r/etc/group", "w");
	if (f) { fputs("root:x:0:\n", f); fclose(f); }
	if (chroot("/r") || chdir("/"))
		die("chroot");
	setenv("PATH", "/usr/local/bin:/usr/bin", 1);
	setenv("HOME", "/root", 1);
	setenv("TERM", "dumb", 1);
	pid = fork();
	if (pid == 0) {
		execl("/usr/bin/bash", "bash", "/work/guest.sh", (char *)NULL);
		die("exec guest.sh");
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	printf("VM_EXIT=%d\n", WIFEXITED(st) ? WEXITSTATUS(st) : 3);
	fflush(stdout);
	sync();
	reboot(RB_POWER_OFF);
	return 0;
}

// SPDX-License-Identifier: GPL-2.0-only
// xnu-apfs: the two APFS operations xnulinux-mkimage and xnu-stage-slot.py need that macOS's own tools refuse here.
//
//   xnu-apfs snapshot VOLUME NAME   take the snapshot NAME of the volume mounted at VOLUME
//   xnu-apfs xart CONTAINER         add the xART volume to CONTAINER (diskN), the iBoot system container of a new disk
//
// apfs_systemsnapshot holds only com.apple.private.apfs.arv.limited.snapshot, which apfs.kext honours on a sealed System
// volume (a disk installed on a Mac). A System volume restored from an IPSW's OS image on xnulinux has no seal (sealing
// is part of iBoot personalization), and apfs.kext takes a snapshot of an unsealed volume only for
// com.apple.private.vfs.snapshot. launchd's mount-phase-1 needs an xART volume in the iBoot system container, and
// apfs.kext creates one only for com.apple.private.apfs.xart; newfs_apfs holds it but refuses the role itself.
// Both entitlements are restricted, so the tool works only once its cdhash is in the slot trust caches
// (/etc/xnulinux/local-cdhashes.txt, scripts/add-trustcache.py).
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/snapshot.h>

// APFS.framework (private)
extern int APFSVolumeCreate(const char *container, CFDictionaryRef props);
extern const CFStringRef kAPFSVolumeNameKey;
extern const CFStringRef kAPFSVolumeRoleKey;
#define APFS_VOL_ROLE_XART 0x100

static int snapshot(const char *volume, const char *name)
{
	int fd = open(volume, O_RDONLY | O_DIRECTORY);
	if (fd < 0) {
		fprintf(stderr, "xnu-apfs: %s: %s\n", volume, strerror(errno));
		return 1;
	}
	if (fs_snapshot_create(fd, name, 0) != 0) {
		fprintf(stderr, "xnu-apfs: snapshot %s of %s: %s\n", name, volume, strerror(errno));
		return 1;
	}
	close(fd);
	return 0;
}

static int xart(const char *container)
{
	int role = APFS_VOL_ROLE_XART;
	CFNumberRef r = CFNumberCreate(NULL, kCFNumberIntType, &role);
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(props, kAPFSVolumeNameKey, CFSTR("xART"));
	CFDictionarySetValue(props, kAPFSVolumeRoleKey, r);
	int err = APFSVolumeCreate(container, props);
	CFRelease(props);
	CFRelease(r);
	if (err != 0) {
		fprintf(stderr, "xnu-apfs: xART volume in %s: error %d (%s)\n", container, err, strerror(err & 0xff));
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 4 && strcmp(argv[1], "snapshot") == 0)
		return snapshot(argv[2], argv[3]);
	if (argc == 3 && strcmp(argv[1], "xart") == 0)
		return xart(argv[2]);
	fprintf(stderr, "usage: xnu-apfs snapshot VOLUME NAME\n       xnu-apfs xart CONTAINER\n");
	return 2;
}

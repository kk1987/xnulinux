// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only union mount of /Library/Video/Plug-Ins over sealed /System/Library/Video/Plug-Ins
// so VTDecoderXPCService discovers XnuVideoService.bundle without unsealing the APFS SSV root.
// Requires static trust cache entry (scripts/add-trustcache.py) + com.apple.private.bindfs-allow.
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

int main(int argc, char **argv) {
    const char *src = argc > 1 ? argv[1] : "/Library/Video/Plug-Ins";
    const char *dst = argc > 2 ? argv[2] : "/System/Library/Video/Plug-Ins";
    if (mount("bindfs", dst, MNT_RDONLY | MNT_UNION, (void *)src) != 0) {
        fprintf(stderr, "xnu-video-mount: bindfs %s -> %s: %s\n", src, dst, strerror(errno));
        if (mount("nullfs", dst, MNT_RDONLY | MNT_UNION, (void *)src) != 0) {
            fprintf(stderr, "xnu-video-mount: nullfs %s -> %s: %s\n", src, dst, strerror(errno));
            return 1;
        }
    }
    return 0;
}

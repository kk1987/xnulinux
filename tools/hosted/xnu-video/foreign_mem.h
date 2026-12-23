// SPDX-License-Identifier: GPL-2.0-only
// RAII mapping of guest physical ranges via fki's /dev/xnu-hostcall XNU_HOSTCALL_FOREIGN ioctl.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include "XnuVideoProto.h"

struct ForeignMem {
    uint8_t *ptr = nullptr;
    size_t len = 0;
    int fd = -1;
    bool owned_mmap = false;

    // Optional test hook for in-process unit testing without /dev/xnu-hostcall.
    using TestMapFn = uint8_t *(*)(const XnuVidRange *ranges, uint32_t count, size_t total_len);
    static TestMapFn &testHook() {
        static TestMapFn fn = nullptr;
        return fn;
    }

    ForeignMem() = default;
    ~ForeignMem() { reset(); }
    ForeignMem(const ForeignMem &) = delete;
    ForeignMem &operator=(const ForeignMem &) = delete;

    void reset() {
        if (owned_mmap && ptr && ptr != MAP_FAILED) {
            munmap(ptr, len);
        }
        if (fd >= 0) {
            close(fd);
        }
        ptr = nullptr;
        len = 0;
        fd = -1;
        owned_mmap = false;
    }

    bool map(const XnuVidRange *ranges, uint32_t count, size_t total_len) {
        reset();
        if (!ranges || !count || !total_len || (total_len & 4095u)) return false;

        if (TestMapFn hook = testHook()) {
            ptr = hook(ranges, count, total_len);
            if (!ptr) return false;
            len = total_len;
            owned_mmap = false;
            return true;
        }

        struct foreign_arg { uint64_t ranges, count; } arg = {
            uint64_t(uintptr_t(ranges)), uint64_t(count)
        };
        int hc = open("/dev/xnu-hostcall", O_RDWR | O_CLOEXEC);
        if (hc < 0) {
            fprintf(stderr, "xnu-video: open /dev/xnu-hostcall: %s\n", strerror(errno));
            return false;
        }
        int mfd = ioctl(hc, _IOW('X', 4, struct foreign_arg), &arg);
        int saved_errno = errno;
        close(hc); // close immediately so /dev/xnu-hostcall service count is not disturbed
        if (mfd < 0) {
            fprintf(stderr, "xnu-video: XNU_HOSTCALL_FOREIGN (%u ranges, %zu bytes): %s\n",
                    count, total_len, strerror(saved_errno));
            return false;
        }
        void *p = mmap(nullptr, total_len, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (p == MAP_FAILED) {
            fprintf(stderr, "xnu-video: mmap foreign (%zu bytes): %s\n", total_len, strerror(errno));
            close(mfd);
            return false;
        }
        ptr = static_cast<uint8_t *>(p);
        len = total_len;
        fd = mfd;
        owned_mmap = true;
        return true;
    }
};

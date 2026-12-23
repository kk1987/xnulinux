// SPDX-License-Identifier: GPL-2.0-or-later
// test_alias_outlives: a second mapping of a GPU buffer's pages (what newBufferWithBytesNoCopy makes with mach_vm_remap) must keep
// the pages from Linux as long as it is there. It only reads the second mapping: on a kernel without the fix the pages are
// someone else's by then.
//   test_alias_outlives         the buffer goes, new ones are written, the old pages are looked at through the second mapping
//   test_alias_outlives abort   makes a no-copy buffer and aborts (run it many times)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>

int main(int argc, char **argv) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    const size_t size = 64 << 20, page = getpagesize();
    if (argc > 1 && !strcmp(argv[1], "abort")) {
        uint8_t *p = (uint8_t *)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        memset(p, 0x11, size);
        id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:size options:MTLResourceStorageModeShared deallocator:nil];
        id<MTLCommandBuffer> cb = [[dev newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e fillBuffer:b range:NSMakeRange(0, size) value:0x22]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
        for (size_t o = 0; o < size; o += page) if (p[o] != 0x22) { printf("the GPU's write is not there\n"); return 1; }
        abort();
    }
    mach_vm_address_t second = 0;
    @autoreleasepool {
        id<MTLBuffer> a = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        memset(a.contents, 0xaa, size);
        vm_prot_t cur, max;
        kern_return_t kr = mach_vm_remap(mach_task_self(), &second, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                         (mach_vm_address_t)a.contents, FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr) { printf("mach_vm_remap: %d\n", kr); return 2; }
        const volatile uint8_t *s = (const volatile uint8_t *)second;
        for (size_t o = 0; o < size; o += 4096) (void)s[o];
    }
    sleep(3);
    @autoreleasepool {
        NSMutableArray *keep = [NSMutableArray array];
        for (int i = 0; i < 8; i++) {
            id<MTLBuffer> b = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
            memset(b.contents, 0xbb, size);
            [keep addObject:b];
        }
        size_t same = 0, other = 0, ours = 0;
        const volatile uint8_t *s = (const volatile uint8_t *)second;
        for (size_t o = 0; o < size; o += 4096) { uint8_t v = s[o + 100]; v == 0xaa ? same++ : v == 0xbb ? ours++ : other++; }
        printf("%s  4 KB frames of the released buffer: %zu as they were, %zu hold a newer buffer, %zu something else\n",
               ours + other ? "FAIL" : "ok  ", same, ours, other);
        mach_vm_deallocate(mach_task_self(), second, size);
        return ours + other ? 1 : 0;
    }
}

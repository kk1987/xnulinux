// newBufferWithBytesNoCopy (deallocator nil) and placement heaps: what an app may rely on.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sys/mman.h>
#include <os/lock.h>
#include <atomic>
#include <thread>
static int fails = 0;
#define CHECK(c, ...) do { bool ok_ = (c); printf("%s ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); if (!ok_) fails++; } while (0)
static id<MTLDevice> dev; static id<MTLCommandQueue> q; static id<MTLComputePipelineState> spin, inc;
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void spin(device uint *p [[buffer(0)]], constant uint &n [[buffer(1)]], uint i [[thread_position_in_grid]]) { uint x = i + 1; for (uint k = 0; k < n; k++) x = x * 1664525u + 1013904223u; p[i] = x | 1u; }\n"
"kernel void inc(device uint *p [[buffer(0)]], uint i [[thread_position_in_grid]]) { p[i] += 1; }\n";
static void fill(id<MTLBuffer> b, uint8_t v) {
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e fillBuffer:b range:NSMakeRange(0, b.length) value:v]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
}
static bool all(const void *p, size_t n, uint8_t v) { const uint8_t *c = (const uint8_t *)p; for (size_t i = 0; i < n; i++) if (c[i] != v) return false; return true; }
static void *pages(size_t n) { mach_vm_address_t a = 0; mach_vm_allocate(mach_task_self(), &a, n, VM_FLAGS_ANYWHERE); memset((void *)a, 1, n); return (void *)a; }

static void shared() {
    size_t n = 1 << 20; void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0); memset(p, 1, n);
    mach_vm_address_t o = 0; vm_prot_t c, m;
    mach_vm_remap(mach_task_self(), &o, n, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (mach_vm_address_t)p, FALSE, &c, &m, VM_INHERIT_SHARE);
    void *other = (void *)o;
    @autoreleasepool {
        id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil];
        memset(p, 2, n); CHECK(all(other, n, 2), "shared memory: a CPU write reaches the other mapping while the buffer lives");
        fill(b, 3); CHECK(all(p, n, 3), "shared memory: the GPU's write reaches the pointer");
        CHECK(all(other, n, 3), "shared memory: the GPU's write reaches the other mapping");
        b = nil;
    }
    memset(p, 4, n); CHECK(all(other, n, 4), "shared memory: still shared after the buffer is gone");
}
static void aligned() {
    size_t n = 1 << 20; void *p = pages(n);
    @autoreleasepool { id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil]; fill(b, 7); b = nil; }
    CHECK(all(p, n, 7), "private memory: the GPU's bytes stay after the buffer is gone");
}
static void arena() {
    size_t n = 65536; uint8_t *p = (uint8_t *)valloc(n * 8); memset(p, 1, n * 8);
    @autoreleasepool { id<MTLBuffer> b[8]; bool same = true;
        for (int i = 0; i < 8; i++) { b[i] = [dev newBufferWithBytesNoCopy:p + n * i length:n options:0 deallocator:nil]; same = same && b[i].contents == p + n * i; }
        CHECK(same, "chunks of one malloc block: every buffer is the memory itself");
        for (int i = 0; i < 8; i++) fill(b[i], 10 + i); for (int i = 0; i < 8; i += 2) b[i] = nil;
        for (int i = 1; i < 8; i += 2) fill(b[i], 20 + i); }
    bool good = true; for (int i = 0; i < 8; i++) good = good && all(p + n * i, n, i & 1 ? 20 + i : 10 + i);
    CHECK(good, "chunks of one malloc block: each keeps its bytes"); free(p);
}
static void gone() {
    size_t n = 64 << 20; bool good = true; size_t before = dev.currentAllocatedSize;
    for (int i = 0; i < 400 && good; i++) @autoreleasepool { void *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); ((char *)p)[0] = 1;
        id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil]; good = b && b.contents == p; b = nil; munmap(p, n); }
    CHECK(good, "400 buffers of 64 MiB, each unmapped after its release"); (void)before;
}
static void overlap() {
    size_t n = 1 << 20; uint8_t *p = (uint8_t *)pages(n * 2);
    @autoreleasepool { id<MTLBuffer> a = [dev newBufferWithBytesNoCopy:p length:n * 2 options:0 deallocator:nil], in = [dev newBufferWithBytesNoCopy:p + n / 2 length:n options:0 deallocator:nil];
        fill(in, 5); CHECK(all((uint8_t *)p + n / 2, n, 5) && all(p, n / 2, 1), "a buffer inside another one's memory writes there");
        fill(a, 6); CHECK(all(p, n * 2, 6) && all(in.contents, n, 6), "and sees what the outer one writes"); }
    CHECK(all(p, n * 2, 6), "and the memory keeps it");
}
static void readonly() {
    size_t n = 1 << 20; void *p = pages(n);
    @autoreleasepool { id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil]; fill(b, 7); mprotect(p, n, PROT_READ); b = nil; }
    @autoreleasepool { NSMutableArray *a = [NSMutableArray array]; for (int i = 0; i < 64; i++) { id<MTLBuffer> x = [dev newBufferWithLength:n options:0]; fill(x, 9); [a addObject:x]; } }
    CHECK(all(p, n, 7), "mprotect(PROT_READ) before the release: the bytes stay the app's");
}
static void partial() {
    size_t n = 1 << 20; uint8_t *p = (uint8_t *)pages(n); 
    @autoreleasepool {
        id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil]; fill(b, 7);
        // the app returns the second half and something else (shared with another mapping) takes its place
        munmap(p + n / 2, n / 2); void *r = mmap(p + n / 2, n / 2, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED | MAP_FIXED, -1, 0); (void)r;
        memset(p + n / 2, 5, n / 2);
        mach_vm_address_t o = 0; vm_prot_t c, m;
        mach_vm_remap(mach_task_self(), &o, n / 2, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (mach_vm_address_t)(p + n / 2), FALSE, &c, &m, VM_INHERIT_SHARE);
        b = nil;
        memset(p + n / 2, 6, n / 2); CHECK(all((void *)o, n / 2, 6), "a reused second half is left alone");
    }
    CHECK(all(p, n / 2, 7), "and the first half keeps its bytes");
}
static void readers() {
    size_t n = 64 << 20; uint8_t *p = (uint8_t *)pages(n); memset(p, 8, n);
    std::atomic<bool> stop{false}; std::atomic<int> zeros{0};
    std::thread t([&] { while (!stop) for (size_t i = 0; i < n; i += 16384) if (((volatile uint8_t *)p)[i] != 8) zeros++; });
    for (int i = 0; i < 20; i++) @autoreleasepool { id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil]; b = nil; }
    stop = true; t.join(); CHECK(zeros == 0, "a thread reading during the release never sees other bytes (%d wrong)", zeros.load());
}
static void unaligned() {
    size_t n = 1 << 20; uint8_t *base = (uint8_t *)pages(n + 32768), *p = base + 64; memset(p, 1, n);
    @autoreleasepool {
        id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:n options:0 deallocator:nil];
        if (!b) { puts("skip unaligned: nil buffer"); return; }
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        uint32_t it = 60000000; [e setComputePipelineState:spin]; [e setBuffer:b offset:0 atIndex:0]; [e setBytes:&it length:4 atIndex:1];
        [e dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e endEncoding];
        [cb commit];
        memset(p + n / 2, 5, n / 2);       // the app's own half, while the GPU works in the other
        bool inflight = cb.status != MTLCommandBufferStatusCompleted;
        [cb waitUntilCompleted];
        CHECK((((uint32_t *)p)[0] & 1) && ((uint32_t *)p)[0] != 0x01010101, "unaligned memory: the GPU's write reaches the pointer");
        CHECK(all(p + n / 2, n / 2, 5), "unaligned memory: the CPU's write to another part survives (in flight: %d)", inflight);
        for (int i = 0; i < 5; i++) { ((uint32_t *)p)[0] = 100 * i; id<MTLCommandBuffer> c = nil;
            for (int k = 0; k < 3; k++) { c = [q commandBuffer]; e = [c computeCommandEncoder]; [e setComputePipelineState:inc]; [e setBuffer:b offset:0 atIndex:0]; [e dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [e endEncoding]; [c commit]; }
            [c waitUntilCompleted]; if (((uint32_t *)p)[0] != 100u * i + 3) { CHECK(false, "unaligned memory: three increments in a row (%u)", ((uint32_t *)p)[0]); break; } if (i == 4) CHECK(true, "unaligned memory: three increments in a row"); }
    }
}
static void lockorder() {
    static os_unfair_lock l = OS_UNFAIR_LOCK_INIT; static std::atomic<int> self{0};
    uint8_t *p = (uint8_t *)pages(65536) + 64;
    id<MTLBuffer> b = [dev newBufferWithBytesNoCopy:p length:4096 options:0 deallocator:nil]; pthread_t me = pthread_self();
    for (int i = 0; i < 8; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder]; uint32_t it = 3000000;
        [e setComputePipelineState:spin]; [e setBuffer:b offset:0 atIndex:0]; [e setBytes:&it length:4 atIndex:1]; [e dispatchThreads:MTLSizeMake(64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)]; [e endEncoding];
        [cb addCompletedHandler:^(id<MTLCommandBuffer>) { if (pthread_equal(pthread_self(), me)) { self++; return; } os_unfair_lock_lock(&l); os_unfair_lock_unlock(&l); }];
        os_unfair_lock_lock(&l); [cb commit]; os_unfair_lock_unlock(&l);
    }
    id<MTLCommandBuffer> cb = [q commandBuffer]; [cb commit]; [cb waitUntilCompleted]; usleep(300000);
    CHECK(self == 0, "-commit never runs another command buffer's completion handler (%d did)", self.load());
}
static void heap() {
    MTLHeapDescriptor *d = [MTLHeapDescriptor new]; d.type = MTLHeapTypePlacement; d.size = 1 << 20; d.storageMode = MTLStorageModeShared;
    id<MTLHeap> h = [dev newHeapWithDescriptor:d]; size_t at = 262144;
    id<MTLBuffer> a = [h newBufferWithLength:65536 options:0 offset:0], b = [h newBufferWithLength:65536 options:0 offset:at];
    if (!a || !b) { CHECK(false, "heap buffers"); return; }
    memset(a.contents, 1, 65536); memset(b.contents, 2, 65536);
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO]; t.storageMode = MTLStorageModeShared; t.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> x = [b newTextureWithDescriptor:t offset:0 bytesPerRow:256]; uint32_t px[64 * 64] = {};
    if (x) { id<MTLBuffer> out = [dev newBufferWithLength:16384 options:0]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:x sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1) toBuffer:out destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384]; [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; memcpy(px, out.contents, 16384); }
    CHECK(x && all(px, sizeof px, 2), "placement heap: a linear texture reads its own buffer's bytes (%02x)", px[0] & 0xff);
    CHECK([dev newBufferWithLength:16 options:0].heap == nil, "a plain buffer has no heap");
}
int main() { @autoreleasepool {
    setvbuf(stdout, 0, _IONBF, 0); dev = MTLCreateSystemDefaultDevice(); q = [dev newCommandQueue]; NSError *err = nil;
    id<MTLLibrary> l = [dev newLibraryWithSource:src options:nil error:&err]; if (!l) { NSLog(@"%@", err); return 2; }
    spin = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"spin"] error:&err]; inc = [dev newComputePipelineStateWithFunction:[l newFunctionWithName:@"inc"] error:&err];
    shared(); aligned(); arena(); overlap(); gone(); readonly(); partial(); readers(); unaligned(); heap(); lockorder();
    printf("%d failure(s)\n", fails); return fails != 0;
} }

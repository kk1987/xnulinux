// SPDX-License-Identifier: GPL-2.0-or-later
// test_command_buffer: command buffer times, a refused commit's events and handlers, commitAndWaitUntilSubmitted,
// residency sets, heap texture sizes and the methods the plug-in used not to have.
// In the guest: clang++ -fobjc-arc -O2 -std=c++20 test_command_buffer.mm -o test_command_buffer -framework Foundation
//   -framework Metal -framework QuartzCore -framework IOSurface
#include <sys/mman.h>
#include <atomic>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>

static int failures;
#define CHECK(cond, ...) do { bool ok = (cond); printf("%s  %s", ok ? "ok  " : "FAIL", #cond); printf("  " __VA_ARGS__); printf("\n"); \
                              if (!ok) failures++; } while (0)

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;"
            "kernel void spin(device float *v [[buffer(0)]], constant uint &n [[buffer(1)]], uint i [[thread_position_in_grid]])"
            "{ float x = v[i] + float(i) * 1e-6f; for (uint k = 0; k < n; k++) x = sin(x) + 1.1f; v[i] = x; }" options:nil error:&error];
        id<MTLComputePipelineState> spin = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"spin"] error:&error];
        CHECK(spin != nil, "%s", error.description.UTF8String ?: "");
        id<MTLBuffer> buffer = [dev newBufferWithLength:4 << 20 options:MTLResourceStorageModeShared];
        auto run = [&](uint32_t n) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:spin]; [e setBuffer:buffer offset:0 atIndex:0]; [e setBytes:&n length:4 atIndex:1];
            [e dispatchThreads:MTLSizeMake(1 << 20, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [e endEncoding];
            return cb;
        };
        [run(1) commit];
        double gpu[2];
        for (int i = 0; i < 2; i++) {
            id<MTLCommandBuffer> cb = run(i ? 4000 : 400);
            CHECK(cb.GPUStartTime == 0 && cb.GPUEndTime == 0 && cb.kernelStartTime == 0);
            double t0 = CACurrentMediaTime();
            [cb commit]; [cb waitUntilCompleted];
            double t1 = CACurrentMediaTime();
            gpu[i] = cb.GPUEndTime - cb.GPUStartTime;
            CHECK(cb.kernelStartTime >= t0 - 1e-4 && cb.kernelStartTime <= cb.kernelEndTime);
            CHECK(cb.GPUStartTime >= t0 - 1e-4 && cb.GPUEndTime > cb.GPUStartTime && cb.GPUEndTime <= t1 + 1e-4,
                  "GPU %.3f ms of %.3f ms", gpu[i] * 1e3, (t1 - t0) * 1e3);
        }
        CHECK(gpu[1] > gpu[0] * 3, "%.3f ms, %.3f ms for ten times the work", gpu[0] * 1e3, gpu[1] * 1e3);

        id<MTLSharedEvent> event = [dev newSharedEvent];
        CHECK(event.device == dev);
        {   // what the GPU wrote to the app's own memory is there once the event that follows it is signalled, also where
            // the memory is on no page boundary and is copied (llama.cpp reads its tensors back this way)
            const size_t n = 3 << 20;
            char *memory = (char *)malloc(n + 65536), *to = (char *)(((uintptr_t)memory + 16384) & ~(uintptr_t)16383) + 64;
            id<MTLBuffer> from = [dev newBufferWithLength:n options:MTLResourceStorageModeShared];
            int stale[3] = {};
            for (int i = 0; i < 60; i++) {
                const int way = i % 3;
                memset(from.contents, i + 1, n); memset(to, 0, n);
                id<MTLBuffer> into = [dev newBufferWithBytesNoCopy:to length:n options:MTLResourceStorageModeShared deallocator:nil];
                id<MTLSharedEvent> done = [dev newSharedEvent];
                id<MTLCommandBuffer> cb = [queue commandBuffer], last = cb;
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromBuffer:from sourceOffset:0 toBuffer:into destinationOffset:0 size:n]; [b endEncoding];
                if (way) { [cb commit]; last = [queue commandBuffer]; }   // signalled by the same command buffer, or by the next
                [last encodeSignalEvent:done value:1];
                __block bool told = false; __block int bad = 0;
                dispatch_semaphore_t heard = dispatch_semaphore_create(0);
                if (way == 2) [done notifyListener:[MTLSharedEventListener new] atValue:1 block:^(id<MTLSharedEvent>, uint64_t) {
                    told = true; bad = to[n - 1] != char(i + 1); dispatch_semaphore_signal(heard); }];
                [last commit];
                if (way == 2) { dispatch_semaphore_wait(heard, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)); stale[way] += bad || !told; }
                else stale[way] += ![done waitUntilSignaledValue:1 timeoutMS:3000] || to[0] != char(i + 1) || to[n - 1] != char(i + 1);
                [last waitUntilCompleted]; [cb waitUntilCompleted];
            }
            CHECK(!stale[0] && !stale[1] && !stale[2], "%d, %d, %d of 20 read too early (same, next, listener)", stale[0], stale[1], stale[2]);
            free(memory);
        }
        {   // a signal in the middle of a command buffer that then waits for the app
            char *memory = (char *)calloc(1, 65536);
            id<MTLBuffer> into = [dev newBufferWithBytesNoCopy:memory + 64 length:4096 options:MTLResourceStorageModeShared deallocator:nil];
            id<MTLSharedEvent> half = [dev newSharedEvent], go = [dev newSharedEvent];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder]; [b fillBuffer:into range:NSMakeRange(0, 4096) value:5]; [b endEncoding];
            [cb encodeSignalEvent:half value:1]; [cb encodeWaitForEvent:go value:1];
            [cb commit];
            dispatch_semaphore_t passed = dispatch_semaphore_create(0);
            dispatch_async(dispatch_get_global_queue(0, 0), ^{ [half waitUntilSignaledValue:1 timeoutMS:3000]; dispatch_semaphore_signal(passed); });
            CHECK(dispatch_semaphore_wait(passed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
            go.signaledValue = 1; [cb waitUntilCompleted];
            CHECK(memory[64] == 5 && memory[64 + 4095] == 5);
            free(memory);
        }
        {   // enqueued command buffers run in the order they were enqueued, whichever is committed first
            int wrong = 0;
            for (int i = 0; i < 20; i++) {
                id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb[2];
                for (int k = 0; k < 2; k++) {
                    cb[k] = [queue commandBuffer]; [cb[k] enqueue];
                    id<MTLBlitCommandEncoder> b = [cb[k] blitCommandEncoder];
                    [b fillBuffer:out range:NSMakeRange(0, 4096) value:uint8_t(k + 1)]; [b endEncoding];
                }
                [cb[1] commit]; [cb[0] commit]; [cb[1] waitUntilCompleted]; [cb[0] waitUntilCompleted];
                wrong += *(uint8_t *)out.contents != 2;
            }
            CHECK(!wrong, "%d of 20 in the order of their commits", wrong);
        }
        {   // completion handlers run one after the other, in the order of the commits, whoever waits and for what
            id<MTLCommandQueue> own = [dev newCommandQueue];
            const int n = 400;
            static std::atomic<int> next, wrong, inside, together;
            NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
            int early = 0;
            for (int i = 0; i < n; i++) @autoreleasepool {
                id<MTLCommandBuffer> cb = [own commandBuffer];
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b fillBuffer:buffer range:NSMakeRange(0, i % 3 ? 16 : 4 << 20) value:1]; [b endEncoding];
                [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
                    if (inside.fetch_add(1)) together++;
                    if (next.fetch_add(1) != i) wrong++;
                    if (i % 7 == 0) usleep(200);
                    inside--;
                }];
                [cb commit]; [all addObject:cb];
                if (all.count > 32) [all removeObjectAtIndex:0];
                if (i % 5 == 4) { id<MTLCommandBuffer> w = all[all.count / 2]; [w waitUntilCompleted]; }
                if (i % 50 == 49) { [cb waitUntilCompleted]; early += next != i + 1; }
            }
            CHECK(next == n && !wrong && !together && !early, "%d run, %d out of order, %d at once, %d after the wait",
                  next.load(), wrong.load(), together.load(), early);
        }
        {   // a handler may wait for a later command buffer of its queue
            id<MTLCommandQueue> own = [dev newCommandQueue];
            __block int order = 0, first = 0, second = 0;
            id<MTLCommandBuffer> a = [own commandBuffer], b = [own commandBuffer];
            dispatch_semaphore_t go = dispatch_semaphore_create(0), over = dispatch_semaphore_create(0);
            [a addCompletedHandler:^(id<MTLCommandBuffer>) {
                dispatch_semaphore_wait(go, DISPATCH_TIME_FOREVER); [b waitUntilCompleted]; first = ++order; dispatch_semaphore_signal(over); }];
            [b addCompletedHandler:^(id<MTLCommandBuffer>) { second = ++order; }];
            [a commit]; [b commit]; dispatch_semaphore_signal(go);
            CHECK(!dispatch_semaphore_wait(over, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) && second == 1 && first == 2);
        }
        {   // waits on every thread there is
            id<MTLCommandQueue> own = [dev newCommandQueue];
            dispatch_group_t g = dispatch_group_create();
            static std::atomic<int> ran;
            for (int i = 0; i < 200; i++) dispatch_group_async(g, dispatch_get_global_queue(0, 0), ^{ @autoreleasepool {
                id<MTLCommandBuffer> cb = [own commandBuffer];
                [cb addCompletedHandler:^(id<MTLCommandBuffer>) { ran++; }]; [cb commit]; [cb waitUntilCompleted]; } });
            CHECK(!dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) && ran == 200, "%d of 200", ran.load());
        }
        {   // committed with an encoder still open: refused
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            [cb encodeSignalEvent:event value:7];
            __block int order = 0, scheduled = 0, completed = 0;
            __block uint64_t valueThen = 0;
            [cb addScheduledHandler:^(id<MTLCommandBuffer>) { scheduled = ++order; }];
            [cb addCompletedHandler:^(id<MTLCommandBuffer>) { completed = ++order; valueThen = event.signaledValue; }];
            id<MTLComputeCommandEncoder> open = [cb computeCommandEncoder];
            [cb commit];
            BOOL reached = [event waitUntilSignaledValue:7 timeoutMS:3000];
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusError || cb.status == MTLCommandBufferStatusCompleted, "status %lu, %s",
                  (unsigned long)cb.status, cb.error.localizedDescription.UTF8String ?: "no error");
            CHECK(reached); CHECK(scheduled == 1 && completed == 2 && valueThen == 7);
            [open endEncoding];
        }
        {
            id<MTLCommandBuffer> cb = run(400);
            BOOL submitted = ((BOOL (*)(id, SEL))objc_msgSend)(cb, sel_registerName("commitAndWaitUntilSubmitted"));
            CHECK(submitted == YES); [cb waitUntilCompleted]; CHECK(cb.status == MTLCommandBufferStatusCompleted);
        }
        {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoderWithDescriptor:[MTLComputePassDescriptor new]]; CHECK(c != nil);
            [c setStageInRegion:MTLRegionMake2D(0, 0, 4, 4)];
            id<MTLSamplerState> s = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
            float lo = 0, hi = 4;
            [c setSamplerStates:&s lodMinClamps:&lo lodMaxClamps:&hi withRange:NSMakeRange(0, 1)]; [c endEncoding];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoderWithDescriptor:[MTLBlitPassDescriptor new]]; CHECK(b != nil);
            [b fillBuffer:buffer range:NSMakeRange(0, 16) value:0x5a]; [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted && *(uint32_t *)buffer.contents == 0x5a5a5a5a);
        }
        if (@available(macOS 15, *)) {
            MTLResidencySetDescriptor *d = [MTLResidencySetDescriptor new]; d.label = @"set"; d.initialCapacity = 4;
            id<MTLResidencySet> set = [dev newResidencySetWithDescriptor:d error:&error];
            CHECK(set != nil && set.device == dev && [set.label isEqual:@"set"]);
            [set addAllocation:buffer]; CHECK(set.allocationCount == 1 && [set containsAllocation:buffer]);
            [set commit]; [set requestResidency]; CHECK(set.allocatedSize >= buffer.length, "%llu", (unsigned long long)set.allocatedSize);
            [queue addResidencySet:set]; id<MTLCommandBuffer> cb = run(1); [cb useResidencySet:set]; [cb commit]; [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted); [queue removeResidencySet:set];
            [set removeAllAllocations]; [set commit]; CHECK(set.allocatedSize == 0 && set.allAllocations.count == 0);
        }
        auto fit = [&](MTLPixelFormat f, NSUInteger w, NSUInteger h, BOOL mips, NSUInteger layers) {
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:mips];
            if (layers > 1) { t.textureType = MTLTextureType2DArray; t.arrayLength = layers; }
            t.storageMode = MTLStorageModePrivate; t.usage = MTLTextureUsageShaderRead;
            return [dev heapTextureSizeAndAlignWithDescriptor:t];
        };
        MTLSizeAndAlign one = fit(MTLPixelFormatBGRA8Unorm, 1024, 1024, NO, 1), eight = fit(MTLPixelFormatBGRA8Unorm, 1024, 1024, NO, 8),
                        mips = fit(MTLPixelFormatBGRA8Unorm, 1024, 1024, YES, 1);
        CHECK(one.size >= 4 << 20 && one.size < 6 << 20 && one.align && !(one.align & (one.align - 1)), "%lu / %lu", one.size, one.align);
        CHECK(eight.size >= 8 * (4ul << 20)); CHECK(mips.size > one.size && mips.size < 2 * one.size, "%lu", mips.size);
        {   // a video frame is in use while the GPU reads it, also when the app has let go of its texture
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
                (id)kIOSurfaceWidth: @256, (id)kIOSurfaceHeight: @256, (id)kIOSurfacePixelFormat: @('420v'),
                (id)kIOSurfacePlaneInfo: @[
                    @{(id)kIOSurfacePlaneWidth: @256, (id)kIOSurfacePlaneHeight: @256, (id)kIOSurfacePlaneBytesPerElement: @1},
                    @{(id)kIOSurfacePlaneWidth: @128, (id)kIOSurfacePlaneHeight: @128, (id)kIOSurfacePlaneBytesPerElement: @2}]});
            id<MTLCommandBuffer> cb = run(4000);
            @autoreleasepool {
                MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:256 height:256 mipmapped:NO];
                id<MTLTexture> luma = [dev newTextureWithDescriptor:t iosurface:surface plane:0];
                CHECK(luma != nil);
                id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
                [b copyFromTexture:luma sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                          toBuffer:buffer destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:65536];
                [b endEncoding];
            }
            CHECK(!IOSurfaceIsInUse(surface));
            [cb commit];
            CHECK(IOSurfaceGetUseCount(surface) == 1, "%d", IOSurfaceGetUseCount(surface));
            [cb waitUntilCompleted];
            CHECK(!IOSurfaceIsInUse(surface), "%d", IOSurfaceGetUseCount(surface));
            CFRelease(surface);
        }
        @autoreleasepool {
            id<MTLBuffer> most = [dev newBufferWithLength:dev.maxBufferLength options:MTLResourceStorageModeShared];
            CHECK(most.length == dev.maxBufferLength, "%lu MiB", dev.maxBufferLength >> 20);
            most = nil;
            size_t length = dev.maxBufferLength;
            void *memory = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            id<MTLBuffer> own = [dev newBufferWithBytesNoCopy:memory length:length options:MTLResourceStorageModeShared
                                                  deallocator:^(void *p, NSUInteger n) { munmap(p, n); }];
            CHECK(own.length == length, "without a copy");
        }
        {   // threads that enqueue and commit on one queue: whichever hands a command buffer over, it is committed once
            static std::atomic<int> bad;
            dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t) {
                for (int round = 0; round < 1500; round++) @autoreleasepool {
                    id<MTLCommandBuffer> cb[4];   // 32 of the 64 a queue has
                    for (auto &c : cb) { c = [queue commandBuffer]; [c enqueue]; }
                    for (auto &c : cb) [c commit];
                    for (auto &c : cb) { [c waitUntilCompleted]; if (c.status != MTLCommandBufferStatusCompleted) bad++; }
                }
            });
            CHECK(bad == 0, "%d of 48000", bad.load());
        }
        CHECK([dev supportsFamily:MTLGPUFamilyApple7] && ![dev supportsFamily:MTLGPUFamilyMetal3], "a program is told Apple7");
        printf("%d failures\n", failures);
    }
    return failures ? 1 : 0;
}

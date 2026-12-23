// SPDX-License-Identifier: GPL-2.0-or-later
// Tile render pipelines through Metal's public API: made in their four forms, dispatched between draws, read back.
// test_tile [<XnuCpuMetal.bundle> | - [case]]: the bundle's device, or the system's default one; one case, or all.
// In the guest: clang++ -fobjc-arc -O2 -std=c++20 test_tile.mm -o test_tile -framework Foundation \
//   -framework IOSurface -framework Metal
// No shader here loops. What only this device refuses is checked on this device alone.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <functional>
#include <string>
#include <vector>

@interface NSObject (XnuCpuMetalPlugin)
- (id)initWithAcceleratorPort:(unsigned)port;
@end

static NSString *const kSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;

struct Rect { float4 ndc; float4 color; float4 z; };
struct Vertex { float4 position [[position]]; };

vertex Vertex rect_v(uint v [[vertex_id]], constant Rect &r [[buffer(0)]]) {
    return Vertex{float4((v & 1) ? r.ndc.z : r.ndc.x, (v & 2) ? r.ndc.w : r.ndc.y, r.z.x, 1)};
}
fragment float4 color_f(constant Rect &r [[buffer(0)]]) { return r.color; }
fragment half4 fetch_f(half4 c [[color(0)]], constant Rect &r [[buffer(0)]]) { return c * 0.5h + half4(r.color); }
fragment float4 texture_f(Vertex v [[stage_in]], texture2d<float> t [[texture(0)]]) { return t.read(uint2(v.position.xy)); }

struct Color { half4 c [[color(0)]]; };
struct Float { float f [[color(0)]]; };
struct Two { half4 a [[color(0)]]; half4 b [[color(1)]]; };
struct FloatSecond { half4 a [[color(0)]]; float f [[color(1)]]; };

// green, blue, red
kernel void rotate_t(imageblock<Color, imageblock_layout_implicit> ib, ushort2 t [[thread_position_in_threadgroup]]) {
    Color d = ib.read(t);
    d.c = d.c.gbra;
    ib.write(d, t);
}
kernel void set_t(imageblock<Color, imageblock_layout_implicit> ib, constant float4 &c [[buffer(0)]],
                  ushort2 t [[thread_position_in_threadgroup]]) {
    ib.write(Color{half4(c)}, t);
}
// f * 2 + 1
kernel void double_t(imageblock<Float, imageblock_layout_implicit> ib, ushort2 t [[thread_position_in_threadgroup]]) {
    Float d = ib.read(t);
    d.f = d.f * 2 + 1;
    ib.write(d, t);
}
// What a thread knows of its place, in the pixel it stands on; and how many threads each tile ran
kernel void grid_t(imageblock<Float, imageblock_layout_implicit> ib, device atomic_uint *threads [[buffer(0)]],
                   ushort2 t [[thread_position_in_threadgroup]], ushort2 tile [[threadgroup_position_in_grid]]) {
    Float d = ib.read(t);
    d.f += t.x + t.y * 100 + tile.x * 10000 + tile.y * 100000;
    ib.write(d, t);
    atomic_fetch_add_explicit(&threads[tile.y * 8 + tile.x], 1, memory_order_relaxed);
}
// One thread for each 2x2 pixels
kernel void quad_t(imageblock<Float, imageblock_layout_implicit> ib, ushort2 t [[thread_position_in_threadgroup]],
                   ushort2 n [[threads_per_threadgroup]]) {
    ushort2 p = t * 2;
    float v = t.x + t.y * 100 + n.x * 10000;
    ib.write(Float{v}, p);
    ib.write(Float{v}, p + ushort2(1, 0));
    ib.write(Float{v}, p + ushort2(0, 1));
    ib.write(Float{v}, p + ushort2(1, 1));
}
kernel void second_t(imageblock<Two, imageblock_layout_implicit> ib, ushort2 t [[thread_position_in_threadgroup]]) {
    Two d = ib.read(t);
    d.a = d.b;
    ib.write(d, t);
}
kernel void mixed_t(imageblock<FloatSecond, imageblock_layout_implicit> ib, ushort2 t [[thread_position_in_threadgroup]]) {
    FloatSecond d = ib.read(t);
    float f = d.f;
    d.f = d.a.r * 100;
    d.a = half4(f);
    ib.write(d, t);
}

constant float kConstant [[function_constant(0)]];
constexpr sampler kNearest(coord::normalized, filter::nearest, address::clamp_to_edge);
kernel void bind_t(imageblock<Color, imageblock_layout_implicit> ib,
                   constant float &a [[buffer(0)]], constant float &b [[buffer(1)]], constant float &c [[buffer(2)]],
                   device Rect &rect [[buffer(3)]],
                   texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
                   sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],
                   ushort2 t [[thread_position_in_threadgroup]], ushort2 tile [[threadgroup_position_in_grid]]) {
    Color d;
    d.c.r = half(a + b + c);
    d.c.g = half(t0.sample(s0, float2(0.5), level(0)).r);   // between two texels: linear
    d.c.b = half(t1.sample(s1, float2(0.5), level(3)).r);   // clamped to level 1
    d.c.a = half(kConstant + t0.sample(kNearest, float2(0.9, 0.5), level(0)).r);
    ib.write(d, t);
    if (all(t == 0) && all(tile == 0)) rect = Rect{float4(-1, -1, 0, 1), float4(9, 8, 7, 6), float4(0)};
}
kernel void texture_t(imageblock<Color, imageblock_layout_implicit> ib, texture2d<float, access::write> out [[texture(0)]],
                      ushort2 t [[thread_position_in_threadgroup]], uint2 p [[thread_position_in_grid]]) {
    out.write(float4(ib.read(t).c) + 1, p);
}

kernel void memory_set_t(imageblock<Float, imageblock_layout_implicit> ib, threadgroup uint *m [[threadgroup(0)]],
                         ushort i [[thread_index_in_threadgroup]], ushort2 tile [[threadgroup_position_in_grid]]) {
    if (i == 0) { m[0] = 7 + tile.x * 10 + tile.y * 100; m[1] = 1000; }
}
kernel void memory_add_t(imageblock<Float, imageblock_layout_implicit> ib, threadgroup uint *m [[threadgroup(0)]],
                         ushort2 t [[thread_position_in_threadgroup]], ushort i [[thread_index_in_threadgroup]]) {
    if (i == 0) m[0] += 1;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    ib.write(Float{float(m[0] + m[1])}, t);
}

kernel void reflection_t(imageblock<Color, imageblock_layout_implicit> ib, threadgroup float *tg [[threadgroup(0)]],
                         constant float &k [[buffer(0)]], ushort2 lid [[thread_position_in_threadgroup]]) {
    Color d = ib.read(lid);
    d.c *= half(k);
    tg[0] = d.c.x;
    ib.write(d, lid);
}

struct Explicit { half4 kept; };
kernel void explicit_t(imageblock<Explicit, imageblock_layout_explicit> ib, ushort2 t [[thread_position_in_threadgroup]]) {
    ib.data(t)->kept = half4(1);
}
)MSL";

struct Quad { float ndc[4], color[4], z[4]; };
static Quad leftHalf(float r, float g, float b, float a, float z = 0) { return {{-1, -1, 0, 1}, {r, g, b, a}, {z}}; }
static Quad whole(float r, float g, float b, float a, float z = 0) { return {{-1, -1, 1, 1}, {r, g, b, a}, {z}}; }

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;
static bool ours;       // the device under test is this plug-in's
static int failures;    // of the running case

static bool expect(bool ok, const char *format, ...) __attribute__((format(printf, 2, 3)));
static bool expect(bool ok, const char *format, ...) {
    if (ok) return true;
    failures++;
    if (failures <= 12) {
        va_list ap;
        va_start(ap, format);
        printf("    ");
        vprintf(format, ap);
        printf("\n");
        va_end(ap);
    }
    return false;
}

struct Pixel { float c[4]; };

static size_t texelBytes(MTLPixelFormat f) { return f == MTLPixelFormatRGBA16Float ? 8 : 4; }
static float fromSRGB(float v) { return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f); }
static Pixel decode(MTLPixelFormat f, const uint8_t *p) {
    uint32_t w;
    memcpy(&w, p, 4);
    switch (f) {
        case MTLPixelFormatR32Float: { float v; memcpy(&v, p, 4); return {{v, 0, 0, 1}}; }
        case MTLPixelFormatRGBA16Float: {
            __fp16 h[4];
            memcpy(h, p, 8);
            return {{h[0], h[1], h[2], h[3]}};
        }
        case MTLPixelFormatRGB10A2Unorm: return {{(w & 1023) / 1023.f, (w >> 10 & 1023) / 1023.f, (w >> 20 & 1023) / 1023.f, (w >> 30) / 3.f}};
        case MTLPixelFormatBGR10A2Unorm: return {{(w >> 20 & 1023) / 1023.f, (w >> 10 & 1023) / 1023.f, (w & 1023) / 1023.f, (w >> 30) / 3.f}};
        default: break;
    }
    Pixel x = {{p[0] / 255.f, p[1] / 255.f, p[2] / 255.f, p[3] / 255.f}};
    if (f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB) std::swap(x.c[0], x.c[2]);
    if (f == MTLPixelFormatRGBA8Unorm_sRGB || f == MTLPixelFormatBGRA8Unorm_sRGB)
        for (int i = 0; i < 3; i++) x.c[i] = fromSRGB(x.c[i]);
    return x;
}
static float tolerance(MTLPixelFormat f) {
    return f == MTLPixelFormatRGBA16Float ? 0.002f : f == MTLPixelFormatR32Float ? 0 : 0.012f;
}

static id<MTLTexture> target(MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLStorageMode mode = MTLStorageModePrivate) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = mode;
    return [dev newTextureWithDescriptor:d];
}
static id<MTLFunction> function(NSString *name) {
    if ([name isEqual:@"bind_t"]) {
        MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
        const float k = 0.25f;
        [v setConstantValue:&k type:MTLDataTypeFloat atIndex:0];
        NSError *e = nil;
        id<MTLFunction> f = [lib newFunctionWithName:name constantValues:v error:&e];
        if (!f) printf("    bind_t: %s\n", e.localizedDescription.UTF8String);
        return f;
    }
    return [lib newFunctionWithName:name];
}
static MTLTileRenderPipelineDescriptor *tileDescriptor(NSString *name, std::vector<MTLPixelFormat> formats) {
    MTLTileRenderPipelineDescriptor *d = [MTLTileRenderPipelineDescriptor new];
    d.tileFunction = function(name);
    for (size_t i = 0; i < formats.size(); i++) d.colorAttachments[i].pixelFormat = formats[i];
    return d;
}
static id<MTLRenderPipelineState> tileState(NSString *name, std::vector<MTLPixelFormat> formats) {
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithTileDescriptor:tileDescriptor(name, formats)
                                                                         options:MTLPipelineOptionNone reflection:nil error:&e];
    expect(s != nil, "no state of %s: %s", name.UTF8String, e.localizedDescription.UTF8String ?: "no error either");
    return s;
}
static id<MTLRenderPipelineState> drawState(NSString *fragment, std::vector<MTLPixelFormat> formats, bool add = false, bool depth = false) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = function(@"rect_v");
    d.fragmentFunction = function(fragment);
    for (size_t i = 0; i < formats.size(); i++) d.colorAttachments[i].pixelFormat = formats[i];
    // Only color 0 is drawn into
    for (size_t i = 1; i < formats.size(); i++) d.colorAttachments[i].writeMask = MTLColorWriteMaskNone;
    if (add) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].sourceAlphaBlendFactor = d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    }
    if (depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    NSError *e = nil;
    id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithDescriptor:d error:&e];
    expect(s != nil, "no state of %s: %s", fragment.UTF8String, e.localizedDescription.UTF8String ?: "?");
    return s;
}
static MTLRenderPassDescriptor *pass(id<MTLTexture> t, MTLLoadAction load = MTLLoadActionClear, MTLClearColor clear = MTLClearColorMake(0, 0, 0, 1)) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = load;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = clear;
    return p;
}
static void draw(id<MTLRenderCommandEncoder> e, const Quad &r) {
    [e setVertexBytes:&r length:sizeof r atIndex:0];
    [e setFragmentBytes:&r length:sizeof r atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
}
static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    expect(cb.status == MTLCommandBufferStatusCompleted, "command buffer: status %lu, %s", (unsigned long)cb.status,
           cb.error.localizedDescription.UTF8String ?: "no error");
}
// One pass, encoded by `body`, and waited for
static void run(MTLRenderPassDescriptor *p, const std::function<void(id<MTLRenderCommandEncoder>)> &body) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    if (!expect(e != nil, "no render encoder")) return;
    body(e);
    [e endEncoding];
    finish(cb);
}
static std::vector<Pixel> read(id<MTLTexture> t, NSUInteger slice = 0, NSUInteger level = 0, NSUInteger plane = 0) {
    const NSUInteger w = MAX(t.width >> level, 1u), h = MAX(t.height >> level, 1u), row = w * texelBytes(t.pixelFormat);
    id<MTLBuffer> b = [dev newBufferWithLength:row * h options:MTLResourceStorageModeShared];
    memset(b.contents, 0xEE, b.length);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, plane) sourceSize:MTLSizeMake(w, h, 1)
              toBuffer:b destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * h];
    [e endEncoding];
    finish(cb);
    std::vector<Pixel> out(w * h);
    for (NSUInteger i = 0; i < w * h; i++) out[i] = decode(t.pixelFormat, (const uint8_t *)b.contents + i * texelBytes(t.pixelFormat));
    return out;
}
// Fills every texel of the slice, level and plane with `value` in a pass of its own
static void fill(id<MTLTexture> t, MTLClearColor value, NSUInteger slice = 0, NSUInteger level = 0, NSUInteger plane = 0) {
    MTLRenderPassDescriptor *p = pass(t, MTLLoadActionClear, value);
    p.colorAttachments[0].slice = slice;
    p.colorAttachments[0].level = level;
    p.colorAttachments[0].depthPlane = plane;
    run(p, [](id<MTLRenderCommandEncoder>) {});
}
static void check(id<MTLTexture> t, const char *what, const std::function<Pixel(NSUInteger, NSUInteger)> &want,
                  NSUInteger slice = 0, NSUInteger level = 0, NSUInteger plane = 0) {
    const std::vector<Pixel> got = read(t, slice, level, plane);
    const NSUInteger w = MAX(t.width >> level, 1u);
    const int channels = t.pixelFormat == MTLPixelFormatR32Float ? 1 : 4;
    int wrong = 0;
    for (NSUInteger i = 0; i < got.size(); i++) {
        const Pixel e = want(i % w, i / w);
        bool same = true;
        for (int c = 0; c < channels; c++) same &= fabsf(got[i].c[c] - e.c[c]) <= tolerance(t.pixelFormat);
        if (!same && !wrong++)
            expect(false, "%s: pixel (%lu, %lu) is (%g, %g, %g, %g), not (%g, %g, %g, %g)", what, (unsigned long)(i % w),
                   (unsigned long)(i / w), got[i].c[0], got[i].c[1], got[i].c[2], got[i].c[3], e.c[0], e.c[1], e.c[2], e.c[3]);
    }
    if (wrong > 1) printf("    %s: %d of %zu pixels are wrong\n", what, wrong, got.size());
}
static void check(id<MTLTexture> t, const char *what, Pixel want) {
    check(t, what, [=](NSUInteger, NSUInteger) { return want; });
}

/* ---- pipelines ---- */

static void checkBinding(NSArray<id<MTLBinding>> *list, NSString *name, MTLBindingType type, MTLBindingAccess access) {
    for (id<MTLBinding> b in list) {
        if (![b.name isEqual:name]) continue;
        expect(b.type == type && b.access == access && b.index == 0 && b.used && b.argument,
               "binding %s: type %ld access %lu index %lu used %d argument %d", name.UTF8String, (long)b.type,
               (unsigned long)b.access, (unsigned long)b.index, b.used, b.argument);
        if (type == MTLBindingTypeThreadgroupMemory) {
            id<MTLThreadgroupBinding> t = (id<MTLThreadgroupBinding>)b;
            expect(t.threadgroupMemoryAlignment == 4 && t.threadgroupMemoryDataSize == 4, "tg: alignment %lu, size %lu",
                   (unsigned long)t.threadgroupMemoryAlignment, (unsigned long)t.threadgroupMemoryDataSize);
        } else if (type == MTLBindingTypeBuffer) {
            id<MTLBufferBinding> k = (id<MTLBufferBinding>)b;
            expect(k.bufferAlignment == 4 && k.bufferDataSize == 4 && k.bufferDataType == MTLDataTypeFloat, "k: alignment %lu, size %lu, type %lu",
                   (unsigned long)k.bufferAlignment, (unsigned long)k.bufferDataSize, (unsigned long)k.bufferDataType);
        }
        return;
    }
    expect(false, "no binding %s", name.UTF8String);
}
static void checkReflection(const char *form, MTLRenderPipelineReflection *r) {
    if (!expect(r != nil, "%s: no reflection", form)) return;
    expect(r.vertexBindings && r.vertexBindings.count == 0 && r.fragmentBindings && r.fragmentBindings.count == 0,
           "%s: the vertex and fragment lists are not empty", form);
    expect(r.tileBindings.count == 3, "%s: %lu tile bindings, not 3", form, (unsigned long)r.tileBindings.count);
    checkBinding(r.tileBindings, @"ib", MTLBindingTypeImageblock, MTLBindingAccessReadOnly);
    checkBinding(r.tileBindings, @"tg", MTLBindingTypeThreadgroupMemory, MTLBindingAccessReadWrite);
    checkBinding(r.tileBindings, @"k", MTLBindingTypeBuffer, MTLBindingAccessReadOnly);
}
static void checkState(const char *form, id<MTLRenderPipelineState> s, NSError *e) {
    if (!expect(s != nil, "%s: no state: %s", form, e.localizedDescription.UTF8String ?: "no error either")) return;
    expect(!e, "%s: a state and an error", form);
    expect([s.label isEqual:@"a tile"], "%s: label %s", form, s.label.UTF8String ?: "nil");
    expect(s.device == dev, "%s: another device", form);
    expect([s conformsToProtocol:@protocol(MTLRenderPipelineState)], "%s: %s is no MTLRenderPipelineState", form, object_getClassName(s));
}

static void test_create() {
    MTLTileRenderPipelineDescriptor *d = tileDescriptor(@"reflection_t", {MTLPixelFormatRGBA8Unorm});
    d.label = @"a tile";
    d.threadgroupSizeMatchesTileSize = YES;
    NSError *e = nil;
    MTLRenderPipelineReflection *r = nil;
    // error: alone is SPI of the device, which Metal's own classes call
    if (ours) checkState("error:", ((id(*)(id, SEL, id, NSError **))objc_msgSend)(
                             dev, sel_registerName("newRenderPipelineStateWithTileDescriptor:error:"), d, &e), e);
    e = nil;
    checkState("options:none", [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionNone reflection:&r error:&e], e);
    expect(!r, "a reflection for MTLPipelineOptionNone");
    e = nil;
    checkState("options:info", [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo reflection:&r error:&e], e);
    checkReflection("options:info", r);

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block id<MTLRenderPipelineState> made = nil;
    __block MTLRenderPipelineReflection *refl = nil;
    __block NSError *err = nil;
    [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo
                                completionHandler:^(id<MTLRenderPipelineState> s, MTLRenderPipelineReflection *x, NSError *y) {
        made = s; refl = x; err = y;
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    checkState("options:completionHandler:", made, err);
    checkReflection("options:completionHandler:", refl);
    if (ours) {
        made = nil; err = nil;
        ((void (*)(id, SEL, id, id))objc_msgSend)(dev, sel_registerName("newRenderPipelineStateWithTileDescriptor:completionHandler:"), d,
                                                  ^(id<MTLRenderPipelineState> s, NSError *y) {
            made = s; err = y;
            dispatch_semaphore_signal(done);
        });
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        checkState("completionHandler:", made, err);
    }
}

static void test_state() {
    // Limits, as an Apple M3 Max answers them
    const NSUInteger limits[][2] = {{1024, 1024}, {512, 512}, {1000, 960}};
    for (const auto &l : limits) {
        MTLTileRenderPipelineDescriptor *d = tileDescriptor(@"double_t", {MTLPixelFormatR32Float});
        d.maxTotalThreadsPerThreadgroup = l[0];
        NSError *e = nil;
        id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithTileDescriptor:d options:0 reflection:nil error:&e];
        if (!expect(s != nil, "no state: %s", e.localizedDescription.UTF8String ?: "?")) return;
        expect(s.maxTotalThreadsPerThreadgroup == l[1], "a limit of %lu answers %lu, not %lu", (unsigned long)l[0],
               (unsigned long)s.maxTotalThreadsPerThreadgroup, (unsigned long)l[1]);
        expect(!s.threadgroupSizeMatchesTileSize, "threadgroupSizeMatchesTileSize without asking");
        expect(s.imageblockSampleLength == 4, "imageblockSampleLength %lu", (unsigned long)s.imageblockSampleLength);
        NSUInteger n = [s imageblockMemoryLengthForDimensions:MTLSizeMake(32, 16, 1)];
        expect(n == 4 * 32 * 16, "imageblockMemoryLengthForDimensions: %lu", (unsigned long)n);
        const MTLSize r = s.requiredThreadsPerTileThreadgroup;
        expect(!r.width && !r.height && !r.depth, "a required size without asking");
    }
    MTLTileRenderPipelineDescriptor *d = tileDescriptor(@"double_t", {MTLPixelFormatR32Float});
    d.threadgroupSizeMatchesTileSize = YES;
    d.requiredThreadsPerThreadgroup = MTLSizeMake(32, 32, 1);
    id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithTileDescriptor:d options:0 reflection:nil error:nil];
    if (expect(s != nil, "no state of the tile's size")) {
        const MTLSize r = s.requiredThreadsPerTileThreadgroup;
        expect(s.threadgroupSizeMatchesTileSize, "threadgroupSizeMatchesTileSize is lost");
        expect(r.width == 32 && r.height == 32 && r.depth == 1, "required %lux%lux%lu", (unsigned long)r.width,
               (unsigned long)r.height, (unsigned long)r.depth);
    }
    id<MTLRenderPipelineState> drawing = drawState(@"color_f", {MTLPixelFormatRGBA8Unorm});
    const MTLSize r = drawing.requiredThreadsPerTileThreadgroup;
    expect(drawing.maxTotalThreadsPerThreadgroup == 0 && !drawing.threadgroupSizeMatchesTileSize && !r.width && !r.height && !r.depth,
           "a drawing state answers for a tile function");
    MTLRenderPipelineReflection *refl = nil;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = function(@"rect_v");
    rd.fragmentFunction = function(@"color_f");
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    [dev newRenderPipelineStateWithDescriptor:rd options:MTLPipelineOptionBindingInfo reflection:&refl error:nil];
    expect(refl.tileBindings && refl.tileBindings.count == 0, "a drawing state's tileBindings are no empty array");
}

// Refused here by name, in the form with a result and in the one with a handler
static void refused(const char *what, MTLTileRenderPipelineDescriptor *d, const char *names) {
    NSError *e = nil;
    MTLRenderPipelineReflection *r = nil;
    id<MTLRenderPipelineState> s = [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo reflection:&r error:&e];
    expect(!s && !r && e, "%s: %s", what, s ? "is made" : "no error");
    expect(strstr(e.localizedDescription.UTF8String ?: "", names), "%s: the error does not name %s: %s", what, names, e.localizedDescription.UTF8String ?: "nil");
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [dev newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo
                                completionHandler:^(id<MTLRenderPipelineState> s2, MTLRenderPipelineReflection *r2, NSError *e2) {
        expect(!s2 && !r2 && strstr(e2.localizedDescription.UTF8String ?: "", names), "%s: the handler got %s", what,
               s2 ? "a state" : e2.localizedDescription.UTF8String ?: "no error");
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
}
static void test_refused() {
    if (!ours) return;
    MTLTileRenderPipelineDescriptor *d = tileDescriptor(@"rotate_t", {MTLPixelFormatRGBA8Unorm});
    d.rasterSampleCount = 4;
    refused("a multisampled descriptor", d, "TileShading");
    refused("a standalone explicit imageblock", tileDescriptor(@"explicit_t", {MTLPixelFormatRGBA8Unorm}), "ExplicitImageblock");
    refused("a fragment function", tileDescriptor(@"fetch_f", {MTLPixelFormatRGBA8Unorm}), "StageMismatch");
    refused("a format with no storage form", tileDescriptor(@"rotate_t", {MTLPixelFormatRG11B10Float}), "TileShading");
    refused("no function", [MTLTileRenderPipelineDescriptor new], "tileFunction");
}

/* ---- passes ---- */

static void test_tile_size() {
    const NSUInteger sizes[][4] = {{0, 0, 32, 32}, {16, 16, 16, 16}, {32, 16, 32, 16}, {32, 32, 32, 32}};
    for (const auto &z : sizes) {
        if (!ours && !z[0]) continue;   // Metal's own choice is not documented
        MTLRenderPassDescriptor *p = pass(target(MTLPixelFormatRGBA8Unorm, 64, 64));
        p.tileWidth = z[0];
        p.tileHeight = z[1];
        run(p, [&](id<MTLRenderCommandEncoder> e) {
            expect(e.tileWidth == z[2] && e.tileHeight == z[3], "%lux%lu gives %lux%lu", (unsigned long)z[0], (unsigned long)z[1],
                   (unsigned long)e.tileWidth, (unsigned long)e.tileHeight);
        });
    }
}

// draw, dispatch, and the same draw with nothing set again; then one that fetches the framebuffer
static void test_order() {
    const MTLPixelFormat formats[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB,
                                      MTLPixelFormatBGRA8Unorm_sRGB, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatBGR10A2Unorm,
                                      MTLPixelFormatRGBA16Float};
    for (MTLPixelFormat f : formats) {
        char what[64];
        id<MTLRenderPipelineState> add = drawState(@"color_f", {f}, true), fetch = drawState(@"fetch_f", {f}), rotate = tileState(@"rotate_t", {f});
        if (!add || !fetch || !rotate) continue;
        for (int last = 0; last < 3; last++) {
            id<MTLTexture> t = target(f, 64, 48);
            MTLRenderPassDescriptor *p = pass(t);
            p.imageblockSampleLength = 8;   // sizes explicit imageblocks only: it must change nothing
            run(p, [&](id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:add];
                draw(e, leftHalf(0.2, 0.4, 0.3, 0));
                [e setRenderPipelineState:rotate];
                [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
                if (last == 1) [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                if (last == 2) {
                    [e setRenderPipelineState:fetch];
                    draw(e, whole(0.1, 0.1, 0.1, 0.5));
                }
            });
            snprintf(what, sizeof what, "format %lu, %s", (unsigned long)f, last == 0 ? "dispatch last" : last == 1 ? "blended draw" : "fetching draw");
            check(t, what, [&](NSUInteger x, NSUInteger) -> Pixel {
                const bool l = x < 32;
                if (last == 0) return l ? Pixel{{0.4, 0.3, 0.2, 1}} : Pixel{{0, 0, 0, 1}};
                if (last == 1) return l ? Pixel{{0.6, 0.7, 0.5, 1}} : Pixel{{0, 0, 0, 1}};
                return l ? Pixel{{0.3, 0.25, 0.2, 1}} : Pixel{{0.1, 0.1, 0.1, 1}};
            });
        }
    }
}

// The dispatch as the first command, of each load action, and two in a row
static void test_first() {
    id<MTLRenderPipelineState> twice = tileState(@"double_t", {MTLPixelFormatR32Float});
    id<MTLRenderPipelineState> set = tileState(@"set_t", {MTLPixelFormatRGBA16Float});
    if (!twice || !set) return;
    const MTLSize all = MTLSizeMake(32, 32, 1);
    id<MTLTexture> t = target(MTLPixelFormatR32Float, 64, 64);
    MTLRenderPassDescriptor *p = pass(t, MTLLoadActionClear, MTLClearColorMake(3, 0, 0, 0));
    p.tileWidth = p.tileHeight = 32;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:twice];
        [e dispatchThreadsPerTile:all];
    });
    check(t, "first in a cleared pass", Pixel{{7}});
    p = pass(t, MTLLoadActionLoad);
    p.tileWidth = p.tileHeight = 32;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:twice];
        [e dispatchThreadsPerTile:all];
        [e dispatchThreadsPerTile:all];
    });
    check(t, "two in a loaded pass", Pixel{{31}});
    id<MTLTexture> u = target(MTLPixelFormatRGBA16Float, 64, 64);
    p = pass(u, MTLLoadActionDontCare);
    p.tileWidth = p.tileHeight = 32;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        const float c[4] = {5, 6, 7, 8};
        [e setTileBytes:c length:sizeof c atIndex:0];
        [e setRenderPipelineState:set];
        [e dispatchThreadsPerTile:all];
    });
    check(u, "first in a pass that loads nothing", Pixel{{5, 6, 7, 8}});
}

// 40x24 in tiles of 16x16: three across and two down, the last ones partial
static void test_grid() {
    id<MTLRenderPipelineState> grid = tileState(@"grid_t", {MTLPixelFormatR32Float}), quad = tileState(@"quad_t", {MTLPixelFormatR32Float});
    if (!grid || !quad) return;
    auto want = [](NSUInteger x, NSUInteger y) -> Pixel { return {{5.f + x % 16 + y % 16 * 100 + x / 16 * 10000 + y / 16 * 100000}}; };
    id<MTLBuffer> threads = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    auto body = [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:grid];
        [e setTileBuffer:threads offset:0 atIndex:0];
        [e dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
    };
    id<MTLTexture> t = target(MTLPixelFormatR32Float, 40, 24);
    MTLRenderPassDescriptor *p = pass(t, MTLLoadActionClear, MTLClearColorMake(5, 0, 0, 0));
    p.tileWidth = p.tileHeight = 16;
    run(p, body);
    check(t, "partial tiles", want);
    const uint32_t *n = (const uint32_t *)threads.contents;
    for (int i = 0; i < 64; i++) {
        const uint32_t w = i % 8 < 3 && i / 8 < 2 ? 256 : 0;
        expect(n[i] == w, "tile (%d, %d) ran %u threads, not %u", i % 8, i / 8, n[i], w);
    }

    // The same area of a larger texture: nothing outside it changes
    id<MTLTexture> large = target(MTLPixelFormatR32Float, 64, 64);
    fill(large, MTLClearColorMake(5, 0, 0, 0));
    p = pass(large, MTLLoadActionLoad);
    p.tileWidth = p.tileHeight = 16;
    p.renderTargetWidth = 40;
    p.renderTargetHeight = 24;
    run(p, body);
    check(large, "a render target smaller than its texture", [&](NSUInteger x, NSUInteger y) { return x < 40 && y < 24 ? want(x, y) : Pixel{{5}}; });

    p = pass(t);
    p.tileWidth = p.tileHeight = 16;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:quad];
        [e dispatchThreadsPerTile:MTLSizeMake(8, 8, 1)];
    });
    check(t, "fewer threads than pixels", [](NSUInteger x, NSUInteger y) -> Pixel { return {{x % 16 / 2 + y % 16 / 2 * 100 + 80000.f}}; });
}

static void test_subresource() {
    id<MTLRenderPipelineState> twice = tileState(@"double_t", {MTLPixelFormatR32Float});
    if (!twice) return;
    auto dispatch = [&](id<MTLTexture> t, NSUInteger slice, NSUInteger level, NSUInteger plane) {
        MTLRenderPassDescriptor *p = pass(t, MTLLoadActionLoad);
        p.colorAttachments[0].slice = slice;
        p.colorAttachments[0].level = level;
        p.colorAttachments[0].depthPlane = plane;
        p.tileWidth = p.tileHeight = 16;
        run(p, [&](id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:twice];
            [e dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        });
    };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:80 height:48 mipmapped:NO];
    d.textureType = MTLTextureType2DArray;
    d.arrayLength = 4;
    d.mipmapLevelCount = 2;
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> array = [dev newTextureWithDescriptor:d];
    for (NSUInteger s = 0; s < 4; s++)
        for (NSUInteger l = 0; l < 2; l++) fill(array, MTLClearColorMake(10 * s + l, 0, 0, 0), s, l);
    dispatch(array, 2, 1, 0);
    for (NSUInteger s = 0; s < 4; s++)
        for (NSUInteger l = 0; l < 2; l++) {
            char what[48];
            snprintf(what, sizeof what, "slice %lu level %lu", (unsigned long)s, (unsigned long)l);
            const float v = 10 * s + l;
            check(array, what, [&](NSUInteger, NSUInteger) { return Pixel{{s == 2 && l == 1 ? v * 2 + 1 : v}}; }, s, l);
        }
    d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:32 height:32 mipmapped:NO];
    d.textureType = MTLTextureType3D;
    d.depth = 4;
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> volume = [dev newTextureWithDescriptor:d];
    for (NSUInteger z = 0; z < 4; z++) fill(volume, MTLClearColorMake(z, 0, 0, 0), 0, 0, z);
    dispatch(volume, 0, 0, 2);
    for (NSUInteger z = 0; z < 4; z++) {
        char what[48];
        snprintf(what, sizeof what, "depth plane %lu", (unsigned long)z);
        check(volume, what, [&](NSUInteger, NSUInteger) { return Pixel{{z == 2 ? 5.f : z}}; }, 0, 0, z);
    }
}

// A second attachment: read by the function, of another format, and one kept in tile memory alone
static void test_attachments() {
    id<MTLRenderPipelineState> mixed = tileState(@"mixed_t", {MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Float});
    id<MTLRenderPipelineState> second = tileState(@"second_t", {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm});
    id<MTLRenderPipelineState> rotate = tileState(@"rotate_t", {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm});
    if (!mixed || !second || !rotate) return;
    id<MTLTexture> a = target(MTLPixelFormatRGBA8Unorm, 40, 40), f = target(MTLPixelFormatR32Float, 40, 40);
    MTLRenderPassDescriptor *p = pass(a, MTLLoadActionClear, MTLClearColorMake(0.8, 0, 0, 1));
    p.colorAttachments[1].texture = f;
    p.colorAttachments[1].loadAction = MTLLoadActionClear;
    p.colorAttachments[1].clearColor = MTLClearColorMake(0.4, 0, 0, 0);
    p.colorAttachments[1].storeAction = MTLStoreActionStore;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:mixed];
        [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
    });
    check(a, "two formats, the first", Pixel{{0.4, 0.4, 0.4, 0.4}});
    const std::vector<Pixel> got = read(f);
    expect(fabsf(got[0].c[0] - 80) < 0.2 && fabsf(got.back().c[0] - 80) < 0.2, "two formats, the second: %g and %g, not 80", got[0].c[0], got.back().c[0]);

    for (int reached = 0; reached < 2; reached++) {
        id<MTLTexture> kept = target(MTLPixelFormatRGBA8Unorm, 40, 40, MTLStorageModeMemoryless);
        if (!expect(kept != nil, "no memoryless texture")) return;
        p = pass(a, MTLLoadActionClear, MTLClearColorMake(0.2, 0.4, 0.6, 1));
        p.colorAttachments[1].texture = kept;
        p.colorAttachments[1].loadAction = MTLLoadActionClear;
        p.colorAttachments[1].clearColor = MTLClearColorMake(1, 0.8, 0, 1);
        p.colorAttachments[1].storeAction = MTLStoreActionDontCare;
        run(p, [&](id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:rotate];
            [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
            if (!reached) return;
            // Its contents have passed one interruption when they are read
            [e setRenderPipelineState:second];
            [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
        });
        check(a, reached ? "a memoryless attachment, read" : "beside a memoryless attachment", reached ? Pixel{{1, 0.8, 0, 1}} : Pixel{{0.4, 0.6, 0.2, 1}});
    }
}

// Depth and a counting visibility result go on across the dispatch
static void test_depth_and_visibility() {
    id<MTLRenderPipelineState> color = drawState(@"color_f", {MTLPixelFormatRGBA8Unorm}, false, true), rotate = tileState(@"rotate_t", {MTLPixelFormatRGBA8Unorm});
    if (!color || !rotate) return;
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> less = [dev newDepthStencilStateWithDescriptor:dd];
    for (int memoryless = 0; memoryless < 2; memoryless++) {
        id<MTLTexture> t = target(MTLPixelFormatRGBA8Unorm, 64, 40);
        id<MTLBuffer> counts = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(counts.contents, 0xFF, 16);
        MTLRenderPassDescriptor *p = pass(t);
        p.depthAttachment.texture = target(MTLPixelFormatDepth32Float, 64, 40, memoryless ? MTLStorageModeMemoryless : MTLStorageModePrivate);
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.clearDepth = 1;
        p.depthAttachment.storeAction = MTLStoreActionDontCare;
        p.visibilityResultBuffer = counts;
        run(p, [&](id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:color];
            [e setDepthStencilState:less];
            [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
            draw(e, leftHalf(0.2, 0.4, 0.6, 1, 0.25));
            [e setRenderPipelineState:rotate];
            [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
            draw(e, whole(1, 0, 0, 1, 0.5));   // behind the left half
        });
        check(t, memoryless ? "memoryless depth" : "depth", [](NSUInteger x, NSUInteger) { return x < 32 ? Pixel{{0.4, 0.6, 0.2, 1}} : Pixel{{1, 0, 0, 1}}; });
        const uint64_t n = ((const uint64_t *)counts.contents)[1];
        expect(n == 64 * 40, "the visibility result is %llu, not %d", (unsigned long long)n, 64 * 40);
    }
}

// Every state of the encoder that a draw reads, set once before the dispatch
static void test_state_kept() {
    id<MTLRenderPipelineState> add = drawState(@"color_f", {MTLPixelFormatRGBA16Float}, true), rotate = tileState(@"rotate_t", {MTLPixelFormatRGBA16Float});
    if (!add || !rotate) return;
    id<MTLTexture> t = target(MTLPixelFormatRGBA16Float, 64, 64);
    run(pass(t, MTLLoadActionClear, MTLClearColorMake(0, 0, 0, 0)), [&](id<MTLRenderCommandEncoder> e) {
        const Quad r = whole(1, 2, 3, 4);
        id<MTLBuffer> b = [dev newBufferWithBytes:&r length:sizeof r options:MTLResourceStorageModeShared];
        [e setRenderPipelineState:rotate];
        [e setRenderPipelineState:add];
        [e setVertexBuffer:b offset:0 atIndex:0];
        [e setFragmentBuffer:b offset:0 atIndex:0];
        [e setViewport:MTLViewport{8, 8, 40, 40, 0, 1}];
        [e setScissorRect:MTLScissorRect{0, 0, 24, 64}];
        [e setCullMode:MTLCullModeNone];
        // The tile state set before the drawing one is the dispatch's, or is set again as Metal needs it
        [e setRenderPipelineState:rotate];
        [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    check(t, "viewport, scissor and buffers", [](NSUInteger x, NSUInteger y) {
        return x >= 8 && x < 24 && y >= 8 && y < 48 ? Pixel{{3, 5, 4, 8}} : Pixel{{0, 0, 0, 0}};
    });
}

// A window's drawable is a texture over an IOSurface, which the CPU reads here; most apps render it beside a depth texture
static void test_surface() {
    const MTLPixelFormat f = MTLPixelFormatBGRA8Unorm;
    const int w = 80, h = 48;
    for (int depth = 0; depth < 2; depth++) {
        id<MTLRenderPipelineState> add = drawState(@"color_f", {f}, true, depth), rotate = tileState(@"rotate_t", {f});
        if (!add || !rotate) return;
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> t = [dev newTextureWithDescriptor:d iosurface:surface plane:0];
        if (expect(t != nil, "no texture over the surface")) {
            MTLRenderPassDescriptor *p = pass(t);
            if (depth) p.depthAttachment.texture = target(MTLPixelFormatDepth32Float, w, h);
            run(p, [&](id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:add];
                draw(e, leftHalf(0.2, 0.4, 0.3, 0));
                [e setRenderPipelineState:rotate];
                [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            });
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
            for (int x : {0, 39, 40, 79}) {
                const Pixel p = decode(f, (const uint8_t *)IOSurfaceGetBaseAddress(surface) + 47 * IOSurfaceGetBytesPerRow(surface) + x * 4);
                const Pixel want = x < 40 ? Pixel{{0.6, 0.7, 0.5, 1}} : Pixel{{0, 0, 0, 1}};
                for (int c = 0; c < 4; c++)
                    expect(fabsf(p.c[c] - want.c[c]) <= tolerance(f), "the surface's pixel (%d, 47)%s, channel %d: %g, not %g", x,
                           depth ? " beside a depth texture" : "", c, p.c[c], want.c[c]);
            }
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        }
        CFRelease(surface);
    }
}

static id<MTLTexture> levels(std::vector<std::vector<float>> values) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float
                                                                                 width:1u << (values.size() - 1) height:1 mipmapped:NO];
    if (values.size() == 1) d.width = values[0].size();
    d.mipmapLevelCount = values.size();
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:d];
    for (size_t l = 0; l < values.size(); l++) {
        const NSUInteger w = MAX(t.width >> l, 1u);
        std::vector<float> row(w);
        for (NSUInteger x = 0; x < w; x++) row[x] = values[l][x % values[l].size()];
        [t replaceRegion:MTLRegionMake2D(0, 0, w, 1) mipmapLevel:l withBytes:row.data() bytesPerRow:w * 4];
    }
    return t;
}

// Every setter of the tile stage, one at a time and in ranges
static void test_bindings() {
    const MTLPixelFormat f = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> bind = tileState(@"bind_t", {f}), color = drawState(@"color_f", {f});
    if (!bind || !color) return;
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    id<MTLSamplerState> linear = [dev newSamplerStateWithDescriptor:sd];
    sd.mipFilter = MTLSamplerMipFilterNearest;
    id<MTLSamplerState> mip = [dev newSamplerStateWithDescriptor:sd];
    id<MTLTexture> t0 = levels({{1, 3}}), t1 = levels({{10}, {20}, {30}, {40}});

    // A buffer that starts inside its heap
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 1 << 20;
    hd.storageMode = MTLStorageModeShared;
    id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
    id<MTLBuffer> before = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> placed = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> plain = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    if (!expect(before && placed && plain, "no buffers")) return;
    memset(before.contents, 0, 4096);
    ((float *)placed.contents)[0] = 1000;
    ((float *)placed.contents)[64] = 0.5;
    ((float *)plain.contents)[0] = 2000;
    ((float *)plain.contents)[64] = 0.125;
    for (int ranges = 0; ranges < 2; ranges++) {
        id<MTLTexture> t = target(f, 48, 48);
        id<MTLBuffer> rect = [dev newBufferWithLength:sizeof(Quad) options:MTLResourceStorageModeShared];
        run(pass(t), [&](id<MTLRenderCommandEncoder> e) {
            const float bytes = 0.25;
            if (ranges) {
                const id<MTLBuffer> buffers[] = {placed, plain};
                const NSUInteger offsets[] = {256, 256};
                [e setTileBuffers:buffers offsets:offsets withRange:NSMakeRange(0, 2)];
                const id<MTLTexture> textures[] = {t0, t1};
                [e setTileTextures:textures withRange:NSMakeRange(0, 2)];
                const id<MTLSamplerState> samplers[] = {linear, mip};
                [e setTileSamplerStates:samplers withRange:NSMakeRange(0, 2)];
                const float mins[] = {0, 0}, maxs[] = {1000, 1};
                [e setTileSamplerStates:samplers lodMinClamps:mins lodMaxClamps:maxs withRange:NSMakeRange(0, 2)];
                [e setRenderPipelineState:bind];
            } else {
                [e setRenderPipelineState:bind];
                [e setTileBuffer:placed offset:0 atIndex:0];
                [e setTileBufferOffset:256 atIndex:0];
                [e setTileBuffer:plain offset:256 atIndex:1];
                [e setTileTexture:t0 atIndex:0];
                [e setTileTexture:t1 atIndex:1];
                [e setTileSamplerState:linear atIndex:0];
                [e setTileSamplerState:mip lodMinClamp:0 lodMaxClamp:1 atIndex:1];
            }
            [e setTileBytes:&bytes length:sizeof bytes atIndex:2];
            [e setTileBuffer:rect offset:0 atIndex:3];
            [e useResource:rect usage:MTLResourceUsageRead | MTLResourceUsageWrite stages:MTLRenderStageTile | MTLRenderStageVertex];
            [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
            // The rectangle the tile function wrote, read by the next draw's functions
            [e setRenderPipelineState:color];
            [e setVertexBuffer:rect offset:0 atIndex:0];
            [e setFragmentBuffer:rect offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        });
        check(t, ranges ? "bound in ranges" : "bound one by one", [](NSUInteger x, NSUInteger) {
            return x < 24 ? Pixel{{9, 8, 7, 6}} : Pixel{{0.875, 2, 20, 3.25}};
        });
        const Quad *r = (const Quad *)rect.contents;
        expect(r->color[0] == 9 && r->ndc[0] == -1, "the buffer the tile function wrote does not reach the CPU");
    }
}

// A texture the tile function writes, read by a later draw
static void test_texture_write() {
    const MTLPixelFormat f = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> write = tileState(@"texture_t", {f}), show = drawState(@"texture_f", {f}), color = drawState(@"color_f", {f});
    if (!write || !show || !color) return;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> out = [dev newTextureWithDescriptor:d], t = target(f, 64, 64);
    run(pass(t, MTLLoadActionClear, MTLClearColorMake(1, 2, 3, 4)), [&](id<MTLRenderCommandEncoder> e) {
        [e setRenderPipelineState:color];
        draw(e, leftHalf(5, 6, 7, 8));
        [e setRenderPipelineState:write];
        [e setTileTexture:out atIndex:0];
        [e dispatchThreadsPerTile:MTLSizeMake(e.tileWidth, e.tileHeight, 1)];
        [e setRenderPipelineState:show];
        [e setFragmentTexture:out atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    });
    check(t, "through a texture", [](NSUInteger x, NSUInteger) { return x < 32 ? Pixel{{6, 7, 8, 9}} : Pixel{{1, 2, 3, 4}}; });
}

// Threadgroup memory is a tile's for the pass: one dispatch reads what the one before left there
static void test_threadgroup_memory() {
    id<MTLRenderPipelineState> set = tileState(@"memory_set_t", {MTLPixelFormatR32Float}), add = tileState(@"memory_add_t", {MTLPixelFormatR32Float});
    if (!set || !add) return;
    id<MTLTexture> t = target(MTLPixelFormatR32Float, 48, 32);
    MTLRenderPassDescriptor *p = pass(t);
    p.tileWidth = p.tileHeight = 16;
    p.threadgroupMemoryLength = 64;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        const MTLSize all = MTLSizeMake(16, 16, 1);
        [e setThreadgroupMemoryLength:16 offset:32 atIndex:0];
        [e setRenderPipelineState:set];
        [e dispatchThreadsPerTile:all];
        [e setRenderPipelineState:add];
        [e dispatchThreadsPerTile:all];
        [e dispatchThreadsPerTile:all];
        if (ours) {
            [e setThreadgroupMemoryLength:16 offset:64 atIndex:0];   // past the pass's 64 bytes: refused, and nothing runs
            [e dispatchThreadsPerTile:all];
        }
    });
    check(t, "kept between dispatches", [](NSUInteger x, NSUInteger y) -> Pixel { return {{1009.f + x / 16 * 10 + y / 16 * 100}}; });
}

// A dispatch this device refuses leaves the encoder as it was
static void test_refused_dispatch() {
    if (!ours) return;
    id<MTLRenderPipelineState> twice = tileState(@"double_t", {MTLPixelFormatR32Float}), color = drawState(@"color_f", {MTLPixelFormatR32Float});
    if (!twice || !color) return;
    id<MTLTexture> t = target(MTLPixelFormatR32Float, 64, 64);
    MTLRenderPassDescriptor *p = pass(t, MTLLoadActionClear, MTLClearColorMake(3, 0, 0, 0));
    p.tileWidth = p.tileHeight = 16;
    run(p, [&](id<MTLRenderCommandEncoder> e) {
        [e dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];   // no tile state yet
        [e setRenderPipelineState:twice];
        const MTLSize bad[] = {{0, 16, 1}, {16, 16, 2}, {32, 16, 1}, {15, 16, 1}};
        for (const MTLSize &z : bad) [e dispatchThreadsPerTile:z];
        [e dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [e setRenderPipelineState:color];
        draw(e, leftHalf(9, 0, 0, 0));
    });
    check(t, "after refused dispatches", [](NSUInteger x, NSUInteger) { return Pixel{{x < 32 ? 9.f : 7.f}}; });
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        setvbuf(stdout, nullptr, _IOLBF, 0);
        if (argc > 1 && strcmp(argv[1], "-")) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *e = nil;
            if (!bundle || ![bundle loadAndReturnError:&e]) {
                fprintf(stderr, "no bundle %s: %s\n", argv[1], e.localizedDescription.UTF8String ?: "?");
                return 2;
            }
            dev = [[[bundle principalClass] alloc] initWithAcceleratorPort:0];
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        if (!dev) { fprintf(stderr, "no device\n"); return 2; }
        ours = !strncmp(object_getClassName(dev), "Xcm", 3);
        printf("device: %s (%s)\n", dev.name.UTF8String, object_getClassName(dev));
        NSError *e = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.languageVersion = MTLLanguageVersion3_0;
        lib = [dev newLibraryWithSource:kSource options:options error:&e];
        if (!lib) { fprintf(stderr, "no library: %s\n", e.localizedDescription.UTF8String); return 2; }
        queue = [dev newCommandQueue];
        const struct { const char *name; void (*run)(); } cases[] = {
            {"create", test_create}, {"state", test_state}, {"refused", test_refused}, {"tile-size", test_tile_size},
            {"order", test_order}, {"first", test_first}, {"grid", test_grid}, {"subresource", test_subresource},
            {"attachments", test_attachments}, {"depth-and-visibility", test_depth_and_visibility}, {"state-kept", test_state_kept}, {"surface", test_surface},
            {"bindings", test_bindings}, {"texture-write", test_texture_write}, {"threadgroup-memory", test_threadgroup_memory},
            {"refused-dispatch", test_refused_dispatch},
        };
        int failed = 0, ran = 0;
        for (const auto &c : cases) {
            if (argc > 2 && strcmp(argv[2], c.name)) continue;
            failures = 0;
            ran++;
            @autoreleasepool { c.run(); }
            printf("%s %s\n", failures ? "FAIL" : "PASS", c.name);
            failed += failures != 0;
        }
        printf("%d of %d cases passed\n", ran - failed, ran);
        return failed || !ran ? 1 : 0;
    }
}

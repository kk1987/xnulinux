// SPDX-License-Identifier: GPL-2.0-or-later
// test_sparse: sparse textures (Apple6) through Metal's own API: tile sizes, a sparse heap, textures made in it, and
// the mapping updates of a resource state encoder, in order with the GPU work around them. It asks the device for its
// tile and assumes none, so it also runs on a Mac.
// test_sparse [XnuCpuMetal.bundle]: the device of that bundle, or without one the system's default device.
// In the guest: clang++ -fobjc-arc -O2 -std=c++20 test_sparse.mm -o test_sparse -framework Foundation -framework Metal
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <string.h>
#include <functional>
#include <string>
#include <vector>

@interface NSObject (XnuCpuMetalPlugin)
- (id)initWithAcceleratorPort:(unsigned)port;
@end

static int failures;
#define CHECK(cond, ...) do { bool ok_ = (cond); printf("%s  %s", ok_ ? "ok  " : "FAIL", #cond); printf("  " __VA_ARGS__); printf("\n"); \
                              if (!ok_) failures++; } while (0)

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static NSUInteger tileBytes;
static bool ours;   // the plug-in's device, whose tile is Vulkan's 64 KiB block

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void put(texture2d<uint, access::write> t [[texture(0)]], constant uint &base [[buffer(0)]], uint2 p [[thread_position_in_grid]])"
" { t.write(uint4(base + p.y * t.get_width() + p.x, 0, 0, 0), p); }\n"
"kernel void get(texture2d<uint, access::read> t [[texture(0)]], device uint *out [[buffer(0)]], uint2 p [[thread_position_in_grid]])"
" { out[p.y * t.get_width() + p.x] = t.read(p).x; }\n"
"kernel void resident(texture2d<uint, access::read> t [[texture(0)]], texture2d<float> s [[texture(1)]], device uint4 *out [[buffer(0)]],"
" constant uint2 *at [[buffer(1)]], uint i [[thread_position_in_grid]]) {"
" constexpr sampler nearest(filter::nearest, address::clamp_to_edge, coord::pixel);"
" sparse_color<uint4> r = t.sparse_read(at[i]); sparse_color<float4> c = s.sparse_sample(nearest, float2(at[i]) + 0.5f);"
" out[i] = uint4(r.resident(), r.value().x, c.resident(), as_type<uint>(c.value().x)); }\n"
"struct V { float4 position [[position]]; };\n"
"vertex V cover(uint i [[vertex_id]]) { return { float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1) }; }\n"
"fragment uint4 seven() { return uint4(7); }\nfragment float4 white() { return 1; }\n";

static id<MTLComputePipelineState> kernel(NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
    if (!pso) { printf("FAIL  pipeline %s: %s\n", name.UTF8String, error.localizedDescription.UTF8String); failures++; }
    return pso;
}
static id<MTLComputePipelineState> putter, getter, residency;

static id<MTLHeap> sparseHeap(NSUInteger tiles, MTLSparsePageSize page = MTLSparsePageSize16) {
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.type = MTLHeapTypeSparse;
    d.sparsePageSize = page;
    d.storageMode = MTLStorageModePrivate;
    d.size = tiles * [dev sparseTileSizeInBytesForSparsePageSize:page];
    return [dev newHeapWithDescriptor:d];
}
static MTLTextureDescriptor *described(MTLTextureType type, MTLPixelFormat format, MTLSize size, NSUInteger levels = 1, NSUInteger length = 1) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = type; d.pixelFormat = format;
    d.width = size.width; d.height = size.height; d.depth = size.depth;
    d.mipmapLevelCount = levels; d.arrayLength = length;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return d;
}
static MTLSize tileOf(MTLTextureType type, MTLPixelFormat format, NSUInteger samples = 1) {
    return [dev sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}
static MTLSize kTile;   // of a 2D R32Uint texture

static void map(id<MTLCommandBuffer> cb, id<MTLTexture> t, MTLSparseTextureMappingMode mode, MTLRegion tiles, NSUInteger level = 0, NSUInteger slice = 0) {
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
    [e updateTextureMapping:t mode:mode region:tiles mipLevel:level slice:slice];
    [e endEncoding];
}
static const MTLSparseTextureMappingMode Map = MTLSparseTextureMappingModeMap, Unmap = MTLSparseTextureMappingModeUnmap;
static MTLRegion box(NSUInteger x, NSUInteger y, NSUInteger w, NSUInteger h) { return MTLRegionMake2D(x, y, w, h); }

static bool finish(id<MTLCommandBuffer> cb) {
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) printf("      command buffer: %s\n", cb.error.localizedDescription.UTF8String);
    return cb.status == MTLCommandBufferStatusCompleted;
}
static void put(id<MTLCommandBuffer> cb, id<MTLTexture> t, uint32_t base) {
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:putter]; [e setTexture:t atIndex:0]; [e setBytes:&base length:4 atIndex:0];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding];
}
static id<MTLBuffer> get(id<MTLCommandBuffer> cb, id<MTLTexture> t) {
    id<MTLBuffer> out = [dev newBufferWithLength:t.width * t.height * 4 options:MTLResourceStorageModeShared];
    memset(out.contents, 0xab, out.length);
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:getter]; [e setTexture:t atIndex:0]; [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [e endEncoding];
    return out;
}
// Every texel of a level of 4-byte texels, by blit. Its words count up from `base`.
static void upload(id<MTLCommandBuffer> cb, id<MTLTexture> t, uint32_t base, NSUInteger level = 0, NSUInteger slice = 0) {
    const NSUInteger w = MAX(1ul, t.width >> level), h = MAX(1ul, t.height >> level), d = MAX(1ul, t.depth >> level);
    id<MTLBuffer> from = [dev newBufferWithLength:w * h * d * 4 options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < w * h * d; i++) ((uint32_t *)from.contents)[i] = base + (uint32_t)i;
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:from sourceOffset:0 sourceBytesPerRow:w * 4 sourceBytesPerImage:w * h * 4 sourceSize:MTLSizeMake(w, h, d)
            toTexture:t destinationSlice:slice destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
    [e endEncoding];
}
static id<MTLBuffer> download(id<MTLCommandBuffer> cb, id<MTLTexture> t, NSUInteger level = 0, NSUInteger slice = 0) {
    const NSUInteger w = MAX(1ul, t.width >> level), h = MAX(1ul, t.height >> level), d = MAX(1ul, t.depth >> level);
    id<MTLBuffer> to = [dev newBufferWithLength:w * h * d * 4 options:MTLResourceStorageModeShared];
    memset(to.contents, 0xab, to.length);
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, d)
              toBuffer:to destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
    [e endEncoding];
    return to;
}
// Texel i of the level holds base + i where its tile is mapped, and 0 where not
typedef std::function<bool(NSUInteger x, NSUInteger y, NSUInteger z)> Mapped;
static bool holds(id<MTLBuffer> words, MTLSize size, MTLSize tile, uint32_t base, const Mapped &mapped) {
    const uint32_t *p = (const uint32_t *)words.contents;
    for (NSUInteger i = 0; i < size.width * size.height * size.depth; i++) {
        const NSUInteger x = i % size.width, y = i / size.width % size.height, z = i / size.width / size.height;
        const uint32_t want = mapped(x / tile.width, y / tile.height, z / tile.depth) ? base + (uint32_t)i : 0;
        if (p[i] != want) {
            printf("      texel (%lu, %lu, %lu) is %u, not %u\n", (unsigned long)x, (unsigned long)y, (unsigned long)z, p[i], want);
            return false;
        }
    }
    return true;
}
static bool holds(id<MTLBuffer> words, id<MTLTexture> t, uint32_t base, const Mapped &mapped) {
    return holds(words, MTLSizeMake(t.width, t.height, 1), kTile, base, mapped);
}
static const Mapped everywhere = [](NSUInteger, NSUInteger, NSUInteger) { return true; };
static const Mapped nowhere = [](NSUInteger, NSUInteger, NSUInteger) { return false; };

static void testAnswers() {
    printf("== the device's answers\n");
    const NSUInteger b16 = [dev sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize16];
    CHECK(dev.sparseTileSizeInBytes == b16, "%lu", (unsigned long)b16);
    if (ours) {
        CHECK(b16 == 65536 && [dev sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize64] == 65536);
        CHECK([dev sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize256] == 262144);
    }
    const struct { MTLPixelFormat format; NSUInteger bytes, block; } formats[] = {
        {MTLPixelFormatR8Unorm, 1, 1}, {MTLPixelFormatRG8Unorm, 2, 1}, {MTLPixelFormatRGBA8Unorm, 4, 1}, {MTLPixelFormatR32Uint, 4, 1},
        {MTLPixelFormatRGBA16Float, 8, 1}, {MTLPixelFormatRGBA32Float, 16, 1}, {MTLPixelFormatBC7_RGBAUnorm, 16, 4}};
    for (const auto &f : formats) {
        for (MTLSparsePageSize page : {MTLSparsePageSize16, MTLSparsePageSize64, MTLSparsePageSize256}) {
            const MTLSize t = [dev sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:f.format sampleCount:1 sparsePageSize:page];
            CHECK(t.width * t.height * f.bytes / (f.block * f.block) == [dev sparseTileSizeInBytesForSparsePageSize:page] && t.depth == 1,
                  "fmt %lu page %ld: %lux%lu", (unsigned long)f.format, (long)page, (unsigned long)t.width, (unsigned long)t.height);
        }
        const MTLSize a = tileOf(MTLTextureType2D, f.format);
        const MTLSize b = [dev sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:f.format sampleCount:1 sparsePageSize:MTLSparsePageSize16];
        CHECK(!memcmp(&a, &b, sizeof a), "without a page size: the 16 KiB page's");
    }
    CHECK(tileOf(MTLTextureType1D, MTLPixelFormatR32Uint).width == 0, "a 1D texture is not sparse");
    if (ours) {
        if (@available(macOS 26.4, *)) CHECK(!dev.supportsPlacementSparse);
        CHECK([dev newBufferWithLength:65536 options:MTLResourceStorageModePrivate placementSparsePageSize:MTLSparsePageSize64] == nil);
        MTLTextureDescriptor *placed = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(128, 128, 1));
        placed.placementSparsePageSize = MTLSparsePageSize64;
        CHECK([dev newTextureWithDescriptor:placed] == nil);
    }
    // As recorded on an M3 Max (metal2vulkan-conformance, device-sparse-region-conversions)
    const MTLRegion in[5] = {MTLRegionMake3D(8, 8, 0, 16, 16, 1), MTLRegionMake3D(32, 0, 0, 64, 64, 1), MTLRegionMake3D(64, 128, 0, 128, 64, 1),
                             MTLRegionMake3D(16, 16, 0, 0, 0, 1), MTLRegionMake3D(1, 2, 3, 70, 130, 4)};
    const NSUInteger under = 288230376151711743;   // a region inside one tile holds no whole one, and Metal's count wraps
    const MTLRegion outward[5] = {MTLRegionMake3D(0, 0, 0, 1, 1, 1), MTLRegionMake3D(0, 0, 0, 2, 1, 1), MTLRegionMake3D(1, 2, 0, 2, 1, 1),
                                  MTLRegionMake3D(0, 0, 0, 1, 1, 1), MTLRegionMake3D(0, 0, 3, 2, 3, 4)};
    const MTLRegion inward[5] = {MTLRegionMake3D(1, 1, 0, under, under, 1), MTLRegionMake3D(1, 0, 0, 0, 1, 1), MTLRegionMake3D(1, 2, 0, 2, 1, 1),
                                 MTLRegionMake3D(1, 1, 0, under, under, 1), MTLRegionMake3D(1, 1, 3, 0, 1, 4)};
    const MTLRegion texels[5] = {MTLRegionMake3D(512, 512, 0, 1024, 1024, 1), MTLRegionMake3D(2048, 0, 0, 4096, 4096, 1),
                                 MTLRegionMake3D(4096, 8192, 0, 8192, 4096, 1), MTLRegionMake3D(1024, 1024, 0, 0, 0, 1),
                                 MTLRegionMake3D(64, 128, 3, 4480, 8320, 4)};
    MTLRegion out[5];
    const MTLSize tile = MTLSizeMake(64, 64, 1);
    [dev convertSparsePixelRegions:in toTileRegions:out withTileSize:tile alignmentMode:MTLSparseTextureRegionAlignmentModeOutward numRegions:5];
    CHECK(!memcmp(out, outward, sizeof out), "texels to tiles, outward");
    [dev convertSparsePixelRegions:in toTileRegions:out withTileSize:tile alignmentMode:MTLSparseTextureRegionAlignmentModeInward numRegions:5];
    CHECK(!memcmp(out, inward, sizeof out), "texels to tiles, inward");
    [dev convertSparseTileRegions:in toPixelRegions:out withTileSize:tile numRegions:5];
    CHECK(!memcmp(out, texels, sizeof out), "tiles to texels");
}

// What a class answers a protocol's sparse selectors with is what the SDK declares them to be
static void testEncodings(id<MTLTexture> t, id<MTLHeap> heap) {
    printf("== selectors and their types\n");
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
    CHECK([e conformsToProtocol:@protocol(MTLResourceStateCommandEncoder)] && e.device == dev);
    e.label = @"tiles"; CHECK([e.label isEqualToString:@"tiles"]);
    [e pushDebugGroup:@"a"]; [e insertDebugSignpost:@"b"]; [e popDebugGroup];
    const struct { id object; Protocol *proto; std::vector<const char *> only; } all[] = {
        {e, @protocol(MTLResourceStateCommandEncoder), {}}, {e, @protocol(MTLCommandEncoder), {}},
        {t, @protocol(MTLTexture), {"isSparse", "firstMipmapInTail", "tailSizeInBytes", "sparseTextureTier"}},
        {cb, @protocol(MTLCommandBuffer), {"resourceStateCommandEncoder", "resourceStateCommandEncoderWithDescriptor:"}},
        {heap, @protocol(MTLHeap), {"type", "size", "usedSize", "currentAllocatedSize", "maxAvailableSizeWithAlignment:"}},
        {dev, @protocol(MTLDevice), {"sparseTileSizeInBytes", "sparseTileSizeInBytesForSparsePageSize:", "supportsPlacementSparse",
             "sparseTileSizeWithTextureType:pixelFormat:sampleCount:", "sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:",
             "newBufferWithLength:options:placementSparsePageSize:", "convertSparseTileRegions:toPixelRegions:withTileSize:numRegions:",
             "convertSparsePixelRegions:toTileRegions:withTileSize:alignmentMode:numRegions:"}}};
    // Without the names of structures and pointed-to types, which a compiler may spell either way
    auto plain = [](const char *types) {
        std::string s;
        for (const char *c = types ?: ""; *c; c++) if (!strchr("0123456789r", *c)) s += *c;
        return s;
    };
    for (const auto &a : all) {
        int wrong = 0, seen = 0;
        for (int required = 0; required < 2; required++) {
            unsigned n = 0;
            objc_method_description *m = protocol_copyMethodDescriptionList(a.proto, required, YES, &n);
            for (unsigned i = 0; i < n; i++) {
                const char *name = sel_getName(m[i].name);
                bool take = a.only.empty();
                for (const char *o : a.only) take |= !strcmp(o, name);
                if (!take) continue;
                seen++;
                Method have = class_getInstanceMethod(object_getClass(a.object), m[i].name);
                std::string is = have ? plain(method_getTypeEncoding(have)) : "none", want = plain(m[i].types);
                for (std::string *s : {&is, &want})
                    for (const char *form : {"{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}", "{MTLOrigin=QQQ}", "{MTLSize=QQQ}"})
                        for (size_t at; (at = s->find(form)) != std::string::npos;) s->replace(at, strlen(form), strlen(form) > 20 ? "{?={?=QQQ}{?=QQQ}}" : "{?=QQQ}");
                if (is != want) { printf("      %s %s: %s, not %s\n", object_getClassName(a.object), name, is.c_str(), want.c_str()); wrong++; }
            }
            free(m);
        }
        CHECK(!wrong && seen >= (int)a.only.size(), "%s: %d methods", protocol_getName(a.proto), seen);
    }
    [e endEncoding];
    CHECK(finish(cb), "an encoder without updates");
}

static void testHeap() {
    printf("== a sparse heap and its textures\n");
    MTLHeapDescriptor *bare = [MTLHeapDescriptor new];
    bare.type = MTLHeapTypeSparse; bare.storageMode = MTLStorageModePrivate; bare.size = 1;
    CHECK([dev newHeapWithDescriptor:bare].size == tileBytes, "a descriptor that names no page size asks for the 16 KiB one");
    id<MTLHeap> heap = sparseHeap(8);
    CHECK(heap.type == MTLHeapTypeSparse && heap.size == 8 * tileBytes && heap.usedSize == 0, "size %lu used %lu", (unsigned long)heap.size, (unsigned long)heap.usedSize);
    CHECK(heap.storageMode == MTLStorageModePrivate && heap.device == dev);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 4, kTile.height * 2, 1));
    d.usage |= MTLTextureUsagePixelFormatView;
    id<MTLTexture> t = [heap newTextureWithDescriptor:d];
    CHECK(t && t.isSparse && t.heap == heap && t.storageMode == MTLStorageModePrivate);
    CHECK(t.firstMipmapInTail == 1 && t.tailSizeInBytes == 0, "one level of whole tiles has no tail");
    CHECK(heap.usedSize == 0, "a texture takes nothing until a tile of it is mapped");
    id<MTLTexture> view = [t newTextureViewWithPixelFormat:MTLPixelFormatR32Float];
    CHECK(view.isSparse && view.heap == heap && view.firstMipmapInTail == t.firstMipmapInTail);
    id<MTLTexture> plain = [dev newTextureWithDescriptor:d];
    CHECK(plain && !plain.isSparse && plain.heap == nil);
    CHECK([heap newTextureWithDescriptor:described(MTLTextureType1D, MTLPixelFormatR32Uint, MTLSizeMake(1024, 1, 1))] == nil);
    if (ours) {
        CHECK([heap newBufferWithLength:256 options:MTLResourceStorageModePrivate] == nil);
        CHECK([heap newTextureWithDescriptor:d offset:0] == nil);
    }
    testEncodings(t, heap);
}

static void testMapping() {
    printf("== mapping, and what is not mapped\n");
    id<MTLHeap> heap = sparseHeap(8);
    id<MTLTexture> t = [heap newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 4, kTile.height * 2, 1))];
    // The checkerboard says which tile is which
    const Mapped checker = [](NSUInteger x, NSUInteger y, NSUInteger) { return (x + y) % 2 == 0; };
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBuffer> fresh = get(cb, t);
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoderWithDescriptor:[MTLResourceStatePassDescriptor resourceStatePassDescriptor]];
    for (NSUInteger i = 0; i < 8; i++) if ((i % 4 + i / 4) % 2 == 0) [e updateTextureMapping:t mode:Map region:box(i % 4, i / 4, 1, 1) mipLevel:0 slice:0];
    [e endEncoding];
    upload(cb, t, 1000);
    id<MTLBuffer> blitted = download(cb, t), read = get(cb, t);
    CHECK(finish(cb));
    CHECK(holds(fresh, t, 0, nowhere), "nothing is mapped: a shader reads 0");
    CHECK(holds(blitted, t, 1000, checker), "blit in, blit out");
    CHECK(holds(read, t, 1000, checker), "blit in, shader read");
    CHECK(heap.usedSize == 4 * tileBytes, "%lu", (unsigned long)heap.usedSize);
    CHECK([heap maxAvailableSizeWithAlignment:0] == 4 * tileBytes);

    cb = [queue commandBuffer];
    map(cb, t, Map, box(0, 0, 4, 2));        // the mapped ones stay as they are
    map(cb, t, Unmap, box(1, 0, 1, 1));
    map(cb, t, Unmap, box(1, 0, 1, 1));      // it is unmapped already
    put(cb, t, 5000);
    id<MTLBuffer> second = get(cb, t);
    map(cb, t, Unmap, box(0, 0, 100, 100));  // cut to the level
    id<MTLBuffer> none = get(cb, t);
    CHECK(finish(cb));
    CHECK(holds(second, t, 5000, [](NSUInteger x, NSUInteger y, NSUInteger) { return x != 1 || y; }), "a shader's write to an unmapped tile is dropped");
    CHECK(holds(none, t, 0, nowhere));
    CHECK(heap.usedSize == 0);

    cb = [queue commandBuffer];
    map(cb, t, Map, box(4, 0, 1, 1)); map(cb, t, Map, box(0, 0, 0, 1)); map(cb, t, Map, box(0, 0, 1, 1), 0, 9); map(cb, t, Map, box(0, 0, 1, 1), 9);
    CHECK(finish(cb));
    CHECK(!ours || heap.usedSize == 0, "past the level, empty, past the slices, past the levels: nothing (%lu)", (unsigned long)heap.usedSize);

    id<MTLTexture> plain = [dev newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width, kTile.height, 1))];
    cb = [queue commandBuffer];
    upload(cb, plain, 3); map(cb, plain, Unmap, box(0, 0, 1, 1));
    id<MTLBuffer> kept = get(cb, plain);
    CHECK(finish(cb) && holds(kept, plain, 3, everywhere), "a texture that is not sparse stays as it is");
}

static void testOrder() {
    printf("== order with the work around it\n");
    id<MTLHeap> heap = sparseHeap(4);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width, kTile.height, 1));
    id<MTLTexture> t = [heap newTextureWithDescriptor:d];
    id<MTLFence> fence = [dev newFence];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
    [e updateTextureMapping:t mode:Map region:box(0, 0, 1, 1) mipLevel:0 slice:0];
    [e updateFence:fence]; [e endEncoding];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    const uint32_t base = 100;
    [c waitForFence:fence]; [c setComputePipelineState:putter]; [c setTexture:t atIndex:0]; [c setBytes:&base length:4 atIndex:0];
    [c dispatchThreads:MTLSizeMake(t.width, t.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [c updateFence:fence]; [c endEncoding];
    id<MTLBuffer> a = get(cb, t);
    e = [cb resourceStateCommandEncoder];
    [e waitForFence:fence]; [e updateTextureMapping:t mode:Unmap region:box(0, 0, 1, 1) mipLevel:0 slice:0]; [e endEncoding];
    id<MTLBuffer> b = get(cb, t);
    map(cb, t, Map, box(0, 0, 1, 1));
    put(cb, t, 200);
    id<MTLBuffer> again = get(cb, t);
    CHECK(finish(cb));
    CHECK(holds(a, t, 100, everywhere) && holds(b, t, 0, nowhere) && holds(again, t, 200, everywhere), "write, unmap, map, write in one command buffer, with fences");

    // Two queues, the update between the work of the one and of the other, by a shared event and by an event
    id<MTLCommandQueue> other = [dev newCommandQueue];
    id<MTLSharedEvent> shared = [dev newSharedEvent];
    id<MTLEvent> event = [dev newEvent];
    for (id<MTLEvent> by : {(id<MTLEvent>)shared, event}) {
        id<MTLCommandBuffer> first = [queue commandBuffer], update = [other commandBuffer], last = [queue commandBuffer];
        id<MTLBuffer> before = get(first, t); [first encodeSignalEvent:by value:1];
        [update encodeWaitForEvent:by value:1]; map(update, t, Unmap, box(0, 0, 1, 1)); [update encodeSignalEvent:by value:2];
        [last encodeWaitForEvent:by value:2]; id<MTLBuffer> after = get(last, t);
        map(last, t, Map, box(0, 0, 1, 1)); put(last, t, 200);
        [first commit]; [update commit];
        CHECK(finish(last) && holds(before, t, 200, everywhere) && holds(after, t, 0, nowhere), "two queues, %s", by == shared ? "a shared event" : "an event");
    }
    // Nothing but updates
    __block int handled = 0;
    cb = [queue commandBuffer];
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { handled++; }];
    map(cb, t, Unmap, box(0, 0, 1, 1)); [cb encodeSignalEvent:shared value:10];
    CHECK(finish(cb) && handled == 1 && shared.signaledValue == 10 && heap.usedSize == 0, "a command buffer of updates alone");
}

static void testTilesMoveOn() {
    printf("== the heap's tiles go from texture to texture\n");
    id<MTLHeap> heap = sparseHeap(2);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 2, kTile.height * 2, 1));
    id<MTLTexture> a = [heap newTextureWithDescriptor:d], b = [heap newTextureWithDescriptor:d];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    map(cb, a, Map, box(0, 0, 2, 1)); put(cb, a, 100);
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
    [e updateTextureMapping:a mode:Unmap region:box(0, 0, 2, 1) mipLevel:0 slice:0];
    [e updateTextureMapping:b mode:Map region:box(0, 1, 2, 1) mipLevel:0 slice:0];
    [e endEncoding];
    put(cb, b, 9000); put(cb, a, 100);   // the second write has nowhere to go
    id<MTLBuffer> inA = get(cb, a), inB = get(cb, b);
    CHECK(finish(cb));
    CHECK(holds(inA, a, 0, nowhere) && holds(inB, b, 9000, [](NSUInteger, NSUInteger y, NSUInteger) { return y == 1; }));
    CHECK(heap.usedSize == 2 * tileBytes);
    // The heap is full: what fits is mapped, x first, and the command buffer is no failure
    cb = [queue commandBuffer];
    map(cb, b, Unmap, box(0, 0, 2, 2)); map(cb, a, Map, box(0, 0, 2, 2)); put(cb, a, 300);
    inA = get(cb, a);
    CHECK(finish(cb), "a heap run out is no error");
    CHECK(holds(inA, a, 300, [](NSUInteger, NSUInteger y, NSUInteger) { return y == 0; }));
    CHECK(heap.usedSize == heap.size);
    cb = [queue commandBuffer];
    map(cb, a, Unmap, box(0, 0, 1, 1)); map(cb, a, Map, box(1, 1, 1, 1)); put(cb, a, 400);
    inA = get(cb, a);
    CHECK(finish(cb) && holds(inA, a, 400, [](NSUInteger x, NSUInteger, NSUInteger) { return x == 1; }), "a tile given back is there to map");
}

// Frames in flight together, which pass the heap's one tile between two textures: each reads what it wrote
static void testStreaming() {
    printf("== a tile streamed through frames in flight\n");
    id<MTLHeap> heap = sparseHeap(1);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 2, kTile.height, 1));
    id<MTLTexture> t[2] = {[heap newTextureWithDescriptor:d], [heap newTextureWithDescriptor:d]};
    NSMutableArray<id<MTLCommandBuffer>> *frames = [NSMutableArray array];
    NSMutableArray<id<MTLBuffer>> *own = [NSMutableArray array], *others = [NSMutableArray array];
    const NSUInteger count = 48;
    for (NSUInteger i = 0; i < count; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (i) map(cb, t[(i - 1) % 2], Unmap, box(0, 0, 2, 1));
        map(cb, t[i % 2], Map, box(i / 2 % 2, 0, 1, 1));
        put(cb, t[i % 2], 1 + 100000 * (uint32_t)i); put(cb, t[(i + 1) % 2], 7);
        [own addObject:get(cb, t[i % 2])]; [others addObject:get(cb, t[(i + 1) % 2])];
        [cb commit]; [frames addObject:cb];
    }
    [frames.lastObject waitUntilCompleted];
    NSUInteger right = 0;
    for (NSUInteger i = 0; i < count; i++)
        right += frames[i].status == MTLCommandBufferStatusCompleted && holds(others[i], t[0], 7, nowhere) &&
                 holds(own[i], t[0], 1 + 100000 * (uint32_t)i, [i](NSUInteger x, NSUInteger, NSUInteger) { return x == i / 2 % 2; });
    CHECK(right == count, "%lu of %lu frames", (unsigned long)right, (unsigned long)count);
}

static void testLifetime() {
    printf("== lifetime\n");
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width, kTile.height, 1));
    id<MTLTexture> t; id<MTLHeap> heap;
    @autoreleasepool { heap = sparseHeap(1); t = [heap newTextureWithDescriptor:d]; heap = nil; }
    id<MTLCommandBuffer> cb;
    id<MTLBuffer> out;
    @autoreleasepool {
        cb = [queue commandBuffer];
        map(cb, t, Map, box(0, 0, 1, 1)); put(cb, t, 50); out = get(cb, t);
        CHECK(finish(cb) && holds(out, t, 50, everywhere), "a texture keeps its heap");
        cb = nil;
        heap = t.heap;
    }
    CHECK(heap.usedSize == tileBytes);
    const MTLSize size = MTLSizeMake(t.width, t.height, 1);
    @autoreleasepool {
        cb = [queue commandBuffer];
        put(cb, t, 60); out = get(cb, t); [cb commit];
        t = nil;
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && holds(out, size, kTile, 60, everywhere), "dropped with its work in flight");
        cb = nil;
    }
    @autoreleasepool {
        id<MTLTexture> next = [heap newTextureWithDescriptor:d];
        cb = [queue commandBuffer];
        map(cb, next, Map, box(0, 0, 1, 1)); put(cb, next, 70); out = get(cb, next);
        CHECK(finish(cb) && holds(out, next, 70, everywhere), "its tile is the next texture's");
        cb = nil;
    }
    // The command buffers keep no texture here, so its last release is the program's: its tile is free by the next map
    NSUInteger right = 0;
    for (uint32_t i = 0; i < 64; i++) @autoreleasepool {
        id<MTLTexture> one = [heap newTextureWithDescriptor:d];
        id<MTLCommandBuffer> own = [queue commandBufferWithUnretainedReferences];
        map(own, one, Map, box(0, 0, 1, 1)); put(own, one, 1000 * i + 1);
        id<MTLBuffer> words = get(own, one);
        right += finish(own) && holds(words, one, 1000 * i + 1, everywhere);
    }
    CHECK(right == 64, "%lu of 64 textures, one after the other, had the heap's one tile", (unsigned long)right);
}

// Two threads, each with a queue and a texture of its own, map and unmap in one heap that holds what both need and no more
static void testThreads() {
    printf("== two queues of two threads, one heap\n");
    id<MTLHeap> heap = sparseHeap(2);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 2, kTile.height, 1));
    NSUInteger counts[2] = {}, *right = counts;
    const NSUInteger count = 64;
    dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t who) {
        id<MTLCommandQueue> own = [dev newCommandQueue];
        id<MTLTexture> t = [heap newTextureWithDescriptor:d];
        NSMutableArray<id<MTLCommandBuffer>> *sent = [NSMutableArray array];
        NSMutableArray<id<MTLBuffer>> *read = [NSMutableArray array];
        for (NSUInteger i = 0; i < count; i++) @autoreleasepool {
            id<MTLCommandBuffer> cb = [own commandBuffer];
            map(cb, t, Map, box(i % 2, 0, 1, 1)); put(cb, t, (uint32_t)(1 + who * 50000000 + i * 100000));
            [read addObject:get(cb, t)];
            map(cb, t, Unmap, box(0, 0, 2, 1));
            [cb commit]; [sent addObject:cb];
        }
        [sent.lastObject waitUntilCompleted];
        for (NSUInteger i = 0; i < count; i++)
            right[who] += sent[i].status == MTLCommandBufferStatusCompleted &&
                holds(read[i], t, (uint32_t)(1 + who * 50000000 + i * 100000), [i](NSUInteger x, NSUInteger, NSUInteger) { return x == i % 2; });
    });
    CHECK(right[0] == count && right[1] == count, "%lu and %lu of %lu", (unsigned long)right[0], (unsigned long)right[1], (unsigned long)count);
    CHECK(heap.usedSize == 0);
}

static void testLevelsAndSlices() {
    printf("== levels, the tail, slices, types\n");
    const NSUInteger side = MAX(kTile.width, kTile.height) * 4;
    NSUInteger chain = 1;
    while (side >> chain) chain++;
    id<MTLHeap> heap = sparseHeap(256);
    MTLTextureDescriptor *d = described(MTLTextureType2DArray, MTLPixelFormatR32Uint, MTLSizeMake(side, side, 1), chain, 2);
    id<MTLTexture> t = [heap newTextureWithDescriptor:d];
    const NSUInteger tail = t.firstMipmapInTail, tailBytes = t.tailSizeInBytes;
    CHECK(tail > 0 && tail < chain && tailBytes && tailBytes % tileBytes == 0, "tail from level %lu of %lu, %lu bytes", (unsigned long)tail, (unsigned long)chain, (unsigned long)tailBytes);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    map(cb, t, Map, box(0, 0, 1, 1), tail, 1);
    CHECK(finish(cb) && heap.usedSize == tailBytes, "%lu", (unsigned long)heap.usedSize);
    cb = [queue commandBuffer];
    NSMutableArray<id<MTLBuffer>> *in1 = [NSMutableArray array], *in0 = [NSMutableArray array];
    for (NSUInteger l = tail; l < chain; l++) {
        upload(cb, t, 10 + 1000 * (uint32_t)l, l, 0); upload(cb, t, 10 + 1000 * (uint32_t)l, l, 1);
        [in0 addObject:download(cb, t, l, 0)]; [in1 addObject:download(cb, t, l, 1)];
    }
    CHECK(finish(cb));
    bool ok = true;
    for (NSUInteger l = tail; l < chain; l++) {
        const MTLSize size = MTLSizeMake(MAX(1ul, side >> l), MAX(1ul, side >> l), 1);
        ok &= holds(in1[l - tail], size, kTile, 10 + 1000 * (uint32_t)l, everywhere) && holds(in0[l - tail], size, kTile, 0, nowhere);
    }
    CHECK(ok, "one mapping maps every level of the slice's tail, and no other slice's");
    // The plural form: a level and a slice for each region
    cb = [queue commandBuffer];
    const MTLRegion regions[3] = {box(1, 0, 1, 1), box(0, 1, 2, 1), box(0, 0, 1, 1)};
    const NSUInteger levels[3] = {0, 1, tail}, slices[3] = {0, 1, 1};
    id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
    [e updateTextureMappings:t mode:Map regions:regions mipLevels:levels slices:slices numRegions:2];
    [e updateTextureMappings:t mode:Unmap regions:regions + 2 mipLevels:levels + 2 slices:slices + 2 numRegions:1];
    [e updateTextureMappings:t mode:Map regions:regions mipLevels:levels slices:slices numRegions:0];
    [e endEncoding];
    upload(cb, t, 1, 0, 0); upload(cb, t, 1, 0, 1); upload(cb, t, 1, 1, 0); upload(cb, t, 1, 1, 1);
    id<MTLBuffer> l0s0 = download(cb, t, 0, 0), l0s1 = download(cb, t, 0, 1), l1s0 = download(cb, t, 1, 0), l1s1 = download(cb, t, 1, 1);
    CHECK(finish(cb));
    const MTLSize s0 = MTLSizeMake(side, side, 1), s1 = MTLSizeMake(side / 2, side / 2, 1);
    CHECK(holds(l0s0, s0, kTile, 1, [](NSUInteger x, NSUInteger y, NSUInteger) { return x == 1 && y == 0; }) && holds(l0s1, s0, kTile, 0, nowhere) &&
          holds(l1s0, s1, kTile, 0, nowhere) && holds(l1s1, s1, kTile, 1, [](NSUInteger x, NSUInteger y, NSUInteger) { return x < 2 && y == 1; }),
          "updateTextureMappings:");
    CHECK(heap.usedSize == 3 * tileBytes, "%lu", (unsigned long)heap.usedSize);
    // A view of the second slice: its slice 0 is the texture's 1, and its levels are the texture's
    id<MTLTexture> view = [t newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(1, 1)];
    cb = [queue commandBuffer];
    map(cb, view, Map, box(3, 3, 1, 1)); put(cb, view, 77);
    id<MTLBuffer> through = download(cb, t, 0, 1), seen = get(cb, view);
    const Mapped corner = [](NSUInteger x, NSUInteger y, NSUInteger) { return x == 3 && y == 3; };
    CHECK(finish(cb) && holds(through, s0, kTile, 77, corner) && holds(seen, s0, kTile, 77, corner), "through a view of a slice");

    // Partly covered tiles at the edge are tiles too
    id<MTLTexture> odd = [heap newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width + 4, kTile.height + 4, 1))];
    if (odd.firstMipmapInTail > 0) {
        const NSUInteger used = heap.usedSize;
        cb = [queue commandBuffer];
        map(cb, odd, Map, box(1, 0, 1, 2)); upload(cb, odd, 5);
        id<MTLBuffer> edge = download(cb, odd);
        CHECK(finish(cb) && holds(edge, odd, 5, [](NSUInteger x, NSUInteger, NSUInteger) { return x == 1; }) && heap.usedSize - used == 2 * tileBytes, "an edge cut through tiles");
    }

    const MTLSize ct = tileOf(MTLTextureTypeCube, MTLPixelFormatR32Uint);
    CHECK(ct.width != 0, "cubes are sparse");
    if (ct.width) {
        const NSUInteger s = MAX(ct.width, ct.height) * 2;
        id<MTLTexture> cube = [heap newTextureWithDescriptor:described(MTLTextureTypeCube, MTLPixelFormatR32Uint, MTLSizeMake(s, s, 1))];
        cb = [queue commandBuffer];
        map(cb, cube, Map, box(1, 1, 1, 1), 0, 4); upload(cb, cube, 1, 0, 3); upload(cb, cube, 1, 0, 4);
        id<MTLBuffer> f3 = download(cb, cube, 0, 3), f4 = download(cb, cube, 0, 4);
        CHECK(finish(cb) && holds(f3, MTLSizeMake(s, s, 1), ct, 0, nowhere) &&
              holds(f4, MTLSizeMake(s, s, 1), ct, 1, [](NSUInteger x, NSUInteger y, NSUInteger) { return x == 1 && y == 1; }), "a cube's face");
    }
    const MTLSize vt = tileOf(MTLTextureType3D, MTLPixelFormatR32Uint);
    CHECK(vt.width != 0, "3D textures are sparse, tile %lux%lux%lu", (unsigned long)vt.width, (unsigned long)vt.height, (unsigned long)vt.depth);
    if (vt.width) {
        const MTLSize size = MTLSizeMake(vt.width * 2, vt.height * 2, vt.depth * 3);
        id<MTLTexture> volume = [heap newTextureWithDescriptor:described(MTLTextureType3D, MTLPixelFormatR32Uint, size)];
        const NSUInteger used = heap.usedSize;
        cb = [queue commandBuffer];
        map(cb, volume, Map, MTLRegionMake3D(1, 0, 1, 1, 2, 2)); upload(cb, volume, 1);
        id<MTLBuffer> v = download(cb, volume);
        CHECK(finish(cb) && holds(v, size, vt, 1, [](NSUInteger x, NSUInteger, NSUInteger z) { return x == 1 && z > 0; }), "a 3D texture");
        CHECK(heap.usedSize - used == 4 * tileBytes);
    }
    // The 256 KiB page
    id<MTLHeap> wide = sparseHeap(2, MTLSparsePageSize256);
    const MTLSize wt = [dev sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:MTLPixelFormatR32Uint sampleCount:1 sparsePageSize:MTLSparsePageSize256];
    id<MTLTexture> w = [wide newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(wt.width * 2, wt.height, 1))];
    cb = [queue commandBuffer];
    map(cb, w, Map, box(1, 0, 1, 1)); upload(cb, w, 1);
    id<MTLBuffer> ww = download(cb, w);
    CHECK(finish(cb) && holds(ww, MTLSizeMake(w.width, w.height, 1), wt, 1, [](NSUInteger x, NSUInteger, NSUInteger) { return x == 1; }) &&
          wide.usedSize == [dev sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize256], "a heap of 256 KiB pages");
}

static void testResidency() {
    printf("== residency in a shader\n");
    if (!residency) return;
    id<MTLHeap> heap = sparseHeap(8);
    const MTLSize size = MTLSizeMake(kTile.width * 2, kTile.height, 1);
    id<MTLTexture> t = [heap newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, size)];
    id<MTLTexture> f = [heap newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Float, size)];
    id<MTLTexture> pt = [dev newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Uint, size)];
    id<MTLTexture> pf = [dev newTextureWithDescriptor:described(MTLTextureType2D, MTLPixelFormatR32Float, size)];
    const uint32_t at[4][2] = {{3, 5}, {(uint32_t)kTile.width - 1, 0}, {(uint32_t)kTile.width, 0}, {(uint32_t)kTile.width + 9, 40}};
    auto ask = [&](id<MTLCommandBuffer> cb, id<MTLTexture> read, id<MTLTexture> sampled) {
        id<MTLBuffer> out = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:residency]; [e setTexture:read atIndex:0]; [e setTexture:sampled atIndex:1];
        [e setBuffer:out offset:0 atIndex:0]; [e setBytes:at length:sizeof at atIndex:1];
        [e dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)]; [e endEncoding];
        return out;
    };
    const uint32_t base = 0x3f000000;   // the texels' words are floats near a half as well
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    map(cb, t, Map, box(0, 0, 1, 1)); map(cb, f, Map, box(1, 0, 1, 1));
    for (id<MTLTexture> x : {t, f, pt, pf}) upload(cb, x, base);
    id<MTLBuffer> sparse = ask(cb, t, f), plain = ask(cb, pt, pf);
    CHECK(finish(cb));
    const uint32_t (*s)[4] = (const uint32_t (*)[4])sparse.contents, (*p)[4] = (const uint32_t (*)[4])plain.contents;
    for (int i = 0; i < 4; i++) {
        const uint32_t word = base + at[i][1] * (uint32_t)size.width + at[i][0];
        const bool left = i < 2;
        CHECK(s[i][0] == left && s[i][1] == (left ? word : 0), "sparse_read (%u, %u): resident %u", at[i][0], at[i][1], s[i][0]);
        CHECK(s[i][2] == !left && s[i][3] == (left ? 0 : word), "sparse_sample: resident %u", s[i][2]);
        CHECK(p[i][0] == 1 && p[i][1] == word && p[i][2] == 1 && p[i][3] == word, "a plain texture is resident");
    }
}

static void testRenderTarget() {
    printf("== a render target\n");
    id<MTLHeap> heap = sparseHeap(4);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width * 2, kTile.height * 2, 1));
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> t = [heap newTextureWithDescriptor:d];
    MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
    rp.vertexFunction = [library newFunctionWithName:@"cover"]; rp.fragmentFunction = [library newFunctionWithName:@"seven"];
    rp.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:&error];
    CHECK(t && pso, "%s", error.localizedDescription.UTF8String ?: "");
    if (!t || !pso) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    map(cb, t, Map, box(0, 0, 1, 2));
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = t; pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(3, 0, 0, 0); pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> r = [cb renderCommandEncoderWithDescriptor:pass];
    [r setRenderPipelineState:pso];
    [r setScissorRect:(MTLScissorRect){0, 0, t.width, kTile.height}];
    [r drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [r endEncoding];
    id<MTLBuffer> out = get(cb, t);
    CHECK(finish(cb));
    const uint32_t *w = (const uint32_t *)out.contents;
    bool ok = true;
    for (NSUInteger i = 0; i < t.width * t.height; i++)
        ok &= w[i] == (i % t.width < kTile.width ? (i / t.width < kTile.height ? 7u : 3u) : 0u);
    CHECK(ok, "a clear and a draw reach the mapped tiles alone");
}

// The draw and the clear of a pass, read through a resolve, land in the tile that was mapped and in no other. A device may
// offer no sparse texture of a sample count; one it offers must map what was asked. Ours offers 2 samples alone (README.md).
static void testMultisample() {
    printf("== multisample render targets\n");
    const struct { MTLPixelFormat format; NSUInteger bytes; } formats[] = {{MTLPixelFormatR8Unorm, 1}, {MTLPixelFormatRGBA8Unorm, 4}, {MTLPixelFormatRGBA16Float, 8}};
    for (const auto &f : formats) for (NSUInteger samples : {2, 4, 8}) {
        const MTLSize tile = tileOf(MTLTextureType2DMultisample, f.format, samples);
        CHECK(!ours || !tile.width == (samples > 2), "fmt %lu, %lu samples: %s", (unsigned long)f.format, (unsigned long)samples, tile.width ? "offered" : "not offered");
        if (!tile.width) { printf("      fmt %lu, %lu samples: no sparse texture\n", (unsigned long)f.format, (unsigned long)samples); continue; }
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [library newFunctionWithName:@"cover"]; rp.fragmentFunction = [library newFunctionWithName:@"white"];
        rp.colorAttachments[0].pixelFormat = f.format; rp.rasterSampleCount = samples;
        NSError *error = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:&error];
        MTLTextureDescriptor *d = described(MTLTextureType2DMultisample, f.format, MTLSizeMake(tile.width * 2, tile.height * 2, 1));
        d.sampleCount = samples; d.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> t = [sparseHeap(4) newTextureWithDescriptor:d];
        d.textureType = MTLTextureType2D; d.sampleCount = 1;
        id<MTLTexture> resolved = [dev newTextureWithDescriptor:d];
        CHECK(pso && t.isSparse && resolved, "fmt %lu, %lu samples", (unsigned long)f.format, (unsigned long)samples);
        if (!pso || !t) continue;
        const NSUInteger w = resolved.width, h = resolved.height;
        for (bool draw : {true, false}) {
            id<MTLBuffer> out = [dev newBufferWithLength:w * h * f.bytes options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            map(cb, t, Unmap, box(0, 0, 2, 2)); map(cb, t, Map, box(1, 0, 1, 1));
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            for (int i = 0; i < 2; i++) {   // the resolve is of what the first pass stored
                pass.colorAttachments[0].texture = t;
                pass.colorAttachments[0].loadAction = i || draw ? MTLLoadActionLoad : MTLLoadActionClear;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 1);
                pass.colorAttachments[0].storeAction = i ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
                pass.colorAttachments[0].resolveTexture = i ? resolved : nil;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
                if (!i && draw) { [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; }
                [e endEncoding];
            }
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:resolved sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                      toBuffer:out destinationOffset:0 destinationBytesPerRow:w * f.bytes destinationBytesPerImage:w * h * f.bytes];
            [b endEncoding];
            const bool completed = finish(cb);
            NSUInteger lost = 0, stray = 0, x0 = w, y0 = h, x1 = 0, y1 = 0;
            for (NSUInteger y = 0; y < h; y++) for (NSUInteger x = 0; x < w; x++) {
                const uint8_t *texel = (const uint8_t *)out.contents + (y * w + x) * f.bytes;
                bool lit = false;
                for (NSUInteger k = 0; k < f.bytes; k++) lit |= texel[k] != 0;
                const bool mapped = x >= tile.width && y < tile.height;
                lost += mapped && !lit; stray += !mapped && lit;
                if (lit) { x0 = MIN(x0, x); y0 = MIN(y0, y); x1 = MAX(x1, x + 1); y1 = MAX(y1, y + 1); }
            }
            CHECK(completed && !lost && !stray, "fmt %lu, %lu samples, the %s of tile (1, 0) of %lux%lu: texels (%lu, %lu) to (%lu, %lu), %lu lost, %lu stray",
                  (unsigned long)f.format, (unsigned long)samples, draw ? "draw" : "clear", (unsigned long)tile.width, (unsigned long)tile.height,
                  (unsigned long)x0, (unsigned long)y0, (unsigned long)x1, (unsigned long)y1, (unsigned long)lost, (unsigned long)stray);
        }
    }
}

// What the device cannot do ends the command buffer with an error that names it, and the queue goes on
static void testRefusals() {
    printf("== refused by name\n");
    id<MTLHeap> heap = sparseHeap(2);
    MTLTextureDescriptor *d = described(MTLTextureType2D, MTLPixelFormatR32Uint, MTLSizeMake(kTile.width, kTile.height, 1));
    id<MTLTexture> a = [heap newTextureWithDescriptor:d], b = [heap newTextureWithDescriptor:d];
    id<MTLBuffer> buffer = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLSharedEvent> event = [dev newSharedEvent];
    const struct { const char *name; std::function<void(id<MTLCommandBuffer>)> encode; } calls[] = {
        {"updateTextureMapping:mode:indirectBuffer:indirectBufferOffset:", [&](id<MTLCommandBuffer> cb) {
            id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
            [e updateTextureMapping:a mode:Map indirectBuffer:buffer indirectBufferOffset:0]; [e endEncoding]; }},
        {"moveTextureMappingsFromTexture", [&](id<MTLCommandBuffer> cb) {
            id<MTLResourceStateCommandEncoder> e = [cb resourceStateCommandEncoder];
            [e moveTextureMappingsFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                                    toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; [e endEncoding]; }},
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        {"getTextureAccessCounters", [&](id<MTLCommandBuffer> cb) {
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e getTextureAccessCounters:a region:box(0, 0, 1, 1) mipLevel:0 slice:0 resetCounters:NO countersBuffer:buffer countersBufferOffset:0];
            [e endEncoding]; }},
        {"resetTextureAccessCounters", [&](id<MTLCommandBuffer> cb) {
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e resetTextureAccessCounters:a region:box(0, 0, 1, 1) mipLevel:0 slice:0]; [e endEncoding]; }},
#pragma clang diagnostic pop
    };
    uint64_t value = 0;
    for (const auto &c : calls) {
        id<MTLCommandBuffer> bad = [queue commandBuffer], good = [queue commandBuffer];
        [bad enqueue]; [good enqueue];
        __block bool handled = false;
        [bad addCompletedHandler:^(id<MTLCommandBuffer> cb) { handled = cb.status == MTLCommandBufferStatusError; }];
        c.encode(bad); [bad encodeSignalEvent:event value:++value];
        map(good, a, Map, box(0, 0, 1, 1)); put(good, a, (uint32_t)value);
        id<MTLBuffer> out = get(good, a);
        [bad commit]; [bad waitUntilCompleted];
        CHECK(bad.status == MTLCommandBufferStatusError && [bad.error.localizedDescription containsString:@(c.name)], "%s", bad.error.localizedDescription.UTF8String ?: "");
        CHECK(handled && event.signaledValue == value);
        CHECK(finish(good) && holds(out, a, (uint32_t)value, everywhere), "the next command buffer of the queue runs");
    }
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            if (![bundle loadAndReturnError:&error]) { printf("no bundle: %s\n", error.localizedDescription.UTF8String ?: argv[1]); return 2; }
            dev = [[[bundle principalClass] alloc] initWithAcceleratorPort:0];
        } else dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no device\n"); return 2; }
        ours = objc_getClass("XcmTexture") != nil;
        printf("%s\n", dev.name.UTF8String);
        queue = [dev newCommandQueue];
        tileBytes = dev.sparseTileSizeInBytes;
        testAnswers();
        kTile = tileOf(MTLTextureType2D, MTLPixelFormatR32Uint);
        id<MTLHeap> heap = sparseHeap(1);
        CHECK(kTile.width && heap, "sparse textures are there");
        NSError *error = nil;
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.languageVersion = MTLLanguageVersion3_0;
        library = [dev newLibraryWithSource:kSource options:options error:&error];
        CHECK(library != nil, "%s", error.localizedDescription.UTF8String ?: "");
        if (kTile.width && heap && library) {
            putter = kernel(@"put"); getter = kernel(@"get"); residency = kernel(@"resident");
            for (auto test : {testHeap, testMapping, testOrder, testTilesMoveOn, testStreaming, testThreads, testLifetime, testLevelsAndSlices, testResidency, testRenderTarget, testMultisample, testRefusals})
                @autoreleasepool { test(); }
        }
        if (failures) printf("%d FAILED\n", failures); else printf("all passed\n");
    }
    return failures ? 1 : 0;
}

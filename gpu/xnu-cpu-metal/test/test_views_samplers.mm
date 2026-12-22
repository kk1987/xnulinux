// SPDX-License-Identifier: GPL-2.0-or-later
// Texture views and what they say about their parents, a sampler's border colour, and the memory of small pixel formats.
// The expected values are those of a Mac (M4 Max, macOS 27.2), where the test passes too.
//   clang++ -std=c++20 -fobjc-arc -framework Metal -framework Foundation test_views_samplers.mm -o t && ./t
#import <Metal/Metal.h>
#include <cstdio>
#include <cmath>

static int gFailed;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); if (!ok) gFailed++; }

// Its getters and setters, for an SDK before macOS 26
@protocol ViewDescriptor
@property MTLPixelFormat pixelFormat;
@property MTLTextureType textureType;
@property NSRange levelRange, sliceRange;
@property MTLTextureSwizzleChannels swizzle;
@end
@protocol Views
- (id<MTLTexture>)newTextureViewWithDescriptor:(id)descriptor;
@end

static NSString *kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void sample_at(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float4 *o [[buffer(0)]]) {\n"
    "    o[0] = t.sample(s, float2(3.0, 3.0), level(0)); o[1] = t.sample(s, float2(0.5, 0.5), level(0)); }\n";

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
        id<MTLComputePipelineState> pso = lib ? [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"sample_at"] error:&err] : nil;
        if (!pso) { printf("no pipeline: %s\n", err.description.UTF8String); return 1; }
        auto sample = [&](id<MTLTexture> t, id<MTLSamplerState> s, float *out) {
            id<MTLBuffer> buf = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso]; [e setTexture:t atIndex:0]; [e setSamplerState:s atIndex:0]; [e setBuffer:buf offset:0 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            memcpy(out, buf.contents, 32);
        };
        auto is = [](const float *p, float r, float g, float b, float a) {
            return fabsf(p[0] - r) < .01f && fabsf(p[1] - g) < .01f && fabsf(p[2] - b) < .01f && fabsf(p[3] - a) < .01f; };

        // 1. Border colours, over a texture that is red
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
        id<MTLTexture> red = [dev newTextureWithDescriptor:td];
        uint8_t px[4] = { 255, 0, 0, 255 };
        [red replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:px bytesPerRow:4];
        const char *names[] = { "transparent black", "opaque black", "opaque white" };
        for (int c = 0; c < 3; c++) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            sd.borderColor = (MTLSamplerBorderColor)c;
            float o[8]; sample(red, [dev newSamplerStateWithDescriptor:sd], o);
            float rgb = c == 2 ? 1 : 0, a = c ? 1 : 0;
            char what[128]; snprintf(what, sizeof(what), "border %s: outside %g %g %g %g", names[c], o[0], o[1], o[2], o[3]);
            check(is(o, rgb, rgb, rgb, a) && is(o + 4, 1, 0, 0, 1), what);
        }

        // 2. Views: the parent is the texture they were made from, and level and slice count in that one
        td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = td.height = 64; td.arrayLength = 8; td.mipmapLevelCount = 5;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray
                                                           levels:NSMakeRange(1, 3) slices:NSMakeRange(2, 4)];
        id<MTLTexture> nested = [view newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                             levels:NSMakeRange(1, 1) slices:NSMakeRange(1, 1)];
        check(!base.parentTexture && !base.parentRelativeLevel && !base.parentRelativeSlice, "a texture has no parent");
        check(view.parentTexture == base && view.parentRelativeLevel == 1 && view.parentRelativeSlice == 2, "a view's parent, level and slice");
        check(nested.parentTexture == view && nested.parentRelativeLevel == 1 && nested.parentRelativeSlice == 1 && nested.width == 16,
              "a view of a view: the view is the parent");
        check(view.allocatedSize == base.allocatedSize, "a view's allocatedSize is its parent's");
        id<MTLBuffer> buf = [dev newBufferWithLength:65536 options:0];
        id<MTLTexture> linear = [buf newTextureWithDescriptor:[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                   width:64 height:64 mipmapped:NO] offset:0 bytesPerRow:256];
        check(view.rootResource == (id)base && linear.rootResource == (id)buf && !linear.parentTexture, "rootResource");
        __weak id<MTLTexture> weakBase;
        id<MTLTexture> kept;
        @autoreleasepool {
            id<MTLTexture> t = [dev newTextureWithDescriptor:td];
            weakBase = t; kept = [t newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        }
        check(weakBase && kept.parentTexture == weakBase, "a view keeps its parent");

        // 3. macOS 26's descriptor form: format, type, levels, slices and swizzle
        Class viewDesc = NSClassFromString(@"MTLTextureViewDescriptor");
        if (!viewDesc) printf("skip newTextureViewWithDescriptor: (before macOS 26)\n");
        else {
            uint8_t level2[16 * 16 * 4];
            for (int i = 0; i < 16 * 16; i++) { level2[i * 4] = 51; level2[i * 4 + 1] = 102; level2[i * 4 + 2] = 153; level2[i * 4 + 3] = 204; }
            [base replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:2 slice:3 withBytes:level2 bytesPerRow:64 bytesPerImage:0];
            id<ViewDescriptor> vd = [viewDesc new];
            vd.pixelFormat = MTLPixelFormatRGBA8Unorm; vd.textureType = MTLTextureType2D;
            vd.levelRange = NSMakeRange(2, 2); vd.sliceRange = NSMakeRange(3, 1);
            vd.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            id<MTLTexture> v = [(id<Views>)base newTextureViewWithDescriptor:vd];
            check(v && v.parentTexture == base && v.parentRelativeLevel == 2 && v.parentRelativeSlice == 3 && v.width == 16 &&
                  v.mipmapLevelCount == 2 && v.swizzle.red == MTLTextureSwizzleBlue, "newTextureViewWithDescriptor: what it says");
            float o[8] = {};
            if (v) sample(v, [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], o);
            char what[128]; snprintf(what, sizeof(what), "newTextureViewWithDescriptor: samples %g %g %g %g", o[4], o[5], o[6], o[7]);
            check(is(o + 4, .6f, .4f, .2f, 1), what);
        }

        // 4. Bytes of a pixel. RG8Unorm_sRGB is not among them: a Vulkan driver may not have it.
        struct { MTLPixelFormat f; NSUInteger bytes; const char *name; } fmts[] = {
            { MTLPixelFormatR8Unorm_sRGB, 1, "R8Unorm_sRGB" }, { MTLPixelFormatB5G6R5Unorm, 2, "B5G6R5Unorm" }, { MTLPixelFormatBGR5A1Unorm, 2, "BGR5A1Unorm" },
            { MTLPixelFormatRGBA8Unorm, 4, "RGBA8Unorm" } };
        for (auto &f : fmts) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f.f width:1024 height:1024 mipmapped:NO];
            NSUInteger size = [dev newTextureWithDescriptor:d].allocatedSize, want = f.bytes << 20;
            char what[128]; snprintf(what, sizeof(what), "%s, 1024x1024: allocatedSize %lu", f.name, (unsigned long)size);
            check(size >= want && size <= want + want / 8, what);   // a Mac's has up to 32 KiB of its own on top
        }
    }
    printf("%s\n", gFailed ? "FAILED" : "PASS");
    return gFailed != 0;
}

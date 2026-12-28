// SPDX-License-Identifier: GPL-2.0-or-later
// Textures bound at slots and sampled through samplers of an argument buffer, as Blender's EEVEE does: arrays, a
// sampler index of run time, depth comparison, gather, and a fragment's implicit level. Each answer is read back.
//   clang++ -std=c++20 -fobjc-arc -framework Metal -framework Foundation test_slot_argument_sampler.mm -o t && ./t
#import <Metal/Metal.h>
#include <cmath>
#include <cstdio>

int main() {
  @autoreleasepool {
    id<MTLDevice> d = MTLCreateSystemDefaultDevice();
    NSError *e = nil;
    NSString *src =
        @"#include <metal_stdlib>\nusing namespace metal;\nstruct S{array<sampler,3> s [[id(0)]];};\n"
         "kernel void k(texture2d_array<float> t [[texture(0)]],depth2d<float> z [[texture(1)]],texture2d<float> u "
         "[[texture(2)]],constant S&s [[buffer(0)]],device float4*o [[buffer(1)]],constant uint&n [[buffer(2)]]){\n"
         " o[0]=t.sample(s.s[0],float2(0.5),1,level(0)); o[1]=t.sample(s.s[1],float2(0.5),1,level(0)); "
         "o[2]=t.sample(s.s[n],float2(0.3),0,level(0)); "
         "o[3]=float4(z.sample_compare(s.s[2],float2(0.5),0.5),z.sample_compare(s.s[2],float2(0.5),0.1),0,0); "
         "o[4]=u.gather(s.s[0],float2(0.5)); o[5]=u.sample(s.s[1],float2(0.5),level(0));}\n"
         "struct V{float4 p [[position]];float2 uv;};vertex V v(uint i [[vertex_id]]){V o;float2 "
         "q=float2((i<<1)&2,i&2);o.uv=q;o.p=float4(q*2-1,0,1);return o;}\n"
         "fragment float4 f(V i [[stage_in]],texture2d_array<float> t [[texture(0)]],constant S&s "
         "[[buffer(0)]]){return t.sample(s.s[1],i.uv,1);}\n";
    id<MTLLibrary> l = [d newLibraryWithSource:src options:nil error:&e];
    if (!l) {
      NSLog(@"%@", e);
      return 1;
    }
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"k"] error:&e];
    if (!p) {
      printf("compute PSO: %s\n", e.description.UTF8String);
      return 1;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:2
                                                                                 height:2
                                                                              mipmapped:NO];
    id<MTLTexture> u = [d newTextureWithDescriptor:td];
    td.textureType = MTLTextureType2DArray;
    td.arrayLength = 2;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    float a[2][16];
    for (int L = 0; L < 2; L++)
      for (int i = 0; i < 4; i++)
        for (int c = 0; c < 4; c++)
          a[L][i * 4 + c] = L * 10 + i + c * 100;
    for (int L = 0; L < 2; L++)
      [t replaceRegion:MTLRegionMake2D(0, 0, 2, 2)
            mipmapLevel:0
                  slice:L
              withBytes:a[L]
            bytesPerRow:32
          bytesPerImage:64];
    [u replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:a[0] bytesPerRow:32];
    MTLTextureDescriptor *zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                  width:2
                                                                                 height:2
                                                                              mipmapped:NO];
    zd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    zd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> z = [d newTextureWithDescriptor:zd];
    id<MTLSamplerState> sm[3];
    for (int i = 0; i < 3; i++) {
      MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
      s.supportArgumentBuffers = YES;
      if (i)
        s.minFilter = s.magFilter = MTLSamplerMinMagFilterLinear;
      if (i == 2) {
        s.compareFunction = MTLCompareFunctionLess;
      }
      sm[i] = [d newSamplerStateWithDescriptor:s];
    }
    id<MTLArgumentEncoder> ae = [[l newFunctionWithName:@"k"] newArgumentEncoderWithBufferIndex:0];
    id<MTLBuffer> ab = [d newBufferWithLength:ae.encodedLength options:0];
    [ae setArgumentBuffer:ab offset:0];
    [ae setSamplerStates:sm withRange:NSMakeRange(0, 3)];
    id<MTLBuffer> o = [d newBufferWithLength:256 options:0];
    uint n = 0;
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rz = [MTLRenderPassDescriptor new];
    rz.depthAttachment.texture = z;
    rz.depthAttachment.loadAction = MTLLoadActionClear;
    rz.depthAttachment.clearDepth = 0.3;
    rz.depthAttachment.storeAction = MTLStoreActionStore;
    [[cb renderCommandEncoderWithDescriptor:rz] endEncoding];
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p];
    [c setTexture:t atIndex:0];
    [c setTexture:z atIndex:1];
    [c setTexture:u atIndex:2];
    [c setBuffer:ab offset:0 atIndex:0];
    [c setBuffer:o offset:0 atIndex:1];
    [c setBytes:&n length:4 atIndex:2];
    [c dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [c endEncoding];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [l newFunctionWithName:@"v"];
    rd.fragmentFunction = [l newFunctionWithName:@"f"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!rp) {
      printf("render PSO: %s\n", e.description.UTF8String);
      return 1;
    }
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                  width:1
                                                                                 height:1
                                                                              mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> ct = [d newTextureWithDescriptor:cd];
    MTLRenderPassDescriptor *r = [MTLRenderPassDescriptor new];
    r.colorAttachments[0].texture = ct;
    r.colorAttachments[0].loadAction = MTLLoadActionClear;
    r.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> x = [cb renderCommandEncoderWithDescriptor:r];
    [x setRenderPipelineState:rp];
    [x setFragmentTexture:t atIndex:0];
    [x setFragmentBuffer:ab offset:0 atIndex:0];
    [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [x endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    float g[4];
    [ct getBytes:g bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    float *O = (float *)o.contents;
    float want[7][4] = {{13, 113, 213, 313}, {11.5, 111.5, 211.5, 311.5}, {0, 100, 200, 300},         {0, 1, 0, 0},
                        {2, 3, 1, 0},        {1.5, 101.5, 201.5, 301.5},  {11.5, 111.5, 211.5, 311.5}};
    int bad = 0;
    for (int i = 0; i < 7; i++) {
      float *h = i < 6 ? O + 4 * i : g;
      int ok = 1;
      for (int k = 0; k < 4; k++)
        if (fabsf(h[k] - want[i][k]) > 0.01)
          ok = 0;
      bad += !ok;
      printf("%d: %g %g %g %g %s\n", i, h[0], h[1], h[2], h[3], ok ? "ok" : "BAD");
    }
    printf("status %ld error %s, bad=%d\n", (long)cb.status, cb.error.description.UTF8String ?: "-", bad);
    return bad ? 1 : 0;
  }
}

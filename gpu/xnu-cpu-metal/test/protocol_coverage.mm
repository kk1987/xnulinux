// SPDX-License-Identifier: BSD-2-Clause-Patent
// protocol_coverage: which selectors of Metal's protocols the plug-in's classes do not answer. An app that calls one
// dies with "unrecognized selector". Lists them; the exit status is 1 when a required one is missing.
// In the guest: clang++ -fobjc-arc -O2 protocol_coverage.mm -o protocol_coverage -framework Foundation -framework Metal
// After NativeMetal's test_protocol_selector_coverage (nmv2_objc_runtime_test.mm, BSD-2-Clause-Patent).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <set>
#include <string>

static unsigned requiredMissing, optionalMissing;
static std::set<std::string> seen;

static void check(Class cls, id instance, Protocol *proto, bool deep) {
    if (!proto) return;
    const std::string label = protocol_getName(proto);
    if (label == "NSObject") return;
    if (!seen.insert(std::string(class_getName(cls)) + "/" + label).second) return;
    for (int required = 1; required >= 0; required--) {
        unsigned count = 0;
        objc_method_description *methods = protocol_copyMethodDescriptionList(proto, required, YES, &count);
        for (unsigned i = 0; i < count; i++) {
            if (instance ? [instance respondsToSelector:methods[i].name] : [cls instancesRespondToSelector:methods[i].name]) continue;
            printf("%s %s %s %s\n", required ? "REQUIRED" : "optional", class_getName(cls), label.c_str(), sel_getName(methods[i].name));
            (required ? requiredMissing : optionalMissing)++;
        }
        free(methods);
    }
    if (!deep) return;
    unsigned count = 0;
    Protocol *__unsafe_unretained *parents = protocol_copyProtocolList(proto, &count);
    for (unsigned i = 0; i < count; i++) check(cls, instance, parents[i], true);
    free(parents);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no device\n"); return 2; }
        check(object_getClass(dev), dev, @protocol(MTLDevice), true);
        const struct { const char *cls, *proto; } pairs[] = {
            {"XcmBuffer", "MTLBuffer"}, {"XcmTexture", "MTLTexture"}, {"XcmHeap", "MTLHeap"}, {"XcmQueue", "MTLCommandQueue"},
            {"XcmCommandBuffer", "MTLCommandBuffer"}, {"XcmRenderEncoder", "MTLRenderCommandEncoder"},
            {"XcmComputeEncoder", "MTLComputeCommandEncoder"}, {"XcmBlitEncoder", "MTLBlitCommandEncoder"},
            {"XcmResourceStateEncoder", "MTLResourceStateCommandEncoder"},
            {"XcmArgumentEncoder", "MTLArgumentEncoder"}, {"XcmLibrary", "MTLLibrary"}, {"XcmFunction", "MTLFunction"},
            {"XcmRenderPipeline", "MTLRenderPipelineState"}, {"XcmTilePipeline", "MTLRenderPipelineState"},
            {"XcmComputePipeline", "MTLComputePipelineState"},
            {"XcmDepthStencil", "MTLDepthStencilState"}, {"XcmSampler", "MTLSamplerState"}, {"XcmEvent", "MTLEvent"},
            {"XcmSharedEvent", "MTLSharedEvent"}, {"XcmFence", "MTLFence"}, {"XcmBinaryArchive", "MTLBinaryArchive"},
            {"XcmResidencySet", "MTLResidencySet"},
        };
        for (const auto &p : pairs) {
            Class cls = objc_getClass(p.cls);
            if (!cls) { printf("NOCLASS %s %s\n", p.cls, p.proto); continue; }
            check(cls, nil, objc_getProtocol(p.proto), true);
            // The SPI of the same object, as the frameworks call it (required ones only decide the exit status with "spi")
            if (argc > 1) check(cls, nil, objc_getProtocol((std::string(p.proto) + "SPI").c_str()), true);
        }
        if (argc > 1) check(object_getClass(dev), dev, objc_getProtocol("MTLDeviceSPI"), true);
        printf("%u required, %u optional selectors missing\n", requiredMissing, optionalMissing);
    }
    return requiredMissing ? 1 : 0;
}

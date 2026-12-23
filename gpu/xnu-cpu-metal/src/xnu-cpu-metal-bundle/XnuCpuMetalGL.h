// SPDX-License-Identifier: GPL-2.0-or-later
// What Apple's OpenGL renderer (AppleMetalOpenGLRenderer.bundle) needs of a Metal driver beyond the public API.
//
// GLSL reaches the device as Metal's own function objects (-newFunctionWithGLCoreIR:inputsDescription:functionType:).
// Their bitcode is a compact form of LLVM IR, and their plug-in data the GL state that the shader depends on (vertex
// formats, alpha test, texture kinds). The renderer ships the library that makes plain AIR of the two; a Mac's compiler
// service runs it, and here the plug-in does, in the process.
#pragma once
#include <dlfcn.h>
#include <string_view>

@interface NSObject (XcmGLFunction)
- (NSData *)bitcodeData;
- (NSData *)pluginData;
@end

struct XcmGLCompiler {
    typedef void *(*Generate)(void *context, const void *code, size_t size, const void *state, size_t stateSize,
                              void **returned, size_t *returnedSize);
    std::mutex lock;   // the library keeps one service object
    Generate generate = nullptr;
    // LLVM's C API, of the LLVM that the library links, and two methods that this LLVM has in C++ only
#define XCM_LLVM(F)                                                                                                    \
    F(void *, LLVMContextCreate, ()) F(void, LLVMContextDispose, (void *)) F(void, LLVMDisposeModule, (void *))        \
    F(void *, LLVMGetFirstNamedMetadata, (void *)) F(void *, LLVMGetNextNamedMetadata, (void *))                       \
    F(const char *, LLVMGetNamedMetadataName, (void *, size_t *))                                                      \
    F(unsigned, LLVMGetNamedMetadataNumOperands, (void *, const char *))                                               \
    F(void, LLVMGetNamedMetadataOperands, (void *, const char *, void **))                                             \
    F(unsigned, LLVMGetMDNodeNumOperands, (void *)) F(void, LLVMGetMDNodeOperands, (void *, void **))                  \
    F(const char *, LLVMGetMDString, (void *, unsigned *)) F(void *, LLVMValueAsMetadata, (void *))                    \
    F(void *, LLVMMDStringInContext2, (void *, const char *, size_t))                                                  \
    F(void *, LLVMMDNodeInContext2, (void *, void **, size_t)) F(void *, LLVMInt32TypeInContext, (void *))             \
    F(void *, LLVMConstInt, (void *, unsigned long long, int)) F(void *, LLVMWriteBitcodeToMemoryBuffer, (void *))     \
    F(const char *, LLVMGetBufferStart, (void *)) F(size_t, LLVMGetBufferSize, (void *))                               \
    F(void, LLVMDisposeMemoryBuffer, (void *))                                                                         \
    F(void, _ZN4llvm6Module18eraseNamedMetadataEPNS_11NamedMDNodeE, (void *, void *))                                  \
    F(void, _ZN4llvm6MDNode18replaceOperandWithEjPNS_8MetadataE, (void *, unsigned, void *))
#define XCM_LLVM_FIELD(R, name, args) R(*name) args = nullptr;
    XCM_LLVM(XCM_LLVM_FIELD)

    XcmGLCompiler() {
        void *llvm = dlopen("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib",
                            RTLD_NOW | RTLD_LOCAL);
        void *gl = dlopen("/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib",
                          RTLD_NOW | RTLD_LOCAL);
        if (!llvm || !gl) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no OpenGL shader library: %{public}s", dlerror() ?: "?");
            return;
        }
        bool whole = true;
#define XCM_LLVM_LOAD(R, name, args) if (!(name = (R(*) args)dlsym(llvm, #name))) whole = false;
        XCM_LLVM(XCM_LLVM_LOAD)
        auto initialize = (void (*)())dlsym(gl, "oglCodeGenServiceInitialize");
        auto entry = (Generate)dlsym(gl, "oglCodeGenServiceGenerateIRWithPluginDataAndPluginReturnData");
        if (!whole || !initialize || !entry) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: the OpenGL shader library lacks an entry point");
            return;
        }
        initialize();
        generate = entry;
    }

    std::vector<void *> operands(void *node) {
        std::vector<void *> out(LLVMGetMDNodeNumOperands(node));
        if (!out.empty()) LLVMGetMDNodeOperands(node, out.data());
        return out;
    }
    std::string_view string(void *value) {
        unsigned length = 0;
        const char *text = value ? LLVMGetMDString(value, &length) : nullptr;
        return text ? std::string_view(text, length) : std::string_view();
    }
    // A uniform block's argument states its bytes ("air.buffer_size") but not its type's size, and metal2vulkan then
    // answers no reflection, without which the renderer binds no textures. Stated as the library states the plain
    // uniforms': bytes, one each.
    void stateSizes(void *context, void *module, const char *stage) {
        std::vector<void *> entries(LLVMGetNamedMetadataNumOperands(module, stage));
        if (!entries.empty()) LLVMGetNamedMetadataOperands(module, stage, entries.data());
        for (void *entry : entries) {
            std::vector<void *> parts = operands(entry);   // the function, its outputs, its arguments
            if (parts.size() < 3 || !parts[2]) continue;
            std::vector<void *> arguments = operands(parts[2]);
            for (size_t i = 0; i < arguments.size(); i++) {
                bool buffer = false, sized = false;
                std::vector<void *> made;
                std::vector<void *> stated = operands(arguments[i]);
                for (void *value : stated) {
                    std::string_view key = string(value);
                    buffer |= key == "air.buffer";
                    sized |= key == "air.arg_type_size";
                }
                if (!buffer || sized) continue;
                for (void *value : stated) {
                    if (string(value) == "air.arg_type_name")
                        for (const char *key : {"air.arg_type_size", "air.arg_type_align_size"}) {
                            made.push_back(LLVMMDStringInContext2(context, key, strlen(key)));
                            made.push_back(LLVMValueAsMetadata(LLVMConstInt(LLVMInt32TypeInContext(context), 1, 0)));
                        }
                    made.push_back(LLVMValueAsMetadata(value));
                }
                _ZN4llvm6MDNode18replaceOperandWithEjPNS_8MetadataE(LLVMValueAsMetadata(parts[2]), (unsigned)i,
                                                                    LLVMMDNodeInContext2(context, made.data(), made.size()));
            }
        }
    }

    // The function's AIR bitcode, and what the renderer wants back with the pipeline's reflection
    NSData *air(NSData *code, NSData *state, NSData **returned) {
        std::lock_guard<std::mutex> lk(lock);
        if (!generate || !code.length) return nil;
        void *context = LLVMContextCreate(), *back = nullptr;
        size_t backSize = 0;
        NSData *result = nil;
        if (void *module = generate(context, code.bytes, code.length, state.bytes, state.length, &back, &backSize)) {
            // "gld.plugin_info" and the like are the library's notes to itself, no part of AIR; the language is stated as
            // "OpenGL GLSL", which metal2vulkan does not know, and need not be stated
            for (void *node = LLVMGetFirstNamedMetadata(module); node;) {
                void *next = LLVMGetNextNamedMetadata(node);
                size_t length = 0;
                const char *name = LLVMGetNamedMetadataName(node, &length);
                if (std::string_view kind(name, length); kind.starts_with("gld.") || kind == "air.language_version")
                    _ZN4llvm6Module18eraseNamedMetadataEPNS_11NamedMDNodeE(module, node);
                node = next;
            }
            for (const char *stage : {"air.vertex", "air.fragment", "air.kernel"}) stateSizes(context, module, stage);
            if (void *buffer = LLVMWriteBitcodeToMemoryBuffer(module)) {
                result = [NSData dataWithBytes:LLVMGetBufferStart(buffer) length:LLVMGetBufferSize(buffer)];
                LLVMDisposeMemoryBuffer(buffer);
            }
            LLVMDisposeModule(module);
        }
        LLVMContextDispose(context);
        if (back) *returned = [NSData dataWithBytesNoCopy:back length:backSize freeWhenDone:YES];
        return result;
    }
    static XcmGLCompiler &shared() {
        static XcmGLCompiler *compiler = new XcmGLCompiler;
        return *compiler;
    }
};

static id xcmDev_newLibraryFromNSData(id self, NSData *nsdata, const char *origin, NSError **error);
static char kGLFunctionKey, kGLReturnKey;

// `fn` as this device's function: itself, or the one made of a GLSL function (made once). nil when it cannot be made.
static id<MTLFunction> xcmDeviceFunction(id device, id<MTLFunction> fn) {
    if (!fn || [fn isKindOfClass:[XcmFunction class]] || ![fn respondsToSelector:@selector(bitcodeData)] ||
        ![fn respondsToSelector:@selector(pluginData)])
        return fn;
    @synchronized(fn) {
        if (id made = objc_getAssociatedObject(fn, &kGLFunctionKey)) return made;
        NSData *returned = nil;
        NSData *air = XcmGLCompiler::shared().air([(id)fn bitcodeData], [(id)fn pluginData], &returned);
        XcmLibrary *library = air ? xcmDev_newLibraryFromNSData(device, air, "glsl", nil) : nil;
        id<MTLFunction> made = [library newFunctionWithName:fn.name];
        if (!made) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no function of GLSL (air=%lu bytes): %{public}s",
                         (unsigned long)air.length, xm2v_last_error() ?: "?");
            return nil;
        }
        objc_setAssociatedObject(fn, &kGLReturnKey, returned, OBJC_ASSOCIATION_RETAIN);
        objc_setAssociatedObject(fn, &kGLFunctionKey, made, OBJC_ASSOCIATION_RETAIN);
        return made;
    }
}
static NSData *xcmGLReturnData(id<MTLFunction> fn) { return fn ? objc_getAssociatedObject(fn, &kGLReturnKey) : nil; }

@interface XcmObject (GL)
@end
@implementation XcmObject (GL)
// -isComplete and the like, of a buffer or a texture: whether the GPU is done with the work committed for it
- (XcmCommandBuffer *)xcmPendingUse {
    XcmCommandBuffer *use = nil;
    @synchronized(self) { use = _lastUse; }
    return use.status < MTLCommandBufferStatusCompleted ? use : nil;
}
@end
#define XCM_GL_RESOURCE                                                          \
    -(BOOL)isComplete { return [self xcmPendingUse] == nil; }                     \
    -(BOOL)isWriteComplete { return [self xcmPendingUse] == nil; }                \
    -(void)waitUntilComplete { [[self xcmPendingUse] waitUntilCompleted]; }
@interface XcmBuffer (GL)
@end
@implementation XcmBuffer (GL)
XCM_GL_RESOURCE
@end
@interface XcmTexture (GL)
@end
@implementation XcmTexture (GL)
XCM_GL_RESOURCE
- (uint32_t)swizzleKey {
    MTLTextureSwizzleChannels s = self.swizzle;
    return (uint32_t)s.red | (uint32_t)s.green << 8 | (uint32_t)s.blue << 16 | (uint32_t)s.alpha << 24;
}
- (BOOL)canGenerateMipmapLevels { return NO; }   // the CPU path; the renderer's blit encoder makes them
@end

@interface XcmCommandBuffer (GL)
@end
@implementation XcmCommandBuffer (GL)
- (void)commitAndHold { [self commit]; }
@end

@interface XcmRenderEncoder (GL)
@end
@implementation XcmRenderEncoder (GL)
// Metal restarts a strip at the largest index and these say when GL does not; Vulkan's viewport transform, line width and
// clears need no word from the renderer.
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index { (void)enabled; (void)index; }
- (void)setViewportTransformEnabled:(BOOL)enabled { (void)enabled; }
- (void)setProvokingVertexMode:(NSUInteger)mode { (void)mode; }
- (void)setLineWidth:(float)width { (void)width; }
- (void)setPointSize:(float)size { (void)size; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)enableNullBufferBinds:(BOOL)enabled { (void)enabled; }
@end
@interface XcmComputeEncoder (GL)
@end
@implementation XcmComputeEncoder (GL)
- (void)enableNullBufferBinds:(BOOL)enabled { (void)enabled; }
@end

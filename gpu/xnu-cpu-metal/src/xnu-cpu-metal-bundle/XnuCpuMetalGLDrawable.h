// SPDX-License-Identifier: GPL-2.0-or-later
// OpenGL into an NSView (NSOpenGLContext.view, CGLSetSurface): the two buffers of a window-server surface.
//
// Apple's renderer asks the device for a GL drawable, has SkyLight bind the surface to the accelerator, and takes the
// surface's buffers from the drawable. SkyLight binds with IOAccelCreateSurface, IOKit's client of a kernel object that
// holds the surface's size and buffers. Our accelerator has no such object. Nothing outside the process uses it (AppKit
// or SkyLight copies the finished buffer and presents the copy), so it lives here: the first -newGLDrawable points
// SkyLight's four imports of that client at the functions below.
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/log.h>
#include <ptrauth.h>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

// A CGSRegion: rectangles follow; the bounds are in pixels
struct XcmRegion {
    uint32_t count;
    struct { int16_t x, y, width, height; } bounds;
};

struct XcmGLSurface {
    uint32_t windowServerID;
    int width = 0, height = 0;
    IOSurfaceRef buffers[2] = {};

    explicit XcmGLSurface(uint32_t surface) : windowServerID(surface) {}
    XcmGLSurface(const XcmGLSurface &) = delete;
    ~XcmGLSurface() { dropBuffers(); }
    void dropBuffers() {
        for (IOSurfaceRef &buffer : buffers) {
            if (buffer) CFRelease(buffer);
            buffer = nullptr;
        }
    }
    void resize(int w, int h) {
        if (w == width && h == height) return;
        dropBuffers();
        width = w;
        height = h;
    }
    IOSurfaceRef buffer(uint64_t index) {
        if (index >= std::size(buffers) || width <= 0 || height <= 0) return nullptr;
        if (!buffers[index])
            buffers[index] = IOSurfaceCreate((__bridge CFDictionaryRef)@{
                (id)kIOSurfaceWidth : @(width),
                (id)kIOSurfaceHeight : @(height),
                (id)kIOSurfaceBytesPerElement : @4,
                (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
            });
        return buffers[index];
    }
};

static std::mutex gGLSurfaceLock;
static std::unordered_map<void *, std::unique_ptr<XcmGLSurface>> gGLSurfaces;   // by connection, the surface's address

static XcmGLSurface *xcmGLSurfaceWithID(uint32_t surface) {
    for (auto &[connection, entry] : gGLSurfaces)
        if (entry->windowServerID == surface) return entry.get();
    return nullptr;
}

// IOKit's own, for a connection that is not of ours
static kern_return_t (*gIOAccelDestroySurface)(void *);
static kern_return_t (*gIOAccelSetShape)(void *, const XcmRegion *, uint32_t, uint32_t);
static kern_return_t (*gIOAccelSurfaceControl)(void *, uint32_t, uint32_t, uint32_t *);

static kern_return_t xcmIOAccelCreateSurface(io_service_t, uint32_t surface, uint32_t, void **connection) {
    std::lock_guard<std::mutex> lk(gGLSurfaceLock);
    auto entry = std::make_unique<XcmGLSurface>(surface);
    *connection = entry.get();
    gGLSurfaces[*connection] = std::move(entry);
    return KERN_SUCCESS;
}

static kern_return_t xcmIOAccelDestroySurface(void *connection) {
    {
        std::lock_guard<std::mutex> lk(gGLSurfaceLock);
        if (gGLSurfaces.erase(connection)) return KERN_SUCCESS;
    }
    return gIOAccelDestroySurface(connection);
}

static kern_return_t xcmIOAccelSetShape(void *connection, const XcmRegion *shape, uint32_t options, uint32_t size) {
    {
        std::lock_guard<std::mutex> lk(gGLSurfaceLock);
        if (auto it = gGLSurfaces.find(connection); it != gGLSurfaces.end()) {
            it->second->resize(shape->bounds.width, shape->bounds.height);
            return KERN_SUCCESS;
        }
    }
    return gIOAccelSetShape(connection, shape, options, size);
}

static kern_return_t xcmIOAccelSurfaceControl(void *connection, uint32_t control, uint32_t argument, uint32_t *result) {
    constexpr uint32_t kBufferPort = 0x14;   // the argument is the buffer's index
    {
        std::lock_guard<std::mutex> lk(gGLSurfaceLock);
        if (auto it = gGLSurfaces.find(connection); it != gGLSurfaces.end()) {
            IOSurfaceRef buffer = control == kBufferPort ? it->second->buffer(argument) : nullptr;
            if (!buffer) return kIOReturnUnsupported;
            *result = IOSurfaceCreateMachPort(buffer);
            return KERN_SUCCESS;
        }
    }
    return gIOAccelSurfaceControl(connection, control, argument, result);
}

template <typename T> static bool xcmPeek(uint64_t address, T *value) {
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), address, sizeof(T), (mach_vm_address_t)value, &got) == KERN_SUCCESS;
}

// The pointer that the stub at `stub` jumps through (adrp x17; add x17), 0 where the code is no such stub
static uint64_t xcmStubSlot(uint64_t stub) {
    uint32_t code[2];
    if (!xcmPeek(stub, &code) || (code[0] & 0x9f000000) != 0x90000000 || (code[1] & 0xffc00000) != 0x91000000) return 0;
    int64_t pages = (int64_t)((uint64_t)((code[0] >> 5 & 0x7ffff) << 2 | (code[0] >> 29 & 3)) << 43) >> 43;
    return (stub & ~0xfffull) + pages * 0x1000 + (code[1] >> 10 & 0xfff);
}

// Point SkyLight's imports at the functions above, in this process. The shared cache gives all its libraries one slot per
// function, so OpenGL's and CoreDisplay's calls go the same way. False, and nothing changed that matters, where they
// are not found: the renderer then gets no drawable and the view stays empty.
static bool xcmRedirectSurfaceClient() {
    struct Import {
        const char *name;
        void *replacement;
        void *original = nullptr;
        uint64_t slot = 0;
    };
    // The one that makes our connections comes last: until it is in place the others only pass calls on.
    Import imports[] = {
        {"IOAccelDestroySurface", (void *)xcmIOAccelDestroySurface},
        {"IOAccelSetSurfaceFramebufferShape", (void *)xcmIOAccelSetShape},
        {"IOAccelSurfaceControl", (void *)xcmIOAccelSurfaceControl},
        {"IOAccelCreateSurface", (void *)xcmIOAccelCreateSurface},
    };
    for (Import &import : imports)
        if (!(import.original = dlsym(RTLD_DEFAULT, import.name))) return false;
    gIOAccelDestroySurface = (decltype(gIOAccelDestroySurface))imports[0].original;
    gIOAccelSetShape = (decltype(gIOAccelSetShape))imports[1].original;
    gIOAccelSurfaceControl = (decltype(gIOAccelSurfaceControl))imports[2].original;

    // What the slot holds: signed with its address on arm64e, plain on arm64
    auto signedFor = [](void *function, uint64_t slot) {
        return ptrauth_sign_unauthenticated(ptrauth_strip(function, ptrauth_key_asia), ptrauth_key_asia, (void *)slot);
    };
    void *bind = dlsym(RTLD_DEFAULT, "SLSBindSurface");
    Dl_info skylight;
    if (!bind || !dladdr(bind, &skylight)) return false;
    unsigned long size = 0;
    auto text = (const uint32_t *)getsectiondata((const mach_header_64 *)skylight.dli_fbase, "__TEXT", "__text", &size);
    const uint32_t *end = text + size / sizeof(*text);
    size_t missing = std::size(imports);
    std::unordered_set<uint64_t> seen;
    for (const uint32_t *code = text; code < end && missing; code++) {
        if (*code >> 26 != 0x25) continue;   // bl
        uint64_t target = (uint64_t)code + ((int64_t)((uint64_t)*code << 38) >> 36);
        if ((target >= (uint64_t)text && target < (uint64_t)end) || !seen.insert(target).second) continue;
        uint64_t slot = xcmStubSlot(target);
        void *held;
        if (!slot || !xcmPeek(slot, &held)) continue;
        for (Import &import : imports)
            if (!import.slot && held == signedFor(import.original, slot)) {
                import.slot = slot;
                missing--;
            }
    }
    if (missing) return false;
    for (const Import &import : imports) {
        // A private copy of the shared cache's page
        if (mach_vm_protect(mach_task_self(), import.slot, sizeof(void *), false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
            return false;
        *(void **)import.slot = signedFor(import.replacement, import.slot);
        mach_vm_protect(mach_task_self(), import.slot, sizeof(void *), false, VM_PROT_READ);
    }
    return true;
}

// The surface of one view, as the renderer sees it. It draws into the buffers in turn and has CGL present; no word of that
// comes here.
@interface XcmGLDrawable : NSObject
@end
@implementation XcmGLDrawable {
    uint32_t _surface, _colorDepthMode;
    uint64_t _mode;
    int _width, _height;
}
- (int)setDrawableSurface:(uint32_t)surface
                     mode:(uint64_t)mode
           colorDepthMode:(uint32_t)colorDepthMode
                     face:(uint32_t)face
                    level:(uint32_t)level
                 volatile:(uint32_t)isVolatile
              fixedSource:(uint32_t)fixedSource
             scaleOptions:(uint32_t)scaleOptions
              scaledWidth:(uint32_t)scaledWidth
             scaledHeight:(uint32_t)scaledHeight {
    std::lock_guard<std::mutex> lk(gGLSurfaceLock);
    XcmGLSurface *entry = xcmGLSurfaceWithID(surface);
    if (!entry) return kIOReturnBadArgument;
    _surface = surface;
    _mode = mode;
    _colorDepthMode = colorDepthMode;
    _width = fixedSource ? (int)scaledWidth : entry->width;   // kCGLCPSurfaceBackingSize
    _height = fixedSource ? (int)scaledHeight : entry->height;
    return KERN_SUCCESS;
}
- (void)clearDrawable {
    _surface = 0;
    _width = _height = 0;
}
- (int)width { return _width; }
- (int)height { return _height; }
- (int)surfaceWidth { return _width; }
- (int)surfaceHeight { return _height; }
- (uint64_t)windowMode { return _mode; }
// The renderer releases it. With nil it draws into a texture of its own, which AppKit's views show as well; so for the
// formats other than 8 bits per component, and for a size that is not the surface's.
- (IOSurfaceRef)lookupIOSurfaceAtIndex:(uint64_t)index CF_RETURNS_RETAINED {
    constexpr uint32_t kDepthFormat = 0xf, kDepth8888 = 4;
    std::lock_guard<std::mutex> lk(gGLSurfaceLock);
    XcmGLSurface *entry = xcmGLSurfaceWithID(_surface);
    if (!entry || entry->width != _width || entry->height != _height || (_colorDepthMode & kDepthFormat) != kDepth8888) return nullptr;
    IOSurfaceRef buffer = entry->buffer(index);
    return buffer ? (IOSurfaceRef)CFRetain(buffer) : nullptr;
}
// Whoever presents the copy paces it
- (int)setSwapInterval:(uint32_t)interval limit:(uint32_t)limit { return KERN_SUCCESS; }
- (int)setSwapRectX:(int)x y:(int)y w:(int)width h:(int)height { return KERN_SUCCESS; }
@end

static id xcmDev_newGLDrawable(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newGLDrawable(id self, SEL) {
    static bool ready;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        ready = xcmRedirectSurfaceClient();
        if (!ready) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: SkyLight's surface client was not found; OpenGL views stay empty");
    });
    return ready ? [XcmGLDrawable new] : nil;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// OpenGL drawn straight into an NSView: each flushed frame is compared with the buffer that AppKit takes for the
// screen. Run it as the logged-in user, and after each macOS update: XnuCpuMetalGLDrawable.h uses private interfaces.
//   clang++ -std=c++20 -fobjc-arc -Wno-deprecated-declarations -framework Cocoa -framework OpenGL \
//     -framework IOSurface test_gl_view.mm -o t && ./t
#define GL_SILENCE_DEPRECATION
#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/gl.h>
#import <objc/runtime.h>
#include <cstdio>
#include <cstdlib>

static int gFailed;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); if (!ok) gFailed++; }

static IOSurfaceRef gTaken;   // the buffer of the last flush

// Have AppKit's surface object leave its front buffer in gTaken
static bool watchFrontBuffer() {
    SEL front = NSSelectorFromString(@"frontBuffer");
    Method method = class_getInstanceMethod(NSClassFromString(@"NSIOAccelSurface"), front);
    if (!method) return false;
    auto original = (IOSurfaceRef(*)(id, SEL))method_getImplementation(method);
    method_setImplementation(method, imp_implementationWithBlock(^IOSurfaceRef(id surface) {
        IOSurfaceRef buffer = original(surface, front);
        if (buffer) CFRetain(buffer);
        if (gTaken) CFRelease(gTaken);
        return gTaken = buffer;
    }));
    return true;
}

static NSOpenGLContext *makeContext(NSView *view, NSOpenGLContext *share) {
    NSOpenGLPixelFormatAttribute attributes[] = {NSOpenGLPFAAccelerated, NSOpenGLPFADoubleBuffer,
                                                 NSOpenGLPFAColorSize, 24, NSOpenGLPFAAlphaSize, 8,
                                                 NSOpenGLPFADepthSize, 24, 0};
    NSOpenGLPixelFormat *format = [[NSOpenGLPixelFormat alloc] initWithAttributes:attributes];
    NSOpenGLContext *context = [[NSOpenGLContext alloc] initWithFormat:format shareContext:share];
    context.view = view;
    return context;
}

static void fill(int x, int y, int width, int height, uint32_t rgb) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, y, width, height);
    glClearColor((rgb >> 16 & 255) / 255.f, (rgb >> 8 & 255) / 255.f, (rgb & 255) / 255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}

static bool pixelIs(int x, int y, uint32_t rgb) {
    auto row = (const uint8_t *)IOSurfaceGetBaseAddress(gTaken) + IOSurfaceGetBytesPerRow(gTaken) * y;
    uint32_t got = ((const uint32_t *)row)[x];
    for (int shift = 0; shift < 24; shift += 8)
        if (abs((int)(got >> shift & 255) - (int)(rgb >> shift & 255)) > 2) return false;
    return true;
}

// Frame n: a colour of its own, with a red corner at the lower left. True where AppKit took just that.
static bool frameArrives(NSOpenGLContext *context, int n) {
    [context makeCurrentContext];
    NSSize size = [context.view convertRectToBacking:context.view.bounds].size;
    int width = size.width, height = size.height;
    uint32_t colour = 0x40 | (n % 8 * 32) << 8 | (n / 8 % 8 * 32) << 16;
    glViewport(0, 0, width, height);
    fill(0, 0, width, height, colour);
    fill(0, 0, width / 4, height / 4, 0xff0000);
    if (gTaken) CFRelease(gTaken);
    gTaken = nullptr;
    [context flushBuffer];
    if (glGetError() || !gTaken) return false;
    if ((int)IOSurfaceGetWidth(gTaken) != width || (int)IOSurfaceGetHeight(gTaken) != height) return false;
    if (IOSurfaceLock(gTaken, kIOSurfaceLockReadOnly, nullptr)) return false;
    bool right = pixelIs(1, height - 2, 0xff0000) && pixelIs(1, 1, colour) && pixelIs(width - 2, 1, colour) &&
                 pixelIs(width - 2, height - 2, colour) && pixelIs(width / 2, height / 2, colour);
    IOSurfaceUnlock(gTaken, kIOSurfaceLockReadOnly, nullptr);
    return right;
}

static NSView *addView(NSWindow *window, NSRect frame) {
    NSView *view = [[NSView alloc] initWithFrame:frame];
    view.wantsBestResolutionOpenGLSurface = YES;
    [window.contentView addSubview:view];
    return view;
}

int main() {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        if (!watchFrontBuffer()) { fprintf(stderr, "AppKit has no -[NSIOAccelSurface frontBuffer]\n"); return 1; }
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(40, 120, 640, 320)
                                                       styleMask:NSWindowStyleMaskTitled
                                                         backing:NSBackingStoreBuffered
                                                           defer:NO];
        window.releasedWhenClosed = NO;
        window.title = @"test_gl_view";
        [window orderFrontRegardless];

        NSView *view = addView(window, NSMakeRect(10, 10, 300, 300));
        NSOpenGLContext *context = makeContext(view, nil);
        [context makeCurrentContext];
        printf("%s\n", glGetString(GL_RENDERER));
        int wrong = 0;
        for (int n = 0; n < 100; n++) wrong += !frameArrives(context, n);
        check(!wrong, "100 frames in a view");

        wrong = 0;
        for (int n = 0; n < 40; n++) {
            [view setFrame:NSMakeRect(10, 10, 60 + n * 37 % 240, 60 + n * 53 % 240)];
            [context update];
            wrong += !frameArrives(context, n);
        }
        check(!wrong, "40 sizes of the view");

        NSOpenGLContext *second = makeContext(addView(window, NSMakeRect(330, 10, 300, 300)), context);
        wrong = 0;
        for (int n = 0; n < 40; n++) wrong += !frameArrives(context, n) + !frameArrives(second, n + 9);
        check(!wrong, "two views, contexts shared");

        [context clearDrawable];
        check(frameArrives(second, 5), "the second view after the first is detached");
        context.view = view;
        check(frameArrives(context, 6), "the first view attached again");
        [NSOpenGLContext clearCurrentContext];
    }
    printf(gFailed ? "%d failed\n" : "all passed\n", gFailed);
    return gFailed != 0;
}

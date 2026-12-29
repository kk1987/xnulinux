// SPDX-License-Identifier: GPL-2.0-or-later
#include <os/lock.h>
#include <objc/message.h>
// XnuCpuMetal.bundle — Pure-CPU Metal plugin for xnulinux (macOS 27).
// Principal class: XnuCpuMetalDevice (subclass of IOGPUMetalDevice).
// Backend: libxnu_m2v.dylib (steelbrain/metal2vulkan) -> libvulkan.1.dylib -> Mesa lavapipe (libvulkan_lvp.dylib).

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <dlfcn.h>
#include <ptrauth.h>
#include <fcntl.h>
#include <os/log.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <algorithm>
#include <atomic>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>
#include <deque>
#include <functional>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xnu_m2v.h"
#include "XnuCpuMetalShim.h"

@interface IOGPUMetalDevice : NSObject
@end

@protocol XcmOriginalStitching
- (NSString *)newDagStringWithGraphs:(NSArray<MTLFunctionStitchingGraph *> *)graphs;
@end

@interface MTLFunctionConstantValues (XcmPrivateAccess)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end

@protocol XcmPrivateConstantValue
- (NSUInteger)dataType;
- (void *)data;
- (NSUInteger)index;
- (NSString *)name;
@end

// MTLTextureViewDescriptor (macOS 26; minLOD is macOS 27's) by its getters, for SDKs that do not have it
@protocol XcmTextureViewDescriptor
- (MTLPixelFormat)pixelFormat;
- (MTLTextureType)textureType;
- (NSRange)levelRange;
- (NSRange)sliceRange;
- (MTLTextureSwizzleChannels)swizzle;
- (float)minLOD;
@end

static bool xcmTraceOn() { static bool on = getenv("XNU_CPU_METAL_TRACE") != nullptr; return on; }

static NSError *xcmError(NSString *domain, NSInteger code, const char *fallback) {
    const char *msg = xm2v_last_error();
    NSString *desc = (msg && msg[0]) ? [NSString stringWithUTF8String:msg]
                                     : [NSString stringWithUTF8String:(fallback ?: "XnuCpuMetal error")];
    // Every error the device hands back is logged too: a caller such as WindowServer may abort on it, and its
    // stderr is not kept
    os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: %{public}@ %ld: %{public}@", domain, (long)code, desc);
    return [NSError errorWithDomain:domain code:code userInfo:@{NSLocalizedDescriptionKey: desc}];
}

static uint64_t xcmConstantBytes(uint64_t type) {
    switch (type) {
        case 3: case 29: case 33: return 4;
        case 4: case 30: case 34: return 8;
        case 5: case 31: case 35: return 12;
        case 6: case 32: case 36: return 16;
        case 16: case 37: case 41: case 121: return 2;
        case 17: case 38: case 42: case 122: return 4;
        case 18: case 39: case 43: case 123: return 6;
        case 19: case 40: case 44: case 124: return 8;
        case 45: case 49: case 53: return 1;
        case 46: case 50: case 54: return 2;
        case 47: case 51: case 55: return 3;
        case 48: case 52: case 56: return 4;
        case 81: case 85: return 8;
        case 82: case 86: return 16;
        case 83: case 87: return 24;
        case 84: case 88: return 32;
        default: return 0;
    }
}

/* ======================== MTLCompiler CodeGen (Stitched Libraries) ======================== */

typedef void (^XcmCodeGenReply)(int32_t status, const void *reply, size_t length, const char *message);

static void *xcmRunBlock(void *block) {
    @autoreleasepool { ((__bridge void (^)(void))block)(); }
    return nullptr;
}

static void xcmOnLargeStack(void (^body)(void)) {
    pthread_attr_t attr;
    pthread_t thread;
    if (pthread_attr_init(&attr)) { body(); return; }
    bool made = !pthread_attr_setstacksize(&attr, 16u << 20) &&
                !pthread_create(&thread, &attr, xcmRunBlock, (__bridge void *)body);
    pthread_attr_destroy(&attr);
    if (made) pthread_join(thread, nullptr);
    else body();
}

static std::string gXcmCacheDir;

// A whole metallib: "MTLB" and the file size its header states (at 16) is its length. A cache file cut short
// by a crash between its write and its rename is not.
static bool xcmWholeMetallib(const void *bytes, size_t length) {
    uint64_t stated = 0;
    if (!bytes || length < 24 || memcmp(bytes, "MTLB", 4)) return false;
    memcpy(&stated, (const uint8_t *)bytes + 16, 8);
    return stated == length;
}

// Keeps the codegen (msl/) and reflection (refl/) caches under the cache directory bounded: at most once a day
// across processes (the stamp file's time), entries are dropped oldest first (a hit renews an entry's time) down
// to three quarters of each directory's cap, and temporary files a crash left behind go after an hour. metal2vulkan
// bounds its own g<N>/ directories itself.
static void xcmPruneCaches() {
    if (gXcmCacheDir.empty()) return;
    static std::atomic<bool> started{false};
    if (started.exchange(true)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        std::string stamp = gXcmCacheDir + "/.pruned";
        struct stat st = {};
        time_t now = time(nullptr);
        if (stat(stamp.c_str(), &st) == 0 && now - st.st_mtime < 24 * 3600) return;
        int fd = open(stamp.c_str(), O_CREAT | O_WRONLY, 0600);
        if (fd < 0) return;
        futimes(fd, nullptr);
        close(fd);
        struct Entry { time_t mtime; off_t size; std::string path; };
        static const struct { const char *dir; uint64_t cap; } kDirs[] = {{"msl", 512ull << 20}, {"refl", 64ull << 20}};
        for (const auto &d : kDirs) {
            std::string root = gXcmCacheDir + "/" + d.dir;
            std::vector<Entry> entries;
            uint64_t total = 0;
            DIR *top = opendir(root.c_str());
            if (!top) continue;
            while (struct dirent *b = readdir(top)) {
                if (b->d_name[0] == '.') continue;
                std::string bucket = root + "/" + b->d_name;
                DIR *in = opendir(bucket.c_str());
                if (!in) continue;
                while (struct dirent *e = readdir(in)) {
                    if (e->d_name[0] == '.') continue;
                    std::string path = bucket + "/" + e->d_name;
                    if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode)) continue;
                    if (strstr(e->d_name, ".tmp.")) {
                        if (now - st.st_mtime > 3600) unlink(path.c_str());
                        continue;
                    }
                    entries.push_back({st.st_mtime, st.st_size, path});
                    total += (uint64_t)st.st_size;
                }
                closedir(in);
            }
            closedir(top);
            if (total <= d.cap) continue;
            std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.mtime < b.mtime; });
            for (const Entry &e : entries) {
                if (total <= d.cap / 4 * 3) break;
                if (!unlink(e.path.c_str())) total -= (uint64_t)e.size;
            }
        }
    });
}

// The compiler runs in com.apple.MTLCompilerService, as it does for Apple's own devices, and not in the process
// that asks. Apple's LLVM exports C++ templates as weak symbols, and dyld binds those to the first image that has
// them: in an app that links an LLVM of its own (Blender's liboslexec) MTLCompiler ran half on the app's LLVM and
// crashed at the first shader.
static const char *xcmCompilerVersion() {
    static char version[16] = "32023";
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        char link[PATH_MAX];
        ssize_t n = readlink("/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/Current", link,
                             sizeof(link) - 1);
        if (n <= 0) return;
        link[n] = 0;
        if (unsigned long v = strtoul(link, nullptr, 10)) snprintf(version, sizeof(version), "%lu", v);
    });
    return version;
}

static NSString *xcmQuoteArg(NSString *text);

// Where the compiler keeps the built metal_stdlib module (8 MB for each set of language options), and the token that
// lets the service write there: as Metal.framework sends for Apple's own devices, and in a place that Chromium's GPU
// sandbox lets a token be issued for. Without -fmodules-cache-path the service built the module again for every
// library, 150 to 280 ms each time, against 5 ms with the module there.
struct XcmModuleCache {
    NSString *path;
    const char *token;
};
static const XcmModuleCache &xcmServiceModuleCache() {
    static XcmModuleCache cache = {};
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        auto where = (NSString *(*)(void))dlsym(RTLD_DEFAULT, "MTLGetModulesCachePath");
        auto issue = (char *(*)(const char *, const char *, uint32_t))dlsym(RTLD_DEFAULT, "sandbox_extension_issue_file");
        cache.path = where ? [where() copy] : nil;
        if (!cache.path.length || !issue) return;
        [[NSFileManager defaultManager] createDirectoryAtPath:cache.path withIntermediateDirectories:YES attributes:nil error:nil];
        cache.token = issue("com.apple.app-sandbox.read-write", cache.path.fileSystemRepresentation, 0);
    });
    return cache;
}

// A request to compile source (type 13), with the module cache's place added to its arguments.
static std::vector<uint8_t> xcmWithModuleCache(std::vector<uint8_t> request, NSString *cache) {
    NSString *arg = [@" " stringByAppendingString:xcmQuoteArg([@"-fmodules-cache-path=" stringByAppendingString:cache])];
    const char *text = arg.UTF8String;
    request.pop_back();  // the arguments' NUL
    request.insert(request.end(), text, text + strlen(text) + 1);
    uint64_t optionBytes = 0;
    memcpy(&optionBytes, request.data() + 8, 8);
    optionBytes += strlen(text);
    memcpy(request.data() + 8, &optionBytes, 8);
    return request;
}

// One request to the service. False where this process cannot reach it (a sandbox without the lookup); a compiler
// that crashes is a failure the reply reports, since the same request would crash this process too.
// The caller holds the compile lock: one request at a time.
static bool xcmServiceRequest(uint32_t type, const std::vector<uint8_t> &request, const char *token,
                              XcmCodeGenReply reply) {
    static xpc_connection_t connection = nullptr;
    static uint64_t generation = 0;
    static bool unreachable = getenv("XNU_CPU_METAL_COMPILE_IN_PROCESS") != nullptr;
    if (unreachable) return false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!connection) {
            connection = xpc_connection_create("com.apple.MTLCompilerService", nullptr);
            if (!connection) break;
            xpc_connection_set_event_handler(connection, ^(xpc_object_t) {});
            xpc_connection_resume(connection);
            generation++;
        }
        xpc_object_t message = xpc_dictionary_create(nullptr, nullptr, 0);
        xpc_dictionary_set_uint64(message, "requestType", type);
        xpc_dictionary_set_data(message, "data", request.data(), request.size());
        xpc_dictionary_set_uint64(message, "llvmVersion", strtoul(xcmCompilerVersion(), nullptr, 10));
        // The service keeps its state per connection in a table of 64
        xpc_dictionary_set_uint64(message, "connectionId", ((uint64_t)getpid() + generation) % 64);
        xpc_dictionary_set_string(message, "client_name", getprogname() ?: "xnu-cpu-metal");
        if (token) {
            xpc_object_t tokens = xpc_array_create(nullptr, 0);
            xpc_array_set_string(tokens, XPC_ARRAY_APPEND, token);
            xpc_dictionary_set_value(message, "sandboxTokens", tokens);
        }
        xpc_object_t answer = xpc_connection_send_message_with_reply_sync(connection, message);
        if (xpc_get_type(answer) == XPC_TYPE_DICTIONARY) {
            size_t length = 0;
            const void *bytes = xpc_dictionary_get_data(answer, "reply", &length);
            reply((int32_t)xpc_dictionary_get_uint64(answer, "error"), bytes, length,
                  xpc_dictionary_get_string(answer, "errorMessage"));
            return true;
        }
        bool interrupted = xpc_equal(answer, XPC_ERROR_CONNECTION_INTERRUPTED);
        xpc_connection_cancel(connection);
        connection = nullptr;
        if (!interrupted) break;
        if (attempt) {
            reply(-1, nullptr, 0, "The Metal compiler service exited during the request");
            return true;
        }
    }
    unreachable = true;
    os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no com.apple.MTLCompilerService here, compiling in the process");
    return false;
}

// The same request to MTLCompiler loaded into this process, for one that cannot reach the service.
static bool xcmInProcessRequest(uint32_t type, std::vector<uint8_t> request, XcmCodeGenReply reply) {
    static void *service = nullptr;
    static void (*build)(void *, void *, uint32_t, const void *, size_t, XcmCodeGenReply) = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        static const char kFramework[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework";
        std::string path = std::string(kFramework) + "/MTLCompiler";
        void *lib = dlopen(path.c_str(), RTLD_NOW);
        if (!lib) {
            static const char kPrefix[] = "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/";
            for (uint32_t i = 0, n = _dyld_image_count(); i < n && !lib; i++) {
                const char *name = _dyld_get_image_name(i);
                if (!name || !strstr(name, "/Metal.framework/") || strcmp(strrchr(name, '/'), "/Metal")) continue;
                unsigned long size = 0;
                const char *strings = (const char *)getsectiondata(
                    (const struct mach_header_64 *)_dyld_get_image_header(i), "__TEXT", "__cstring", &size);
                for (unsigned long at = 0; strings && at + sizeof(kPrefix) < size;) {
                    const char *text = strings + at;
                    size_t len = strnlen(text, size - at);
                    if (!strncmp(text, kPrefix, sizeof(kPrefix) - 1) && len > sizeof(kPrefix) &&
                        !strcmp(text + len - 12, "/MTLCompiler")) {
                        path.assign(text, len);
                        lib = dlopen(path.c_str(), RTLD_NOW);
                        break;
                    }
                    at += len + 1;
                }
            }
        }
        if (!lib) {
            path = std::string(kFramework) + "/Versions/Current/MTLCompiler";
            lib = dlopen(path.c_str(), RTLD_NOW);
        }
        if (!lib) {
            unsigned long highest = 0;
            for (NSString *entry in [[NSFileManager defaultManager]
                     contentsOfDirectoryAtPath:[@(kFramework) stringByAppendingString:@"/Versions"] error:nil]) {
                unsigned long ver = strtoul(entry.UTF8String, nullptr, 10);
                if (ver > highest && [entry isEqualToString:[NSString stringWithFormat:@"%lu", ver]]) highest = ver;
            }
            if (highest) {
                path = std::string(kFramework) + "/Versions/" + std::to_string(highest) + "/MTLCompiler";
                lib = dlopen(path.c_str(), RTLD_NOW);
            }
        }
        auto create = lib ? (void *(*)(const char *))dlsym(lib, "MTLCodeGenServiceCreate") : nullptr;
        build = lib ? (void (*)(void *, void *, uint32_t, const void *, size_t, XcmCodeGenReply))
                          dlsym(lib, "MTLCodeGenServiceBuildRequest")
                    : nullptr;
        service = (create && build) ? create("xnu-cpu-metal") : nullptr;
    });
    if (!service) return false;
    // The module cache goes where this process may write
    if (type == 13 && request.size() > 16)
        request = xcmWithModuleCache(std::move(request), [NSTemporaryDirectory() stringByAppendingPathComponent:@"xcm-msl"]);
    const void *bytes = request.data();
    size_t length = request.size();
    xcmOnLargeStack(^{ build(service, nullptr, type, bytes, length, reply); });
    return true;
}

static NSData *xcmCodeGenRequest(uint32_t type, const std::vector<uint8_t> &request, NSString **failure) {
    static std::string compilerId;
    static dispatch_once_t once;
    static std::mutex lock;
    dispatch_once(&once, ^{
        // The OS build tells one macOS release's compiler (and metal_stdlib) from another's, so a cached library
        // never outlives them.
        char osBuild[64] = "";
        size_t osBuildLen = sizeof(osBuild);
        sysctlbyname("kern.osversion", osBuild, &osBuildLen, nullptr, 0);
        compilerId = std::string("MTLCompiler\n") + xcmCompilerVersion() + "\n" + osBuild;
    });

    static bool cacheEnabled = getenv("XNU_CPU_METAL_NO_MSL_CACHE") == nullptr;
    static std::mutex memCacheLock;
    static std::unordered_map<std::string, NSData *> memCache;
    static size_t memCacheBytes = 0;
    // At most 512 libraries and 64 MiB in each process (WindowServer's too); the library the caller makes from
    // the bytes keeps its own copy, so this is only for asking twice.
    auto remember = [](const std::string &key, NSData *data) {
        std::lock_guard<std::mutex> g(memCacheLock);
        if (memCache.size() >= 512 || memCacheBytes + data.length > (64u << 20)) {
            memCache.clear();
            memCacheBytes = 0;
        }
        if (memCache.emplace(key, data).second) memCacheBytes += data.length;
    };
    std::string cacheKey;
    std::string diskPath;
    if (cacheEnabled) {
        CC_SHA256_CTX ctx;
        CC_SHA256_Init(&ctx);
        static const char kVer[] = "xcm-cg-v1";
        CC_SHA256_Update(&ctx, kVer, sizeof(kVer));
        CC_SHA256_Update(&ctx, &type, sizeof(type));
        CC_SHA256_Update(&ctx, compilerId.data(), (CC_LONG)compilerId.size());
        if (!request.empty()) {
            const uint8_t *p = request.data();
            size_t rem = request.size();
            while (rem > 0) {
                CC_LONG chunk = rem > 0x40000000u ? 0x40000000u : (CC_LONG)rem;
                CC_SHA256_Update(&ctx, p, chunk);
                p += chunk;
                rem -= chunk;
            }
        }
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256_Final(digest, &ctx);
        static const char kHex[] = "0123456789abcdef";
        char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
        for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) {
            hex[i * 2] = kHex[digest[i] >> 4];
            hex[i * 2 + 1] = kHex[digest[i] & 0xf];
        }
        hex[CC_SHA256_DIGEST_LENGTH * 2] = 0;
        cacheKey.assign(hex, CC_SHA256_DIGEST_LENGTH * 2);

        {
            std::lock_guard<std::mutex> g(memCacheLock);
            auto it = memCache.find(cacheKey);
            if (it != memCache.end()) {
                if (failure) *failure = nil;
                return it->second;
            }
        }

        if (!gXcmCacheDir.empty()) {
            std::string root = gXcmCacheDir + "/msl";
            std::string bucket = root + "/" + cacheKey.substr(0, 2);
            diskPath = bucket + "/" + cacheKey + ".metallib";
            int fd = open(diskPath.c_str(), O_RDONLY);
            if (fd >= 0) {
                struct stat st = {};
                if (fstat(fd, &st) == 0 && st.st_size >= 4 && st.st_size <= (off_t)(128u << 20)) {
                    NSMutableData *loaded = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
                    uint8_t *dst = (uint8_t *)loaded.mutableBytes;
                    size_t got = 0;
                    while (got < (size_t)st.st_size) {
                        ssize_t r = read(fd, dst + got, (size_t)st.st_size - got);
                        if (r <= 0) break;
                        got += (size_t)r;
                    }
                    if (got == (size_t)st.st_size && xcmWholeMetallib(dst, got)) {
                        futimes(fd, nullptr);  // a hit renews the entry for xcmPruneCaches
                        close(fd);
                        NSData *imm = [loaded copy];
                        remember(cacheKey, imm);
                        if (failure) *failure = nil;
                        return imm;
                    }
                    close(fd);
                    unlink(diskPath.c_str());  // cut short or not a library: compile again below
                } else {
                    close(fd);
                }
            }
        }
    }

    __block NSData *metallib = nil;
    __block NSString *message = nil;
    __block bool called = false;
    {
        std::lock_guard<std::mutex> guard(lock);
        XcmCodeGenReply take = ^(int32_t status, const void *reply, size_t length, const char *why) {
            called = true;
            uint32_t hdr = 0, warn = 0;
            if (reply && length >= 16) {
                memcpy(&hdr, (const uint8_t *)reply + 8, 4);
                memcpy(&warn, (const uint8_t *)reply + 12, 4);
            }
            if (status || !reply || length < 16 || (uint64_t)hdr + warn > length) {
                message = (why && *why) ? @(why) : [NSString stringWithFormat:@"MTLCompiler failed (status %d)", status];
                return;
            }
            metallib = [NSData dataWithBytes:(const uint8_t *)reply + hdr + warn length:length - hdr - warn];
        };
        const XcmModuleCache none = {}, &modules = type == 13 && request.size() > 16 ? xcmServiceModuleCache() : none;
        bool reached = xcmServiceRequest(type, modules.path ? xcmWithModuleCache(request, modules.path) : request,
                                         modules.token, take);
        // A module cache the service cannot write fails the compile: without one it is slow, and works
        if (reached && modules.path && !metallib &&
            ([message containsString:@".pcm"] || [message containsString:@"build module"])) {
            message = nil;
            reached = xcmServiceRequest(type, request, nullptr, take);
        }
        if (!reached && !xcmInProcessRequest(type, request, take)) {
            if (failure) *failure = @"MTLCompiler.framework not available";
            return nil;
        }
    }
    if (!called) message = @"MTLCompiler did not respond";
    if (failure) *failure = message;
    if (metallib && metallib.length >= 4 && cacheEnabled && !cacheKey.empty()) {
        remember(cacheKey, metallib);
        if (!diskPath.empty() && xcmWholeMetallib(metallib.bytes, metallib.length)) {
            std::string root = gXcmCacheDir + "/msl";
            std::string bucket = root + "/" + cacheKey.substr(0, 2);
            mkdir(root.c_str(), 0700);
            mkdir(bucket.c_str(), 0700);
            uint64_t tid = 0;
            pthread_threadid_np(nullptr, &tid);
            std::string tmp = diskPath + ".tmp." + std::to_string(getpid()) + "." + std::to_string(tid);
            int fd = open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
            if (fd >= 0) {
                const uint8_t *src = (const uint8_t *)metallib.bytes;
                size_t rem = metallib.length;
                bool ok = true;
                while (rem > 0) {
                    ssize_t w = write(fd, src, rem);
                    if (w <= 0) { ok = false; break; }
                    src += w;
                    rem -= (size_t)w;
                }
                if (ok && fsync(fd)) ok = false;  // the bytes on disk before the name, or a crash keeps a cut file
                close(fd);
                if (ok) {
                    if (rename(tmp.c_str(), diskPath.c_str()) != 0) unlink(tmp.c_str());
                    xcmPruneCaches();
                } else {
                    unlink(tmp.c_str());
                }
            }
        }
    }
    return metallib;
}

/* ======================== Base Object ======================== */

@class XcmCommandBuffer;
@interface XcmObject : NSObject {
@public
    __weak XcmCommandBuffer *_lastUse;   // a buffer or texture: the last one committed that uses it
}
@property (nonatomic, copy) NSString *label;
@end
@implementation XcmObject
- (uint64_t)globalTraceObjectID { return 0; }
@end

/* ======================== Buffer ======================== */

static std::atomic<uint64_t> gNoCopyAliased{0};
static std::atomic<uint64_t> gNoCopyFallbackNoDeallocator{0};
static std::atomic<uint64_t> gNoCopyFallbackUnaligned{0};
static std::atomic<uint64_t> gNoCopyFallbackReadOnly{0};
static std::atomic<uint64_t> gNoCopyFallbackShared{0};
static std::atomic<uint64_t> gNoCopyFallbackRemapErr{0};
static std::atomic<uint64_t> gNoCopyCommitSyncCopies{0};
static std::atomic<uint64_t> gNoCopyCommitSyncBytes{0};
static std::atomic<uint64_t> gNoCopyMaxAliasedLen{0};
static std::atomic<uint64_t> gNoCopyMaxNoDeallocLen{0};
static std::atomic<uint64_t> gNoCopyLastLogNs{0};

static void xcmAtomicMax(std::atomic<uint64_t> &slot, uint64_t val) {
    uint64_t cur = slot.load(std::memory_order_relaxed);
    while (val > cur && !slot.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {}
}

static void xcmMaybeLogNoCopyStats(void) {
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    uint64_t prev = gNoCopyLastLogNs.load(std::memory_order_relaxed);
    if (prev != 0 && now - prev < 15ULL * 1000000000ULL) return;
    if (!gNoCopyLastLogNs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;
    os_log_info(OS_LOG_DEFAULT,
                "XnuCpuMetal: NoCopy stats aliased=%llu(max=%llu) noDealloc=%llu(max=%llu) ro=%llu shared=%llu unal=%llu remapErr=%llu commitSyncCopies=%llu commitSyncBytes=%llu",
                (unsigned long long)gNoCopyAliased.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyMaxAliasedLen.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackNoDeallocator.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyMaxNoDeallocLen.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackReadOnly.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackShared.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackUnaligned.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyFallbackRemapErr.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyCommitSyncCopies.load(std::memory_order_relaxed),
                (unsigned long long)gNoCopyCommitSyncBytes.load(std::memory_order_relaxed));
}

static BOOL xcmRangeIsFullyWritable(void *ptr, size_t len) {
    if (!ptr || len == 0) return NO;
    mach_vm_address_t cur = (mach_vm_address_t)ptr;
    mach_vm_address_t end = cur + (mach_vm_size_t)len;
    if (end < cur) return NO;
    while (cur < end) {
        mach_vm_address_t regAddr = cur;
        mach_vm_size_t regSize = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(mach_task_self(), &regAddr, &regSize,
                                          VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &count, &obj);
        if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        if (kr != KERN_SUCCESS || regSize == 0 || regAddr > cur) return NO;
        if ((info.protection & VM_PROT_WRITE) == 0) return NO;
        mach_vm_address_t next = regAddr + regSize;
        if (next <= cur) return NO;
        cur = next;
    }
    return YES;
}

// The first VM region that ends after `addr`, looked up through submaps; NO if there is none.
static BOOL xcmNextRegion(mach_vm_address_t addr, mach_vm_address_t *start, mach_vm_address_t *end,
                          vm_region_submap_info_data_64_t *info) {
    mach_vm_address_t at = addr;
    mach_vm_size_t size = 0;
    natural_t depth = 1024;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    if (mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)info, &count) != KERN_SUCCESS ||
        size == 0) return NO;
    *start = at;
    *end = at + size;
    return YES;
}

// Whether only this mapping refers to the region's VM object. An alias made inside a malloc arena splits the arena's
// region, and each piece counts as a reference; those pieces are one mapping, with the same address for the object's
// offset 0. Another mapping of the object, here or in another process, is a reference more than they are.
static BOOL xcmRegionIsPrivate(mach_vm_address_t start, const vm_region_submap_info_data_64_t &info) {
    if (info.external_pager) return NO;
    if (info.share_mode == SM_EMPTY) return info.object_id == 0;   // untouched; with an object, a device's pages
    if (info.share_mode == SM_PRIVATE || info.share_mode == SM_COW) return YES;
    if (info.ref_count < 2 || info.offset > start) return NO;
    mach_vm_address_t origin = start - info.offset, cur = origin;
    unsigned pieces = 0;
    for (unsigned seen = 0; seen < 4096 && pieces < info.ref_count; seen++) {
        mach_vm_address_t at = 0, end = 0;
        vm_region_submap_info_data_64_t piece = {};
        if (!xcmNextRegion(cur, &at, &end, &piece) || (at > start && at - origin > (1ull << 30))) break;
        if (piece.object_id == info.object_id && at - piece.offset == origin) pieces++;
        cur = end;
    }
    return pieces == info.ref_count;
}

/* No-copy aliases. The GPU buffer's pages take the place of the app's at the same address, and stay there for as long
 * as the app keeps the memory: nothing tells when an app without a deallocator unmaps it (CoreAnimation does so while
 * the buffer is being released on another thread), and to put other pages there then would hit a hole, which is
 * EXC_GUARD in WindowServer, or somebody else's new mapping. So a release changes nothing in the app's memory. The GPU
 * buffer goes once no part of the range maps it any more, which can't change back. Until then it is the app's memory,
 * and a new no-copy buffer inside the range uses it as it is. */
struct XcmAlias {
    Xm2vBuffer *handle;
    mach_vm_address_t start, end;
    // The GPU buffer's pages: VM object, and offset in it less the address. The object alone doesn't tell, as buffers
    // are parts of a larger allocation.
    std::vector<std::pair<uint32_t, uint64_t>> pages;
    unsigned buffers;                // the XcmBuffers over it
    bool owns(mach_vm_address_t at, const vm_region_submap_info_data_64_t &info) const {
        return std::find(pages.begin(), pages.end(), std::make_pair((uint32_t)info.object_id, (uint64_t)info.offset - at)) != pages.end();
    }
};
static std::mutex gAliasLock;
static std::vector<std::shared_ptr<XcmAlias>> &xcmAliases() {
    static auto *all = new std::vector<std::shared_ptr<XcmAlias>>;   // never destroyed: buffers may outlive the exit handlers
    return *all;
}

// Whether [start, end) maps the alias's pages: 0 nowhere, 1 in part, 2 everywhere.
static int xcmAliasMapped(const XcmAlias &alias, mach_vm_address_t start, mach_vm_address_t end) {
    bool some = false, every = true;
    for (mach_vm_address_t cur = start; cur < end;) {
        mach_vm_address_t at = 0, stop = 0;
        vm_region_submap_info_data_64_t info = {};
        if (!xcmNextRegion(cur, &at, &stop, &info) || at >= end) { every = false; break; }
        if (at > cur) every = false;
        if (alias.owns(at, info)) some = true; else every = false;
        cur = stop;
    }
    return !some ? 0 : every ? 2 : 1;
}

// Release the GPU buffers that no XcmBuffer uses and the app has unmapped.
static void xcmSweepAliases(bool now) {
    static uint64_t last = 0;
    std::vector<std::shared_ptr<XcmAlias>> gone;
    {
        std::lock_guard<std::mutex> lk(gAliasLock);
        uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (!now && t - last < 100000000ull) return;
        last = t;
        auto &all = xcmAliases();
        for (size_t i = 0; i < all.size();) {
            if (all[i]->buffers == 0 && xcmAliasMapped(*all[i], all[i]->start, all[i]->end) == 0) {
                gone.push_back(all[i]);
                all[i] = all.back();
                all.pop_back();
            } else i++;
        }
    }
    for (auto &alias : gone) xm2v_buffer_release(alias->handle);
}
static void xcmSweepAliasesLater(void) {
    static std::atomic<bool> planned{false};
    if (planned.exchange(true)) return;
    dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), q, ^{ planned = false; xcmSweepAliases(true); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), q, ^{ xcmSweepAliases(true); });
}

// Whether other pages may take the place of [ptr, ptr + len): only this mapping sees memory that is private and
// anonymous. A file's pages, or memory shared with another process or mapping (shm, an IOSurface, CoreAnimation's
// shared segments), would lose its other side. An alias that no buffer uses any more is plain memory of the app's.
static BOOL xcmRangeIsPrivate(void *ptr, size_t len) {
    mach_vm_address_t cur = (mach_vm_address_t)ptr, stop = cur + len;
    std::lock_guard<std::mutex> lk(gAliasLock);
    while (cur < stop) {
        mach_vm_address_t start = 0, end = 0;
        vm_region_submap_info_data_64_t info = {};
        if (!xcmNextRegion(cur, &start, &end, &info) || start > cur) return NO;
        if (!xcmRegionIsPrivate(start, info)) {
            bool unused = false;
            for (auto &alias : xcmAliases())
                if (alias->buffers == 0 && start < alias->end && end > alias->start && alias->owns(start, info)) { unused = true; break; }
            if (!unused) {
                static std::atomic<unsigned> logged{0};
                if (logged.fetch_add(1) < 5)
                    os_log_info(OS_LOG_DEFAULT, "XnuCpuMetal: NoCopy alias skipped (shared memory, ptr=%p len=%lu: region 0x%llx+0x%llx offset=0x%llx mode=%d refs=%u pager=%d object=%x)",
                                ptr, (unsigned long)len, start, end - start, (unsigned long long)info.offset, info.share_mode, info.ref_count, info.external_pager, info.object_id);
                return NO;
            }
        }
        cur = end;
    }
    return YES;
}

// The alias whose pages [ptr, ptr + len) already is, with one more buffer counted; null if there is none.
static std::shared_ptr<XcmAlias> xcmAliasOver(void *ptr, size_t len) {
    mach_vm_address_t start = (mach_vm_address_t)ptr, end = start + len;
    std::lock_guard<std::mutex> lk(gAliasLock);
    for (auto &alias : xcmAliases())
        if (start >= alias->start && end <= alias->end && xcmAliasMapped(*alias, start, end) == 2) {
            alias->buffers++;
            return alias;
        }
    return nullptr;
}

// Record that [ptr, ptr + len) maps `handle`'s pages from now on; the record owns the handle.
static std::shared_ptr<XcmAlias> xcmAddAlias(void *ptr, size_t len, Xm2vBuffer *handle) {
    auto alias = std::make_shared<XcmAlias>();
    alias->handle = handle;
    alias->start = (mach_vm_address_t)ptr;
    alias->end = alias->start + len;
    alias->buffers = 1;
    for (mach_vm_address_t cur = alias->start; cur < alias->end;) {
        mach_vm_address_t at = 0, stop = 0;
        vm_region_submap_info_data_64_t info = {};
        if (!xcmNextRegion(cur, &at, &stop, &info)) break;
        if (!alias->owns(at, info)) alias->pages.emplace_back((uint32_t)info.object_id, (uint64_t)info.offset - at);
        cur = stop;
    }
    std::lock_guard<std::mutex> lk(gAliasLock);
    xcmAliases().push_back(alias);
    return alias;
}

@class XcmHeap;
@class XcmCommandBuffer;
@interface XcmBuffer : XcmObject {
@public
    Xm2vBuffer *_handle;
    id _device;
    MTLResourceOptions _options;
    uint64_t _length;
    MTLPurgeableState _purgeable;
    void (^_fallbackDeallocator)(void *, NSUInteger);
    void *_fallbackPtr;
    NSUInteger _fallbackLen;
    BOOL _fallbackAliased;
    BOOL _fallbackReadOnly;
    std::shared_ptr<XcmAlias> _alias;         // owns _handle while _fallbackAliased
    std::vector<uint8_t> _fallbackShadow;     // the bytes the GPU got at the last commit that may write them
    XcmBuffer *_heapBacking;
    __weak XcmHeap *_heap;
    NSUInteger _heapOffset;                   // where it starts in _handle: a heap's buffer or an alias
    __weak XcmCommandBuffer *_pendingFallbackCB;
}
- (instancetype)initWithHandle:(Xm2vBuffer *)h device:(id)dev options:(MTLResourceOptions)opts;
- (instancetype)initWithHeap:(XcmHeap *)heap backing:(XcmBuffer *)backing offset:(NSUInteger)offset length:(NSUInteger)length options:(MTLResourceOptions)opts;
- (BOOL)mirrorsHostMemory;
- (void)syncFromFallbackHostMemory;
- (void)syncToFallbackHostMemory;
- (void)takeFallbackShadow;
@end

@implementation XcmBuffer
- (instancetype)initWithHandle:(Xm2vBuffer *)h device:(id)dev options:(MTLResourceOptions)opts {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _options = opts;
        _length = xm2v_buffer_length(h);
        _purgeable = MTLPurgeableStateNonVolatile;
    }
    return self;
}
- (instancetype)initWithHeap:(XcmHeap *)heap backing:(XcmBuffer *)backing offset:(NSUInteger)offset length:(NSUInteger)length options:(MTLResourceOptions)opts {
    if ((self = [super init])) {
        _heap = heap;
        _heapBacking = backing;
        _heapOffset = offset;
        _handle = backing->_handle;
        _device = backing->_device;
        _options = opts;
        _length = length;
        _purgeable = MTLPurgeableStateNonVolatile;
    }
    return self;
}
- (void)dealloc {
    if (_heapBacking) {
        // Backing owns _handle; release our strong ref to it automatically under ARC.
        _handle = nullptr;
        return;
    }
    if (_alias) {
        std::lock_guard<std::mutex> lk(gAliasLock);
        _alias->buffers--;
        _handle = nullptr;
    }
    if (_handle) { xm2v_buffer_release(_handle); _handle = nullptr; }
    if (_fallbackDeallocator) {
        void (^d)(void *, NSUInteger) = _fallbackDeallocator;
        _fallbackDeallocator = nil;
        d(_fallbackPtr, (NSUInteger)_length);
    }
    if (_alias) {
        xcmSweepAliases(_alias->end - _alias->start >= (16u << 20));
        xcmSweepAliasesLater();
    }
}
// Memory that is not aliased is copied: to the GPU's buffer at each commit, and back when a command buffer that may
// have written it completes. True physical-page aliases and read-only memory need neither.
- (BOOL)mirrorsHostMemory {
    return _fallbackPtr && _fallbackLen && _handle && !_fallbackAliased && !_fallbackReadOnly;
}
- (void)syncFromFallbackHostMemory {
    if (![self mirrorsHostMemory]) return;
    @synchronized(self) { if (_pendingFallbackCB) return; }   // the GPU is writing: the next commit takes the app's bytes
    void *dst = xm2v_buffer_contents(_handle);
    if (dst && dst != _fallbackPtr) {
        memcpy(dst, _fallbackPtr, _fallbackLen);
        gNoCopyCommitSyncCopies.fetch_add(1, std::memory_order_relaxed);
        gNoCopyCommitSyncBytes.fetch_add((uint64_t)_fallbackLen, std::memory_order_relaxed);
        xcmMaybeLogNoCopyStats();
        if (self.storageMode == MTLStorageModeManaged) {
            xm2v_buffer_did_modify_range(_handle, 0, _fallbackLen);
        }
    }
}
- (void)takeFallbackShadow {
    if (![self mirrorsHostMemory]) return;
    const uint8_t *gpu = (const uint8_t *)xm2v_buffer_contents(_handle);
    if (gpu) _fallbackShadow.assign(gpu, gpu + _fallbackLen);
}
// Only the bytes the GPU changed go back: the app may have written others while the GPU worked, and a buffer the GPU
// only read must not touch the app's memory at all.
- (void)syncToFallbackHostMemory {
    if (![self mirrorsHostMemory] || _fallbackShadow.size() != _fallbackLen) return;
    const uint8_t *src = (const uint8_t *)xm2v_buffer_contents(_handle), *was = _fallbackShadow.data();
    uint8_t *dst = (uint8_t *)_fallbackPtr;
    BOOL writable = NO;
    for (size_t at = 0; src && src != dst && at < _fallbackLen; at += 256) {
        size_t n = MIN((size_t)256, (size_t)_fallbackLen - at);
        if (memcmp(src + at, was + at, n) == 0) continue;
        if (!writable && !(writable = xcmRangeIsFullyWritable(_fallbackPtr, _fallbackLen))) break;
        for (size_t k = at; k < at + n; k++)
            if (src[k] != was[k]) dst[k] = src[k];
    }
    std::vector<uint8_t>().swap(_fallbackShadow);
}
- (id<MTLDevice>)device { return _device; }
- (void *)contents {
    if (_fallbackPtr) return _fallbackPtr;   // the app's own memory, copied or not
    if (!_handle) return nullptr;
    void *base = xm2v_buffer_contents(_handle);
    return base ? (uint8_t *)base + _heapOffset : nullptr;
}
- (NSUInteger)length { return (NSUInteger)_length; }
- (uint64_t)gpuAddress { return _handle ? xm2v_buffer_gpu_address(_handle) + _heapOffset : 0; }
- (id<MTLHeap>)heap { return (id<MTLHeap>)_heap; }
- (NSUInteger)heapOffset { return _alias ? 0 : _heapOffset; }
- (void)didModifyRange:(NSRange)range {
    [self syncFromFallbackHostMemory];
    if (_handle) xm2v_buffer_did_modify_range(_handle, _heapOffset + range.location, range.length);
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (NSUInteger)allocatedSize { return (NSUInteger)_length; }
- (MTLBufferSparseTier)sparseBufferTier { return MTLBufferSparseTierNone; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
@end

/* ======================== Texture (with IOSurface bidirectional sync) ======================== */

@interface XcmTexture : XcmObject {
@public
    Xm2vTexture *_handle;
    id _device;
    MTLTextureType _textureType;
    MTLPixelFormat _pixelFormat;
    NSUInteger _width, _height, _depth, _mipLevels, _sampleCount, _arrayLength;
    MTLTextureUsage _usage;
    MTLTextureSwizzleChannels _swizzle;
    MTLResourceOptions _options;
    MTLPurgeableState _purgeable;
    IOSurfaceRef _iosurface;
    NSUInteger _iosurfacePlane;
    uint32_t _iosurfaceSeed;
    BOOL _iosurfaceSyncedIn;
    BOOL _iosurfaceInPlace;   // the GPU works on the surface's own pages: nothing to copy either way
    BOOL _iosurfaceIsYCbCrBacking;
    BOOL _displayFenced;
    BOOL _isDrawable;
    uint64_t _displayFenceChecked;
    XcmBuffer *_buffer;
    NSUInteger _bufferOffset;
    NSUInteger _bufferBytesPerRow;
    XcmHeap *_sparseHeap;     // the sparse heap whose tiles it maps, nil for any other texture
    XcmTexture *_parent;      // of a view: the texture it was made from, itself perhaps a view
    NSUInteger _parentLevel, _parentSlice;   // the view's first level and slice, counted in _parent
}
- (instancetype)initWithHandle:(Xm2vTexture *)h device:(id)dev descriptor:(MTLTextureDescriptor *)desc;
- (void)syncFromIOSurfaceIfNeeded;
- (void)syncToIOSurface;
- (BOOL)displayFenced;
- (void)displayWritePending;
- (void)displayWriteDone;
@end

// MTLTextureSwizzleChannels as xnu_m2v.h takes it: a byte each, red lowest
static uint32_t xcmSwizzleWord(MTLTextureSwizzleChannels c) {
    return (uint32_t)c.red | (uint32_t)c.green << 8 | (uint32_t)c.blue << 16 | (uint32_t)c.alpha << 24;
}

@implementation XcmTexture
- (instancetype)initWithHandle:(Xm2vTexture *)h device:(id)dev descriptor:(MTLTextureDescriptor *)desc {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _textureType = desc.textureType;
        _pixelFormat = desc.pixelFormat;
        _width = desc.width;
        _height = desc.height;
        _depth = desc.depth;
        _mipLevels = desc.mipmapLevelCount;
        _sampleCount = desc.sampleCount;
        _arrayLength = desc.arrayLength;
        // MTLTextureUsageUnknown allows every use, so say so: CAMetalLayer asks for it when framebufferOnly is NO, and
        // Core Image refuses to render into a texture whose usage lacks ShaderWrite (Photo Booth's preview stayed black).
        _usage = desc.usage != MTLTextureUsageUnknown ? desc.usage
               : MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
        _swizzle = desc.swizzle;
        _options = desc.resourceOptions;
        _purgeable = MTLPurgeableStateNonVolatile;
        // CAMetalLayer marks its drawables' descriptors (a private property). Core Image renders into a texture that says
        // it is a drawable upside down relative to any other texture (Photo Booth's preview showed upside down without it).
        static SEL drawableSel = sel_registerName("isDrawable");
        _isDrawable = [desc respondsToSelector:drawableSel] && ((BOOL (*)(id, SEL))objc_msgSend)(desc, drawableSel);
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_texture_release(_handle); _handle = nullptr; }
    if (_iosurface) { CFRelease(_iosurface); _iosurface = nullptr; }
}
static std::mutex gIOSurfaceWriterLock;
static std::unordered_map<uint32_t, __weak id> gIOSurfaceLastWriter;
static std::unordered_map<uint32_t, __weak id> gIOSurfaceLastWrittenTexture;
// A surface's writers before its last one that may not have written their pixels back yet: a frame that is not waited
// for (-waitUntilScheduled) is still in flight when the next writer of its surface registers.
static std::unordered_map<uint32_t, std::vector<__weak id>> gIOSurfaceEarlierWriters;
// One copy between a surface's memory and a texture at a time (-syncToIOSurface, -syncFromIOSurfaceIfNeeded).
static std::mutex gIOSurfaceCopyLock;

static void xcmRecordIOSurfaceWriter(IOSurfaceRef surf, id cmdBuf, id texture) {
    if (!surf || !cmdBuf) return;
    uint32_t sid = IOSurfaceGetID(surf);
    if (!sid) return;
    std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
    if (gIOSurfaceLastWriter.size() > 256) {
        for (auto it = gIOSurfaceLastWriter.begin(); it != gIOSurfaceLastWriter.end(); ) {
            id w = it->second;
            if (!w) it = gIOSurfaceLastWriter.erase(it);
            else ++it;
        }
        for (auto it = gIOSurfaceLastWrittenTexture.begin(); it != gIOSurfaceLastWrittenTexture.end(); ) {
            id t = it->second;
            if (!t) it = gIOSurfaceLastWrittenTexture.erase(it);
            else ++it;
        }
    }
    id previous = gIOSurfaceLastWriter[sid];
    if (previous && previous != cmdBuf) {
        auto &earlier = gIOSurfaceEarlierWriters[sid];
        for (auto it = earlier.begin(); it != earlier.end(); ) {
            id w = *it;
            if (!w) it = earlier.erase(it);
            else ++it;
        }
        if (earlier.size() >= 4) earlier.erase(earlier.begin());
        earlier.push_back(previous);
    }
    gIOSurfaceLastWriter[sid] = cmdBuf;
    gIOSurfaceLastWrittenTexture[sid] = texture;
}

// The command buffer that last drew into `surf` through `texture`, nil when the surface's last writer drew through another
// texture (or none did).
static id xcmIOSurfaceWriterThrough(IOSurfaceRef surf, id texture) {
    uint32_t sid = surf ? IOSurfaceGetID(surf) : 0;
    if (!sid) return nil;
    std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
    auto t = gIOSurfaceLastWrittenTexture.find(sid);
    if (t == gIOSurfaceLastWrittenTexture.end()) return nil;
    id last = t->second;
    if (last != texture) return nil;
    auto w = gIOSurfaceLastWriter.find(sid);
    return w == gIOSurfaceLastWriter.end() ? nil : (id)w->second;
}

static BOOL xcmCommandBufferFlushedIOSurfaces(id cmdBuf);
static void xcmFinishCommandBuffer(id cmdBuf);

static void xcmFlushIOSurfaceWriter(IOSurfaceRef surf) {
    if (!surf) return;
    uint32_t sid = IOSurfaceGetID(surf);
    if (!sid) return;
    NSMutableArray *writers = [NSMutableArray array];   // the earlier ones first
    {
        std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
        auto e = gIOSurfaceEarlierWriters.find(sid);
        if (e != gIOSurfaceEarlierWriters.end()) {
            for (auto &weak : e->second) {
                id w = weak;
                if (w) [writers addObject:w];
            }
        }
        auto it = gIOSurfaceLastWriter.find(sid);
        if (it != gIOSurfaceLastWriter.end()) {
            id w = it->second;
            if (w) [writers addObject:w];
        }
    }
    // Not for their completion handlers: this is called while the app encodes, and it may hold a lock that they take
    for (id writer in writers) xcmFinishCommandBuffer(writer);
    if (writers.count > 1) {
        std::lock_guard<std::mutex> lk(gIOSurfaceWriterLock);
        auto e = gIOSurfaceEarlierWriters.find(sid);
        if (e != gIOSurfaceEarlierWriters.end()) {
            auto &earlier = e->second;
            for (auto it = earlier.begin(); it != earlier.end(); ) {
                id w = *it;
                if (!w || xcmCommandBufferFlushedIOSurfaces(w)) it = earlier.erase(it);
                else ++it;
            }
            if (earlier.empty()) gIOSurfaceEarlierWriters.erase(e);
        }
    }
}

static NSUInteger xcmPixelFormatBpp(MTLPixelFormat fmt) {
    switch (fmt) {
        case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Snorm:
        case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: case MTLPixelFormatStencil8:
        case MTLPixelFormatR8Unorm_sRGB:
            return 1;
        case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint:
        case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm:
        case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
        case MTLPixelFormatDepth16Unorm: case MTLPixelFormatRG8Unorm_sRGB:
        case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm:
        case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatGBGR422: case MTLPixelFormatBGRG422:
            return 2;
        case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm: case MTLPixelFormatRGBA16Uint:
        case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float:
        case MTLPixelFormatDepth32Float_Stencil8:
        case MTLPixelFormatBGRA10_XR: case MTLPixelFormatBGRA10_XR_sRGB:
            return 8;
        case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float:
            return 16;
        default:
            return 4;
    }
}

// Resolve linear base pointer and bytes-per-row for an IOSurface plane (while locked),
// treating '&'-prefixed lossless-compressed formats (&BGA, &b3a, &RhA, &R10, etc.) as linear
// uncompressed rows and computing 64-byte aligned planes for 2-plane b3a8/&b3a when bpr==0.
static bool xcmIOSurfacePlaneLayout(IOSurfaceRef surf, NSUInteger plane, NSUInteger width, NSUInteger height,
                                    MTLPixelFormat fmt, void **outBase, size_t *outBpr) {
    if (!surf || !width || !height) return false;
    void *rootBase = IOSurfaceGetBaseAddress(surf);
    size_t allocSz = IOSurfaceGetAllocSize(surf);
    size_t planeCount = IOSurfaceGetPlaneCount(surf);
    bool usePlane = (planeCount > 0 && plane < planeCount);
    void *base = usePlane ? IOSurfaceGetBaseAddressOfPlane(surf, plane) : rootBase;
    size_t bpr = usePlane ? IOSurfaceGetBytesPerRowOfPlane(surf, plane) : IOSurfaceGetBytesPerRow(surf);

    if (bpr == 0) {
        uint32_t pf = IOSurfaceGetPixelFormat(surf);
        // 2-plane RGB10A8_2P_XR10 ('b3a8' or compressed '&b3a') reporting 0 plane row bytes.
        if ((pf == 0x62336138u || pf == 0x26623361u) && plane < 2 && rootBase) {
            size_t sw = IOSurfaceGetWidth(surf), sh = IOSurfaceGetHeight(surf);
            size_t row0 = (sw * 4 + 63) & ~(size_t)63;
            size_t row1 = (sw + 63) & ~(size_t)63;
            if (sw && sh && row0 * sh + row1 * sh <= allocSz) {
                base = (uint8_t *)rootBase + (plane == 0 ? 0 : row0 * sh);
                bpr = (plane == 0) ? row0 : row1;
            }
        }
        if (bpr == 0) {
            if (!base) base = rootBase;
            bpr = IOSurfaceGetBytesPerRow(surf);
        }
        if (bpr == 0) {
            bpr = ((size_t)width * xcmPixelFormatBpp(fmt) + 63) & ~(size_t)63;
        }
    }
    if (!base || bpr == 0) return false;
    if (rootBase && allocSz > 0) {
        uintptr_t r = (uintptr_t)rootBase, b = (uintptr_t)base;
        if (b < r || (b - r) + bpr * (size_t)height > allocSz) {
            // Clamp to unaligned width*bpp if padded bpr slightly exceeds allocSz on last row.
            size_t minBpr = (size_t)width * xcmPixelFormatBpp(fmt);
            if (b < r || (b - r) + minBpr * (size_t)height > allocSz) return false;
        }
    }
    *outBase = base;
    *outBpr = bpr;
    return true;
}

- (void)syncFromIOSurfaceIfNeeded {
    if (!_iosurface || !_handle || _iosurfaceInPlace) return;
    // The surface's last writer drew through this texture and has not written the pixels back yet: the texture is ahead of
    // the surface, there is nothing to take from it and no reason to wait for the GPU.
    id writer = xcmIOSurfaceWriterThrough(_iosurface, self);
    if (writer && !xcmCommandBufferFlushedIOSurfaces(writer)) return;
    xcmFlushIOSurfaceWriter(_iosurface);
    @synchronized(self) {
        if (!_iosurface || !_handle) return;
        uint32_t seed = IOSurfaceGetSeed(_iosurface);
        if (_iosurfaceSyncedIn && seed == _iosurfaceSeed) return;
        if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            if (_iosurfaceIsYCbCrBacking && _buffer && _buffer->_handle) {
                void *src = IOSurfaceGetBaseAddress(_iosurface);
                size_t allocSz = IOSurfaceGetAllocSize(_iosurface);
                void *dst = xm2v_buffer_contents(_buffer->_handle);
                size_t copySz = allocSz < (size_t)_buffer->_length ? allocSz : (size_t)_buffer->_length;
                if (src && dst && copySz > 0) memcpy(dst, src, copySz);
            } else {
                void *base = nullptr;
                size_t bpr = 0;
                if (xcmIOSurfacePlaneLayout(_iosurface, _iosurfacePlane, _width, _height, _pixelFormat, &base, &bpr)) {
                    std::lock_guard<std::mutex> copy(gIOSurfaceCopyLock);
                    xm2v_texture_replace_region(_handle, 0, 0, 0, _width, _height, 1, 0, 0, base, bpr, 0);
                }
            }
            IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
            _iosurfaceSeed = seed;
            _iosurfaceSyncedIn = YES;
        }
    }
}
- (void)syncToIOSurface {
    @synchronized(self) {
        if (!_iosurface || !_handle) return;
        if (_iosurfaceInPlace) {
            // The pixels are already in the surface's pages, but nothing told IOSurface they changed: a write lock bumps
            // the seed, as a GPU's write does on real hardware. Readers in other processes copy a surface only when its
            // seed moved (our own copy textures, for one), and without this FaceTime's camera preview kept
            // showing, surface by surface, the first frame each one ever held.
            if (IOSurfaceLock(_iosurface, 0, nullptr) == kIOReturnSuccess) {
                IOSurfaceUnlock(_iosurface, 0, nullptr);
                _iosurfaceSeed = IOSurfaceGetSeed(_iosurface);
            }
            return;
        }
        if (IOSurfaceLock(_iosurface, 0, nullptr) == kIOReturnSuccess) {
            void *base = nullptr;
            size_t bpr = 0;
            if (xcmIOSurfacePlaneLayout(_iosurface, _iosurfacePlane, _width, _height, _pixelFormat, &base, &bpr)) {
                bool ok;
                {
                    std::lock_guard<std::mutex> copy(gIOSurfaceCopyLock);
                    ok = xm2v_texture_get_bytes(_handle, base, bpr, 0, 0, 0, 0, _width, _height, 1, 0, 0);
                }
                if (!ok) {
                    static int sSyncFailLogs = 0;
                    if (sSyncFailLogs < 10) {
                        sSyncFailLogs++;
                        os_log_error(OS_LOG_DEFAULT,
                                     "XnuCpuMetal: syncToIOSurface failed (sid=0x%x surfFmt=0x%x fmt=%lu %lux%lu bpr=%zu): %{public}s",
                                     IOSurfaceGetID(_iosurface), IOSurfaceGetPixelFormat(_iosurface),
                                     (unsigned long)_pixelFormat, (unsigned long)_width, (unsigned long)_height,
                                     bpr, xm2v_last_error() ?: "?");
                    }
                }
                if (xcmTraceOn() || !ok) {
                    const uint8_t *p = (const uint8_t *)base;
                    size_t nz = 0;
                    for (size_t i = 0; i < bpr * _height; i++) if (p[i]) nz++;
                    fprintf(stderr, "XCM syncToIOSurface(%p surf=%p fmt=%lu %lux%lu bpr=%zu) ok=%d nz=%zu/%zu err=%s\n",
                            (__bridge void *)self, _iosurface, (unsigned long)_pixelFormat,
                            (unsigned long)_width, (unsigned long)_height, bpr, ok, nz, bpr * _height,
                            ok ? "ok" : xm2v_last_error());
                }
            }
            IOSurfaceUnlock(_iosurface, 0, nullptr);
            _iosurfaceSeed = IOSurfaceGetSeed(_iosurface);
            _iosurfaceSyncedIn = YES;
        }
    }
}
// XnuDisplay shows a framebuffer it is swapped only once the frame's pixels are in the surface, and says so on the
// surfaces it has been swapped ("XnuDisplayFence"): the frame that draws one need not be waited for. It is told through
// "XnuDisplayPending", true from the frame's commit until its pixels are written back.
- (BOOL)displayFenced {
    if (!_iosurface) return NO;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    // To compare: while the file /var/tmp/xnu-cpu-metal-wait-frames exists, every frame is waited for as before.
    static std::atomic<uint64_t> sFileChecked{0};
    static std::atomic<bool> sWaitFrames{false};
    if (now - sFileChecked.load(std::memory_order_relaxed) > 250000000ull) {
        sFileChecked.store(now, std::memory_order_relaxed);
        sWaitFrames.store(access("/var/tmp/xnu-cpu-metal-wait-frames", F_OK) == 0, std::memory_order_relaxed);
    }
    if (sWaitFrames.load(std::memory_order_relaxed)) return NO;
    if (_displayFenced) return YES;
    if (_displayFenceChecked && now - _displayFenceChecked < 250000000ull) return NO;
    _displayFenceChecked = now;
    CFTypeRef value = IOSurfaceCopyValue(_iosurface, CFSTR("XnuDisplayFence"));
    if (value) {
        _displayFenced = (value == kCFBooleanTrue);
        CFRelease(value);
    }
    return _displayFenced;
}
// The count is the surface's, not this object's: two textures of one surface can each have a frame in flight, and the
// surface is pending until the last of them is written back.
static std::mutex gDisplayPendingLock;
static std::unordered_map<uint32_t, int> gDisplayPending;   // by surface id; absent: none
- (void)displayWritePending {
    if (!_iosurface) return;
    std::lock_guard<std::mutex> lk(gDisplayPendingLock);
    if (gDisplayPending[IOSurfaceGetID(_iosurface)]++ == 0) IOSurfaceSetValue(_iosurface, CFSTR("XnuDisplayPending"), kCFBooleanTrue);
}
- (void)displayWriteDone {
    if (!_iosurface) return;
    std::lock_guard<std::mutex> lk(gDisplayPendingLock);
    auto it = gDisplayPending.find(IOSurfaceGetID(_iosurface));
    if (it == gDisplayPending.end()) return;
    if (--it->second > 0) return;
    gDisplayPending.erase(it);
    IOSurfaceSetValue(_iosurface, CFSTR("XnuDisplayPending"), kCFBooleanFalse);
}
- (id<MTLDevice>)device { return _device; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLPixelFormat)pixelFormat { return _pixelFormat; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _mipLevels; }
- (NSUInteger)sampleCount { return _sampleCount; }
- (NSUInteger)arrayLength { return _arrayLength; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift); }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (BOOL)isDrawable { return _isDrawable; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)allocatedSize {
    if (_parent) return [_parent allocatedSize];   // a view has no memory of its own
    NSUInteger bpp = xcmPixelFormatBpp(_pixelFormat);
    NSUInteger sz = MAX(1ul, _width) * MAX(1ul, _height) * MAX(1ul, _depth) * MAX(1ul, _arrayLength) * MAX(1ul, _sampleCount) * bpp;
    return (sz + 255ul) & ~255ul;
}
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parent; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id<MTLResource>)rootResource { return _parent ? (id<MTLResource>)_parent : (id<MTLResource>)_buffer; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bufferBytesPerRow; }
- (IOSurfaceRef)iosurface { return _iosurface; }
- (NSUInteger)iosurfacePlane { return _iosurfacePlane; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    if (_handle) {
        // The write-back below is the whole texture: what the surface holds now goes in first, or the rest of what was
        // drawn into the surface since the last sync is lost to a write of one region.
        if (_iosurface && level == 0 && slice == 0) [self syncFromIOSurfaceIfNeeded];
        xm2v_texture_replace_region(_handle,
            region.origin.x, region.origin.y, region.origin.z,
            region.size.width, region.size.height, region.size.depth,
            level, slice, pixelBytes, bytesPerRow, bytesPerImage);
        if (_iosurface && level == 0 && slice == 0) [self syncToIOSurface];
    }
}
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (_handle) {
        if (_iosurface && level == 0 && slice == 0) [self syncFromIOSurfaceIfNeeded];
        xm2v_texture_get_bytes(_handle, pixelBytes, bytesPerRow, bytesPerImage,
            region.origin.x, region.origin.y, region.origin.z,
            region.size.width, region.size.height, region.size.depth,
            level, slice);
    }
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange {
    return [self xcmViewWithPixelFormat:pixelFormat textureType:textureType levels:levelRange slices:sliceRange swizzle:nullptr];
}
// A view without a swizzle of its own (nullptr) reads through this texture's
- (id<MTLTexture>)xcmViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                             textureType:(MTLTextureType)textureType
                                  levels:(NSRange)levelRange
                                  slices:(NSRange)sliceRange
                                 swizzle:(const MTLTextureSwizzleChannels *)swizzle {
    if (!_handle) return nil;
    Xm2vTexture *vh = swizzle
        ? xm2v_texture_new_view_with_swizzle(_handle, (uint64_t)pixelFormat, (uint64_t)textureType,
                                             levelRange.location, levelRange.length,
                                             sliceRange.location, sliceRange.length, xcmSwizzleWord(*swizzle))
        : xm2v_texture_new_view(_handle, (uint64_t)pixelFormat, (uint64_t)textureType,
                                levelRange.location, levelRange.length,
                                sliceRange.location, sliceRange.length);
    if (!vh) return nil;
    MTLTextureDescriptor *desc = [[MTLTextureDescriptor alloc] init];
    desc.textureType = textureType;
    desc.pixelFormat = pixelFormat;
    desc.width = MAX(1ul, _width >> levelRange.location);
    desc.height = MAX(1ul, _height >> levelRange.location);
    desc.depth = MAX(1ul, _depth >> levelRange.location);
    desc.mipmapLevelCount = levelRange.length;
    desc.sampleCount = _sampleCount;
    // arrayLength counts cubes for a cube type, and a cube is six of the slices
    bool cubes = textureType == MTLTextureTypeCube || textureType == MTLTextureTypeCubeArray;
    desc.arrayLength = cubes ? MAX(1ul, sliceRange.length / 6) : sliceRange.length;
    desc.usage = _usage;
    desc.swizzle = swizzle ? *swizzle : _swizzle;
    desc.resourceOptions = _options;
    XcmTexture *view = [[XcmTexture alloc] initWithHandle:vh device:_device descriptor:desc];
    if (view) {
        view->_parent = self;
        view->_parentLevel = levelRange.location;
        view->_parentSlice = sliceRange.location;
    }
    if (view && _iosurface && levelRange.location == 0 && sliceRange.location == 0) {
        CFRetain(_iosurface);
        view->_iosurface = _iosurface;
        view->_iosurfacePlane = _iosurfacePlane;
        view->_iosurfaceSeed = _iosurfaceSeed;
        view->_iosurfaceSyncedIn = _iosurfaceSyncedIn;
        view->_iosurfaceInPlace = _iosurfaceInPlace;
    }
    if (view && _buffer && levelRange.location == 0 && sliceRange.location == 0) {
        view->_buffer = _buffer;
        view->_bufferOffset = _bufferOffset;
        view->_bufferBytesPerRow = _bufferBytesPerRow;
    }
    if (view) view->_sparseHeap = _sparseHeap;
    return (id<MTLTexture>)view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    bool cubes = _textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray;   // six slices each
    return [self newTextureViewWithPixelFormat:pixelFormat textureType:_textureType
                                        levels:NSMakeRange(0, _mipLevels)
                                        slices:NSMakeRange(0, cubes ? _arrayLength * 6 : _arrayLength)];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    return [self xcmViewWithPixelFormat:pixelFormat textureType:textureType levels:levelRange slices:sliceRange swizzle:&swizzle];
}
- (id<MTLTexture>)newTextureViewWithDescriptor:(id<XcmTextureViewDescriptor>)desc {
    if (!desc) return nil;
    if ([(id)desc respondsToSelector:@selector(minLOD)] && desc.minLOD > 0) {
        static std::atomic<bool> sLogged{false};
        if (!sLogged.exchange(true))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: a texture view's minLOD (%g) is ignored", desc.minLOD);
    }
    MTLTextureSwizzleChannels swizzle = desc.swizzle;
    return [self xcmViewWithPixelFormat:desc.pixelFormat textureType:desc.textureType levels:desc.levelRange slices:desc.sliceRange
                                swizzle:&swizzle];
}
- (id<MTLHeap>)heap { return (id<MTLHeap>)_sparseHeap; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (BOOL)isSparse { return _handle && xm2v_texture_is_sparse(_handle); }
- (NSUInteger)firstMipmapInTail { return _handle ? xm2v_texture_first_mipmap_in_tail(_handle) : 0; }
- (NSUInteger)tailSizeInBytes { return _handle ? xm2v_texture_tail_size_in_bytes(_handle) : 0; }
// The tiers are of placement sparse resources, which the device has not (-supportsPlacementSparse)
- (MTLTextureSparseTier)sparseTextureTier { return MTLTextureSparseTierNone; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _handle ? xm2v_texture_gpu_resource_id(_handle) : 0 };
    return rid;
}
@end

static void xcmFillTextureDesc(MTLTextureDescriptor *desc, Xm2vTextureDesc &td) {
    td = {};
    td.texture_type = (uint64_t)desc.textureType;
    td.pixel_format = (uint64_t)desc.pixelFormat;
    td.width = desc.width;
    td.height = desc.height;
    td.depth = desc.depth;
    td.mipmap_level_count = desc.mipmapLevelCount;
    td.sample_count = desc.sampleCount;
    td.array_length = desc.arrayLength;
    td.resource_options = (uint64_t)desc.resourceOptions;
    td.usage = (uint64_t)desc.usage;
    td.swizzle = xcmSwizzleWord(desc.swizzle);
}

@implementation XcmBuffer (LinearTextures)
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    if (!_handle || !desc) return nil;
    [self syncFromFallbackHostMemory];
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    Xm2vTexture *t = xm2v_buffer_new_texture(_handle, &td, _heapOffset + offset, bytesPerRow);
    if (!t) {
        const char *err = xm2v_last_error();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: buffer newTexture failed (fmt=%lu %lux%lu off=%lu bpr=%lu len=%llu): %{public}s",
                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                     (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long long)_length, err ?: "?");
        return nil;
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:_device descriptor:desc];
    if (tex) {
        tex->_buffer = self;
        tex->_bufferOffset = offset;
        tex->_bufferBytesPerRow = bytesPerRow;
    }
    return (id<MTLTexture>)tex;
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    if (!_handle || !desc) return nil;
    [self syncFromFallbackHostMemory];
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    Xm2vTexture *t = xm2v_buffer_new_linear_texture(_handle, &td, _heapOffset + offset, bytesPerRow, bytesPerImage);
    if (!t) {
        const char *err = xm2v_last_error();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: buffer newLinearTexture failed (fmt=%lu %lux%lu off=%lu bpr=%lu bpi=%lu len=%llu): %{public}s",
                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                     (unsigned long)offset, (unsigned long)bytesPerRow, (unsigned long)bytesPerImage,
                     (unsigned long long)_length, err ?: "?");
        return nil;
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:_device descriptor:desc];
    if (tex) {
        tex->_buffer = self;
        tex->_bufferOffset = offset;
        tex->_bufferBytesPerRow = bytesPerRow;
    }
    return (id<MTLTexture>)tex;
}
@end

/* ======================== Function & Library ======================== */

@class XcmLibrary;

@interface XcmArgumentEncoder : XcmObject {
@public
    Xm2vArgumentEncoder *_handle;
    id _device;
    id _argumentBuffer;
}
- (instancetype)initWithHandle:(Xm2vArgumentEncoder *)h device:(id)dev;
@end

@interface XcmFunction : XcmObject {
@public
    Xm2vFunction *_handle;
    id _device;
    XcmLibrary *_library;
    NSString *_name;
    NSString *_sourceName;
    MTLFunctionType _functionType;
    MTLFunctionConstantValues *_constantValues;
}
- (instancetype)initWithHandle:(Xm2vFunction *)h device:(id)dev library:(XcmLibrary *)lib name:(NSString *)name type:(MTLFunctionType)type;
@end

@implementation XcmFunction
- (instancetype)initWithHandle:(Xm2vFunction *)h device:(id)dev library:(XcmLibrary *)lib name:(NSString *)name type:(MTLFunctionType)type {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _library = lib;
        _name = [name copy];
        _sourceName = [name copy];
        _functionType = h ? (MTLFunctionType)xm2v_function_type(h) : type;
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_function_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray *)vertexAttributes { return @[]; }
- (NSArray *)stageInputAttributes { return @[]; }
- (NSDictionary *)functionConstantsDictionary { return @{}; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    if (!_handle) return nil;
    Xm2vArgumentEncoder *enc = xm2v_function_new_argument_encoder(_handle, (uint32_t)bufferIndex);
    if (!enc) {
        if (xcmTraceOn()) fprintf(stderr, "XCM newArgumentEncoderWithBufferIndex:%lu (%s) FAILED: %s\n",
                                  (unsigned long)bufferIndex, _name.UTF8String ?: "?", xm2v_last_error());
        return nil;
    }
    return (id<MTLArgumentEncoder>)[[XcmArgumentEncoder alloc] initWithHandle:enc device:_device];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex
                                                 reflection:(MTLAutoreleasedArgument *)reflection {
    if (reflection) *reflection = nil;
    return [self newArgumentEncoderWithBufferIndex:bufferIndex];
}
@end

@interface XcmLibrary : XcmObject {
@public
    Xm2vLibrary *_handle;
    id _device;
    NSData *_metallibData;
}
- (instancetype)initWithHandle:(Xm2vLibrary *)h device:(id)dev data:(NSData *)data;
@end

static bool xcmForEachMetallibEntry(NSData *data, const std::function<bool(const std::string &, int)> &visit) {
    if (!data || data.length < 88) return false;
    const uint8_t *file = (const uint8_t *)data.bytes;
    size_t length = data.length;
    if (memcmp(file, "MTLB", 4) != 0) return false;
    uint64_t listAt = 0;
    memcpy(&listAt, file + 24, 8);
    if (listAt > length - 4) return false;
    uint32_t count = 0;
    memcpy(&count, file + listAt, 4);
    size_t at = listAt + 4;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = 0;
        if (at > length - 4) return false;
        memcpy(&size, file + at, 4);
        if (size < 8 || size > length - at) return false;
        size_t end = at + size;
        std::string entry;
        int type = -1;
        for (size_t t = at + 4; t + 4 <= end && memcmp(file + t, "ENDT", 4) != 0;) {
            if (t + 6 > end) return false;
            uint16_t n = 0;
            memcpy(&n, file + t + 4, 2);
            const uint8_t *v = file + t + 6;
            if (n > end - (t + 6)) return false;
            if (!memcmp(file + t, "NAME", 4)) entry.assign((const char *)v, strnlen((const char *)v, n));
            else if (!memcmp(file + t, "TYPE", 4) && n >= 1) type = v[0];
            t += 6 + n;
        }
        if (!visit(entry, type)) return true;
        at = end;
    }
    return true;
}

static NSData *xcmExtractMetallibBitcode(NSData *data, const char *wanted, bool allowFirstFallback = false) {
    if (!data || data.length < 88) return nil;
    const uint8_t *file = (const uint8_t *)data.bytes;
    size_t length = data.length;
    if (!file || memcmp(file, "MTLB", 4) != 0) return nil;
    uint64_t listAt = 0, bitcodeAt = 0, bitcodeSize = 0;
    memcpy(&listAt, file + 24, 8);
    memcpy(&bitcodeAt, file + 72, 8);
    memcpy(&bitcodeSize, file + 80, 8);
    if (listAt > length - 4 || bitcodeAt > length || bitcodeSize > length - bitcodeAt) return nil;
    uint32_t count = 0;
    memcpy(&count, file + listAt, 4);
    size_t at = listAt + 4;
    NSData *first = nil;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t size = 0;
        if (at > length - 4) return nil;
        memcpy(&size, file + at, 4);
        if (size < 8 || size > length - at) return nil;
        size_t end = at + size;
        std::string name;
        uint64_t bytes = 0, offset = 0;
        bool sized = false, placed = false;
        for (size_t t = at + 4; t + 4 <= end && memcmp(file + t, "ENDT", 4) != 0;) {
            if (t + 6 > end) return nil;
            uint16_t n = 0;
            memcpy(&n, file + t + 4, 2);
            const uint8_t *v = file + t + 6;
            if (n > end - (t + 6)) return nil;
            if (!memcmp(file + t, "NAME", 4)) name.assign((const char *)v, strnlen((const char *)v, n));
            else if (!memcmp(file + t, "MDSZ", 4) && n >= 8) { memcpy(&bytes, v, 8); sized = true; }
            else if (!memcmp(file + t, "OFFT", 4) && n >= 24) { memcpy(&offset, v + 16, 8); placed = true; }
            t += 6 + n;
        }
        if (sized && placed && offset <= bitcodeSize && bytes <= bitcodeSize - offset) {
            if (wanted && name == wanted)
                return [NSData dataWithBytes:file + bitcodeAt + offset length:(NSUInteger)bytes];
            if (allowFirstFallback && !first)
                first = [NSData dataWithBytes:file + bitcodeAt + offset length:(NSUInteger)bytes];
        }
        at = end;
    }
    return first;
}

// A stitching input's bitcode with its function constants set and under its specializedName. The name matters without
// constants too: when two kernels in one graph have the same name, Core Image asks for the second as name_0, and with
// the old name inside MTLCompiler reports a duplicated symbol (Photos' HDR stills stayed white).
static NSData *xcmSpecializeFunctionBitcode(XcmFunction *fn, NSData *rawBc) {
    if (!fn || !rawBc) return rawBc;
    bool renamed = fn->_name && fn->_sourceName && ![fn->_name isEqualToString:fn->_sourceName];
    if (!fn->_constantValues && !renamed) return rawBc;
    MTLFunctionConstantValues *snap = [fn->_constantValues copy];
    NSArray *indexed = [snap respondsToSelector:@selector(newIndexedConstantArray)] ? [snap newIndexedConstantArray] : nil;
    NSArray *named = [snap respondsToSelector:@selector(newNamedConstantArray)] ? [snap newNamedConstantArray] : nil;
    if (!indexed.count && !named.count && !renamed) return rawBc;

    std::vector<uint8_t> cbuf;
    cbuf.resize(4, 0);
    uint32_t ccount = 0;
    for (id<XcmPrivateConstantValue> v in indexed) {
        uint64_t dt = v.dataType;
        uint64_t sz = xcmConstantBytes(dt);
        void *ptr = v.data;
        if (!sz || !ptr || dt > 0xff || v.index > 0xffff) continue;
        uint16_t idx = (uint16_t)v.index;
        uint8_t dt8 = (uint8_t)dt;
        cbuf.insert(cbuf.end(), (const uint8_t *)&idx, (const uint8_t *)&idx + 2);
        cbuf.push_back(dt8);
        cbuf.insert(cbuf.end(), (const uint8_t *)ptr, (const uint8_t *)ptr + (size_t)sz);
        ccount++;
    }
    if (named.count) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: stitch specialize: %lu named function constant(s) ignored for %{public}@",
                     (unsigned long)named.count, fn->_sourceName ?: fn->_name);
    }
    if (!ccount && !renamed) return rawBc;
    memcpy(cbuf.data(), &ccount, 4);

    const char *fname = (fn->_sourceName ?: fn->_name).UTF8String;
    if (!fname || !*fname) return rawBc;
    const char *specName = renamed ? fn->_name.UTF8String : nullptr;

    // macOS 27 MTLCompilerObject::buildSpecializedFunctionRequest (request type 15).
    std::vector<uint8_t> req(0x140, 0);
    uint32_t const_off = (uint32_t)req.size();
    uint32_t const_sz = (uint32_t)cbuf.size();
    req.insert(req.end(), cbuf.begin(), cbuf.end());
    while (req.size() & 3) req.push_back(0);

    uint32_t name_off = (uint32_t)req.size();
    uint32_t name_sz = (uint32_t)strlen(fname) + 1;
    req.insert(req.end(), fname, fname + name_sz);
    while (req.size() & 3) req.push_back(0);

    uint32_t spec_off = 0, spec_sz = 0;
    if (specName && *specName) {
        spec_off = (uint32_t)req.size();
        spec_sz = (uint32_t)strlen(specName) + 1;
        req.insert(req.end(), specName, specName + spec_sz);
        while (req.size() & 3) req.push_back(0);
    }

    uint32_t bc_off = (uint32_t)req.size();
    uint32_t bc_sz = (uint32_t)rawBc.length;
    req.insert(req.end(), (const uint8_t *)rawBc.bytes, (const uint8_t *)rawBc.bytes + bc_sz);

    memcpy(req.data() + 0x08, &const_off, 4);
    memcpy(req.data() + 0x0c, &const_sz, 4);
    // 0x20/0x24 is targetTriple override (0 uses MTLCompiler default triple).
    memcpy(req.data() + 0x58 + 0x00, &name_off, 4);
    memcpy(req.data() + 0x58 + 0x08, &bc_off, 4);
    memcpy(req.data() + 0x58 + 0x0c, &bc_sz, 4);
    if (spec_sz) {
        memcpy(req.data() + 0xa8, &spec_off, 4);
        memcpy(req.data() + 0xac, &spec_sz, 4);
    }

    NSString *failure = nil;
    NSData *specLib = xcmCodeGenRequest(15, req, &failure);
    if (!specLib) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: specializeFunction(%{public}s->%{public}s, %u consts) failed: %{public}@",
                     fname, specName ?: fname, ccount, failure ?: @"?");
        if (xcmTraceOn())
            fprintf(stderr, "XCM specializeFunction(%s->%s, %u consts) failed: %s\n",
                    fname, specName ?: fname, ccount, failure.UTF8String ?: "?");
        return rawBc;
    }
    NSData *specBc = xcmExtractMetallibBitcode(specLib, specName ?: fname, true);
    return specBc ?: rawBc;
}

static NSData *xcmExtractFunctionBitcode(XcmFunction *fn) {
    if (!fn || !fn->_library || !fn->_library->_metallibData) return nil;
    const char *wanted = (fn->_sourceName ?: fn->_name).UTF8String;
    if (!wanted) return nil;
    NSData *rawBc = xcmExtractMetallibBitcode(fn->_library->_metallibData, wanted, false);
    if (!rawBc) return nil;
    return xcmSpecializeFunctionBitcode(fn, rawBc);
}

/* ======================== Function reflection (returnType, arguments) ======================== */
// Core Image reads a function's -returnType and -arguments to learn a kernel's signature (+[CIKernel
// kernelsWithString:] does it for each CIKL kernel; without them Photo Booth crashed at launch). They come from the
// reflection the compiler writes into the metallib: the function's RFLT tag is an offset into the RLST section (named in
// the header extension after the function list), where an RBUF entry holds an "AIRR" flatbuffer. Its root's field 1 is a
// list of nodes {kind, payload} that name each other by index: the function (kind 4: name, {return type}), its
// arguments (kind 2: type, name, in order) and the types. Type kinds are 0x10xx, by xx from compiling functions with
// known signatures: 0x02 bool, 0x03 char, 0x04 uchar, 0x05 short, 0x06 ushort, 0x07 int, 0x08 uint, 0x09 long, 0x0a ulong, 0x0d half,
// 0x0e float; 0x11 vector {size, align, -, element, count}; 0x13 matrix {size, align, -, element, columns, rows};
// 0x1c struct {size, align, -, name, members}; 0x1b struct member {offset, size, type, name}; 0x16 reference, which
// Metal reports as a pointer. 0x2004 is a texture2d and 0x2012 a sampler (members of coreimage::Sampler).

@interface XcmReflType : NSObject {
@public
    MTLDataType _dataType;
    NSString *_typeName;
    NSArray *_members;
}
@end
@implementation XcmReflType
- (MTLDataType)dataType { return _dataType; }
- (NSString *)typeName { return _typeName; }
- (NSArray *)members { return _members ?: @[]; }
- (id)memberByName:(NSString *)name {
    for (id m in _members) if ([[m name] isEqualToString:name]) return m;
    return nil;
}
- (NSString *)description { return [NSString stringWithFormat:@"<XcmReflType %lu%s%@>", (unsigned long)_dataType, _typeName ? " " : "", _typeName ?: @""]; }
@end

@interface XcmReflMember : NSObject {
@public
    NSString *_name;
    NSUInteger _offset;
    XcmReflType *_type;
}
@end
@implementation XcmReflMember
- (NSString *)name { return _name; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _type ? _type->_dataType : MTLDataTypeNone; }
- (id)dataTypeDescription { return _type; }
- (id)structType { return _type && _type->_dataType == MTLDataTypeStruct ? _type : nil; }
- (id)arrayType { return nil; }
- (id)pointerType { return nil; }
- (NSUInteger)argumentIndex { return 0; }
- (NSString *)description { return [NSString stringWithFormat:@"<XcmReflMember %@ @%lu %@>", _name, (unsigned long)_offset, _type]; }
@end

@interface XcmReflArgument : NSObject {
@public
    NSString *_name;
    NSUInteger _index;
    XcmReflType *_type;
}
@end
@implementation XcmReflArgument
- (NSString *)name { return _name; }
- (NSUInteger)index { return 0; }
// The values Metal gives on an M4 Max (macOS 27.2) for Core Image's kernels: type 29 for a struct argument and 18 for a
// scalar or vector one (Core Image takes only these as kernel parameters), index 0, inactive, unused. Other kinds of
// argument were not looked at.
- (NSUInteger)type { return _type && _type->_dataType == MTLDataTypeStruct ? 29 : 18; }
- (BOOL)isActive { return NO; }
- (BOOL)isUsed { return NO; }
- (NSUInteger)access { return 0; }
- (NSUInteger)arrayLength { return 0; }
- (id)dataTypeDescription { return _type; }
- (NSString *)description { return [NSString stringWithFormat:@"<XcmReflArgument %lu %@ %@>", (unsigned long)_index, _name, _type]; }
@end

namespace {
struct XcmFlatbuffer {
    const uint8_t *b = nullptr;
    size_t n = 0;
    bool u32(size_t at, uint32_t &v) const { if (at > n || n - at < 4) return false; memcpy(&v, b + at, 4); return true; }
    bool u16(size_t at, uint16_t &v) const { if (at > n || n - at < 2) return false; memcpy(&v, b + at, 2); return true; }
    // Where field `i` of the table at `t` is stored, 0 when absent.
    size_t field(size_t t, unsigned i) const {
        uint32_t so;
        if (!t || !u32(t, so)) return 0;
        int64_t vt = (int64_t)t - (int32_t)so;
        uint16_t vsize, fo;
        if (vt < 0 || !u16((size_t)vt, vsize) || 4 + 2 * i + 2 > vsize || !u16((size_t)vt + 4 + 2 * i, fo) || !fo) return 0;
        return t + fo;
    }
    uint32_t fieldU32(size_t t, unsigned i, uint32_t absent = 0) const {
        size_t at = field(t, i);
        uint32_t v;
        return at && u32(at, v) ? v : absent;
    }
    size_t ref(size_t at) const {   // a table, vector or string an offset field points to
        uint32_t o;
        return at && u32(at, o) && o && at + o < n ? at + o : 0;
    }
    NSString *string(size_t at) const {
        uint32_t len;
        if (!at || !u32(at, len) || len > n - at - 4) return nil;
        return [[NSString alloc] initWithBytes:b + at + 4 length:len encoding:NSUTF8StringEncoding];
    }
    uint32_t count(size_t vec) const { uint32_t c; return vec && u32(vec, c) && c <= (n - vec - 4) / 4 ? c : 0; }
    size_t tableAt(size_t vec, uint32_t i) const { return ref(vec + 4 + 4 * (size_t)i); }
    uint32_t u32At(size_t vec, uint32_t i) const { uint32_t v; return u32(vec + 4 + 4 * (size_t)i, v) ? v : UINT32_MAX; }
};
}

// The function's AIRR flatbuffer in its library's metallib, nil where there is none.
static NSData *xcmFunctionReflectionData(XcmFunction *fn) {
    if (!fn || !fn->_library || !fn->_library->_metallibData) return nil;
    NSData *data = fn->_library->_metallibData;
    const uint8_t *file = (const uint8_t *)data.bytes;
    size_t length = data.length;
    const char *wanted = (fn->_sourceName ?: fn->_name).UTF8String;
    if (!file || !wanted || length < 88 || memcmp(file, "MTLB", 4) != 0) return nil;
    uint64_t listAt = 0, listSize = 0;
    memcpy(&listAt, file + 24, 8);
    memcpy(&listSize, file + 32, 8);
    if (listAt > length - 4 || listSize > length - listAt) return nil;
    uint64_t rflt = UINT64_MAX;
    bool found = false;
    {
        uint32_t count = 0;
        memcpy(&count, file + listAt, 4);
        size_t at = listAt + 4;
        for (uint32_t i = 0; i < count && !found; i++) {
            uint32_t size = 0;
            if (at > length - 4) return nil;
            memcpy(&size, file + at, 4);
            if (size < 8 || size > length - at) return nil;
            size_t end = at + size;
            std::string name;
            uint64_t offset = UINT64_MAX;
            for (size_t t = at + 4; t + 4 <= end && memcmp(file + t, "ENDT", 4) != 0;) {
                if (t + 6 > end) return nil;
                uint16_t n = 0;
                memcpy(&n, file + t + 4, 2);
                const uint8_t *v = file + t + 6;
                if (n > end - (t + 6)) return nil;
                if (!memcmp(file + t, "NAME", 4)) name.assign((const char *)v, strnlen((const char *)v, n));
                else if (!memcmp(file + t, "RFLT", 4) && n >= 8) memcpy(&offset, v, 8);
                t += 6 + n;
            }
            if (name == wanted) { rflt = offset; found = true; }
            at = end;
        }
    }
    if (!found || rflt == UINT64_MAX) return nil;
    // The header extension: tags after the function list, up to ENDT.
    uint64_t rlstAt = 0, rlstSize = 0;
    bool haveRlst = false;
    size_t t = listAt + listSize;
    if (t + 4 <= length && !memcmp(file + t, "ENDT", 4)) t += 4;
    while (t + 6 <= length && memcmp(file + t, "ENDT", 4) != 0) {
        uint16_t n = 0;
        memcpy(&n, file + t + 4, 2);
        if (n > length - (t + 6)) return nil;
        if (!memcmp(file + t, "RLST", 4) && n >= 16) {
            memcpy(&rlstAt, file + t + 6, 8);
            memcpy(&rlstSize, file + t + 14, 8);
            haveRlst = true;
        }
        t += 6 + n;
    }
    if (!haveRlst || rlstAt > length || rlstSize > length - rlstAt || rflt > rlstSize || rlstSize - rflt < 12) return nil;
    // {u32 size, "RBUF", u32 length, ...}: the flatbuffer starts 4 bytes before its "AIRR" identifier.
    const uint8_t *entry = file + rlstAt + rflt;
    uint32_t entrySize = 0;
    memcpy(&entrySize, entry, 4);
    if (memcmp(entry + 4, "RBUF", 4) != 0 || entrySize < 12 || entrySize > rlstSize - rflt) return nil;
    const uint8_t *end = entry + entrySize;
    for (const uint8_t *p = entry + 12; p + 8 <= end; p++) {
        if (!memcmp(p + 4, "AIRR", 4)) return [NSData dataWithBytes:p length:(NSUInteger)(end - p)];
    }
    return nil;
}

static XcmReflType *xcmReflType(const XcmFlatbuffer &fb, size_t nodes, uint32_t index, NSMutableDictionary *made, int depth) {
    if (depth > 16 || index >= fb.count(nodes)) return nil;
    if (XcmReflType *seen = made[@(index)]) return seen;
    size_t node = fb.tableAt(nodes, index);
    uint32_t full = fb.fieldU32(node, 0) & 0xffff;
    uint32_t kind = (full & 0xff00) == 0x1000 ? full & 0xff : 0;
    size_t p = fb.ref(fb.field(node, 1));
    XcmReflType *type = [XcmReflType new];
    made[@(index)] = type;
    auto scalar = [](uint32_t k) -> MTLDataType {
        switch (k) {
            case 0x02: return MTLDataTypeBool;
            case 0x03: return MTLDataTypeChar;
            case 0x04: return MTLDataTypeUChar;
            case 0x05: return MTLDataTypeShort;
            case 0x06: return MTLDataTypeUShort;
            case 0x07: return MTLDataTypeInt;
            case 0x08: return MTLDataTypeUInt;
            case 0x09: return MTLDataTypeLong;
            case 0x0a: return MTLDataTypeULong;
            case 0x0d: return MTLDataTypeHalf;
            case 0x0e: return MTLDataTypeFloat;
            default: return MTLDataTypeNone;
        }
    };
    auto kindOf = [&](uint32_t i) -> uint32_t {
        uint32_t k = i < fb.count(nodes) ? fb.fieldU32(fb.tableAt(nodes, i), 0) & 0xffff : 0;
        return (k & 0xff00) == 0x1000 ? k & 0xff : 0;
    };
    if (MTLDataType s = scalar(kind)) {
        type->_dataType = s;
    } else if (kind == 0x16) {
        type->_dataType = MTLDataTypePointer;
    } else if (full == 0x2004) {
        type->_dataType = MTLDataTypeTexture;
    } else if (full == 0x2012) {
        type->_dataType = MTLDataTypeSampler;
    } else if (kind == 0x11) {   // vector: the scalar's own type, then its 2-, 3- and 4-wide ones
        MTLDataType s = scalar(kindOf(fb.fieldU32(p, 3, UINT32_MAX)));
        uint32_t n = fb.fieldU32(p, 4);
        type->_dataType = s && n >= 2 && n <= 4 ? (MTLDataType)(s + n - 1) : MTLDataTypeNone;
    } else if (kind == 0x13) {   // matrix: Float2x2, Float2x3 ... Float4x4 (columns x rows), the same for half
        MTLDataType s = scalar(kindOf(fb.fieldU32(p, 3, UINT32_MAX)));
        uint32_t c = fb.fieldU32(p, 4), r = fb.fieldU32(p, 5);
        MTLDataType first = s == MTLDataTypeFloat ? MTLDataTypeFloat2x2 : s == MTLDataTypeHalf ? MTLDataTypeHalf2x2 : MTLDataTypeNone;
        type->_dataType = first && c >= 2 && c <= 4 && r >= 2 && r <= 4 ? (MTLDataType)(first + (c - 2) * 3 + (r - 2)) : MTLDataTypeNone;
    } else if (kind == 0x1c) {
        type->_dataType = MTLDataTypeStruct;
        type->_typeName = fb.string(fb.ref(fb.field(p, 3)));
        NSMutableArray *members = [NSMutableArray array];
        size_t list = fb.ref(fb.field(p, 4));
        for (uint32_t i = 0, n = fb.count(list); i < n; i++) {
            uint32_t mi = fb.u32At(list, i);
            size_t mp = mi < fb.count(nodes) && kindOf(mi) == 0x1b ? fb.ref(fb.field(fb.tableAt(nodes, mi), 1)) : 0;
            if (!mp) continue;
            XcmReflMember *m = [XcmReflMember new];
            m->_offset = fb.fieldU32(mp, 0);
            m->_type = xcmReflType(fb, nodes, fb.fieldU32(mp, 2, UINT32_MAX), made, depth + 1);
            m->_name = fb.string(fb.ref(fb.field(mp, 3))) ?: @"";
            [members addObject:m];
        }
        type->_members = members;
    }
    return type;
}

// The return type and arguments of `fn`, from its reflection; NO where the metallib has none.
static BOOL xcmFunctionSignature(XcmFunction *fn, XcmReflType **returnType, NSArray **arguments) {
    static char key;
    NSArray *cached = objc_getAssociatedObject(fn, &key);
    if (!cached) {
        cached = @[];
        NSData *data = xcmFunctionReflectionData(fn);
        XcmFlatbuffer fb{(const uint8_t *)data.bytes, data.length};
        uint32_t rootAt = 0;
        size_t root = data && fb.u32(0, rootAt) ? rootAt : 0;
        size_t nodes = fb.ref(fb.field(root, 1));
        NSMutableDictionary *made = [NSMutableDictionary dictionary];
        NSMutableArray *args = [NSMutableArray array];
        id ret = nil;
        bool sawFunction = false;
        for (uint32_t i = 0, n = fb.count(nodes); i < n; i++) {
            size_t node = fb.tableAt(nodes, i);
            uint32_t kind = fb.fieldU32(node, 0) & 0xffff;
            size_t p = fb.ref(fb.field(node, 1));
            if (kind == 0x04 && !sawFunction) {
                sawFunction = true;
                size_t sig = fb.ref(fb.field(p, 1));
                ret = xcmReflType(fb, nodes, fb.fieldU32(sig, 0, UINT32_MAX), made, 0);
            } else if (kind == 0x02) {
                XcmReflArgument *a = [XcmReflArgument new];
                a->_index = args.count;
                a->_type = xcmReflType(fb, nodes, fb.fieldU32(p, 0, UINT32_MAX), made, 0);
                a->_name = fb.string(fb.ref(fb.field(p, 1))) ?: @"";
                [args addObject:a];
            }
        }
        if (sawFunction) cached = @[ret ?: [NSNull null], args];
        objc_setAssociatedObject(fn, &key, cached, OBJC_ASSOCIATION_RETAIN);
        if (xcmTraceOn()) fprintf(stderr, "XCM reflection %s: %s\n", fn->_name.UTF8String, cached.description.UTF8String);
    }
    if (cached.count != 2) return NO;
    *returnType = cached[0] == [NSNull null] ? nil : cached[0];
    *arguments = cached[1];
    return YES;
}

@interface XcmFunction (Reflection)
@end
@implementation XcmFunction (Reflection)
- (id)returnType {
    XcmReflType *ret = nil;
    NSArray *args = nil;
    return xcmFunctionSignature(self, &ret, &args) ? ret : nil;
}
- (NSArray *)arguments {
    XcmReflType *ret = nil;
    NSArray *args = nil;
    return xcmFunctionSignature(self, &ret, &args) ? args : nil;
}
@end

static XcmFunction *xcmLookupCIKernelFunction(XcmLibrary *lib, NSString *name) {
    if (!lib || !lib->_metallibData || !name || lib->_metallibData.length < 88) return nil;
    const uint8_t *file = (const uint8_t *)lib->_metallibData.bytes;
    if (file[10] != 1) return nil; // file_type 1 = CoreImage / dynamic kernel library
    const char *wanted = name.UTF8String;
    if (!wanted) return nil;
    XcmFunction *found = nil;
    xcmForEachMetallibEntry(lib->_metallibData, [&](const std::string &entry, int type) {
        if (entry != wanted) return true;
        if (type == 5) {
            found = [[XcmFunction alloc] initWithHandle:nullptr device:lib->_device library:lib name:name type:(MTLFunctionType)4];
        }
        return false;
    });
    return found;
}

@implementation XcmLibrary
- (instancetype)initWithHandle:(Xm2vLibrary *)h device:(id)dev data:(NSData *)data {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _metallibData = data;
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_library_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames {
    NSMutableArray<NSString *> *arr = [NSMutableArray array];
    if (!_handle) return arr;
    size_t count = xm2v_library_function_count(_handle);
    char buf[512];
    for (size_t i = 0; i < count; i++) {
        size_t len = xm2v_library_function_name_at(_handle, i, buf, sizeof(buf));
        if (len > 0) [arr addObject:[NSString stringWithUTF8String:buf]];
    }
    return arr;
}
- (NSArray<NSString *> *)externFunctionNames {
    NSMutableArray<NSString *> *arr = [NSMutableArray array];
    if (_handle) {
        size_t count = xm2v_library_extern_function_count(_handle);
        char buf[512];
        for (size_t i = 0; i < count; i++) {
            size_t len = xm2v_library_extern_function_name_at(_handle, i, buf, sizeof(buf));
            if (len > 0) [arr addObject:[NSString stringWithUTF8String:buf]];
        }
    }
    if (arr.count == 0 && _metallibData) {
        xcmForEachMetallibEntry(_metallibData, [&](const std::string &entry, int type) {
            if (type == 5 && !entry.empty()) [arr addObject:@(entry.c_str())];
            return true;
        });
    }
    return arr;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    if (!functionName) return nil;
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, functionName))
        return (id<MTLFunction>)ciFn;
    if (!_handle) return nil;
    Xm2vFunction *fn = xm2v_library_new_function(_handle, functionName.UTF8String);
    if (!fn) fn = xm2v_library_new_extern_function(_handle, functionName.UTF8String);
    if (!fn) return nil;
    return (id<MTLFunction>)[[XcmFunction alloc] initWithHandle:fn device:_device library:self name:functionName type:MTLFunctionTypeKernel];
}
static void xcmExtractConstants(MTLFunctionConstantValues *constantValues,
                                std::vector<Xm2vConstant> &constants,
                                std::deque<std::string> &nameStorage,
                                std::deque<std::vector<uint8_t>> &byteStorage) {
    if (!constantValues) return;
    MTLFunctionConstantValues *snap = [constantValues copy];
    NSArray *indexed = [snap respondsToSelector:@selector(newIndexedConstantArray)] ? [snap newIndexedConstantArray] : nil;
    NSArray *named = [snap respondsToSelector:@selector(newNamedConstantArray)] ? [snap newNamedConstantArray] : nil;
    for (int grp = 0; grp < 2; grp++) {
        for (id<XcmPrivateConstantValue> v in (grp ? named : indexed)) {
            uint64_t dt = v.dataType;
            uint64_t sz = xcmConstantBytes(dt);
            void *ptr = v.data;
            if (!sz || !ptr) continue;
            byteStorage.emplace_back((const uint8_t *)ptr, (const uint8_t *)ptr + (size_t)sz);
            Xm2vConstant c = {};
            c.data_type = dt;
            if (grp == 0) {
                c.index = (uint32_t)v.index;
                c.name = nullptr;
            } else {
                nameStorage.emplace_back(v.name.UTF8String ?: "");
                c.name = nameStorage.back().c_str();
            }
            c.bytes = byteStorage.back().data();
            c.length = (size_t)sz;
            constants.push_back(c);
        }
    }
}

- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error {
    if (!name) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Nil function name");
        return nil;
    }
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, name)) {
        if (error) *error = nil;
        return (id<MTLFunction>)ciFn;
    }
    if (!_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library");
        return nil;
    }
    std::vector<Xm2vConstant> constants;
    std::deque<std::string> nameStorage;
    std::deque<std::vector<uint8_t>> byteStorage;
    xcmExtractConstants(constantValues, constants, nameStorage, byteStorage);
    Xm2vFunction *fn = constants.empty()
        ? xm2v_library_new_function(_handle, name.UTF8String)
        : xm2v_library_new_function_specialized(_handle, name.UTF8String, constants.data(), (uint32_t)constants.size());
    if (!fn) fn = xm2v_library_new_extern_function(_handle, name.UTF8String);
    if (!fn) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Function not found");
        return nil;
    }
    if (error) *error = nil;
    XcmFunction *out = [[XcmFunction alloc] initWithHandle:fn device:_device library:self name:name type:MTLFunctionTypeKernel];
    if (constantValues) out->_constantValues = [constantValues copy];
    return (id<MTLFunction>)out;
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:constantValues error:&err];
    if (completionHandler) completionHandler(fn, err);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)error {
    if (!d || !d.name) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Missing function name");
        return nil;
    }
    if (XcmFunction *ciFn = xcmLookupCIKernelFunction(self, d.name)) {
        if (d.specializedName) ciFn->_name = [d.specializedName copy];
        if (error) *error = nil;
        return (id<MTLFunction>)ciFn;
    }
    if (!_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library");
        return nil;
    }
    std::vector<Xm2vConstant> constants;
    std::deque<std::string> nameStorage;
    std::deque<std::vector<uint8_t>> byteStorage;
    xcmExtractConstants(d.constantValues, constants, nameStorage, byteStorage);
    Xm2vFunction *fn = xm2v_library_new_function_with_descriptor(
        _handle,
        d.name.UTF8String,
        d.specializedName ? d.specializedName.UTF8String : nullptr,
        constants.empty() ? nullptr : constants.data(),
        (uint32_t)constants.size(),
        (uint64_t)d.options);
    if (!fn) fn = xm2v_library_new_extern_function(_handle, d.name.UTF8String);
    if (!fn) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFunctionNotFound, "Function not found");
        return nil;
    }
    if (error) *error = nil;
    XcmFunction *out = [[XcmFunction alloc] initWithHandle:fn device:_device library:self name:d.name type:MTLFunctionTypeKernel];
    if (d.specializedName) out->_name = [d.specializedName copy];
    if (d.constantValues) out->_constantValues = [d.constantValues copy];
    return (id<MTLFunction>)out;
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d
                completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithDescriptor:d error:&err];
    if (completionHandler) completionHandler(fn, err);
}
@end

/* ======================== Pipelines & States ======================== */

@interface XcmComputePipeline : XcmObject {
@public
    Xm2vComputePipeline *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vComputePipeline *)h device:(id)dev;
@end

@implementation XcmComputePipeline
- (instancetype)initWithHandle:(Xm2vComputePipeline *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_compute_pipeline_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _handle ? (NSUInteger)xm2v_compute_pipeline_max_threads(_handle) : 64; }
- (NSUInteger)threadExecutionWidth { return _handle ? (NSUInteger)xm2v_compute_pipeline_thread_width(_handle) : 4; }
- (NSUInteger)staticThreadgroupMemoryLength { return _handle ? (NSUInteger)xm2v_compute_pipeline_static_tg_mem(_handle) : 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@interface XcmRenderPipeline : XcmObject {
@public
    Xm2vRenderPipeline *_handle;
    id _device;
    NSString *_vName;
    NSString *_fName;
    BOOL _blendEnabled;
    uint64_t _writeMask;
}
- (instancetype)initWithHandle:(Xm2vRenderPipeline *)h device:(id)dev;
@end

@implementation XcmRenderPipeline
- (instancetype)initWithHandle:(Xm2vRenderPipeline *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_render_pipeline_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
// What Metal answers for a state that draws: these are a tile function's
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (MTLSize)requiredThreadsPerTileThreadgroup { return MTLSizeMake(0, 0, 0); }
@end

// The state of a tile function: an MTLRenderPipelineState which no draw uses, and a compute pipeline underneath
@interface XcmTilePipeline : XcmObject {
@public
    Xm2vTilePipeline *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vTilePipeline *)h device:(id)dev;
@end

@implementation XcmTilePipeline
- (instancetype)initWithHandle:(Xm2vTilePipeline *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_tile_pipeline_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return (NSUInteger)xm2v_tile_pipeline_max_threads(_handle); }
- (BOOL)threadgroupSizeMatchesTileSize { return xm2v_tile_pipeline_matches_tile_size(_handle); }
- (MTLSize)requiredThreadsPerTileThreadgroup {
    uint64_t t[3] = {};
    xm2v_tile_pipeline_required_threads(_handle, t);
    return MTLSizeMake(t[0], t[1], t[2]);
}
// It has no such stages. (The shim's stub for a missing method returns a word, which is no MTLSize.)
- (MTLSize)requiredThreadsPerObjectThreadgroup { return MTLSizeMake(0, 0, 0); }
- (MTLSize)requiredThreadsPerMeshThreadgroup { return MTLSizeMake(0, 0, 0); }
- (NSUInteger)imageblockSampleLength {
    uint64_t n = xm2v_tile_pipeline_imageblock_sample_length(_handle);
    if (!n) fprintf(stderr, "XCM imageblockSampleLength FAILED: %s\n", xm2v_last_error());
    return (NSUInteger)n;
}
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d {
    uint64_t n = xm2v_tile_pipeline_imageblock_memory_length(_handle, d.width, d.height, d.depth);
    if (!n && d.width && d.height) fprintf(stderr, "XCM imageblockMemoryLengthForDimensions FAILED: %s\n", xm2v_last_error());
    return (NSUInteger)n;
}
@end

@interface XcmSampler : XcmObject {
@public
    Xm2vSampler *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vSampler *)h device:(id)dev;
@end
@implementation XcmSampler
- (instancetype)initWithHandle:(Xm2vSampler *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_sampler_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID {
    MTLResourceID rid = { _handle ? xm2v_sampler_gpu_resource_id(_handle) : 0 };
    return rid;
}
@end

@implementation XcmArgumentEncoder
- (instancetype)initWithHandle:(Xm2vArgumentEncoder *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_argument_encoder_release(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)encodedLength { return _handle ? (NSUInteger)xm2v_argument_encoder_encoded_length(_handle) : 0; }
- (NSUInteger)alignment { return _handle ? (NSUInteger)xm2v_argument_encoder_alignment(_handle) : 1; }
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset {
    if (!_handle) return;
    _argumentBuffer = argumentBuffer;
    Xm2vBuffer *bh = nullptr;
    NSUInteger base = 0;
    if (argumentBuffer && [argumentBuffer isKindOfClass:[XcmBuffer class]]) {
        bh = ((XcmBuffer *)argumentBuffer)->_handle;
        base = ((XcmBuffer *)argumentBuffer)->_heapOffset;
    }
    if (!xm2v_argument_encoder_set_argument_buffer(_handle, bh, base + offset) && xcmTraceOn())
        fprintf(stderr, "XCM argEnc setArgumentBuffer:offset:%lu FAILED: %s\n", (unsigned long)offset, xm2v_last_error());
}
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement {
    if (!_handle) return;
    _argumentBuffer = argumentBuffer;
    Xm2vBuffer *bh = nullptr;
    NSUInteger base = 0;
    if (argumentBuffer && [argumentBuffer isKindOfClass:[XcmBuffer class]]) {
        bh = ((XcmBuffer *)argumentBuffer)->_handle;
        base = ((XcmBuffer *)argumentBuffer)->_heapOffset;
    }
    if (!xm2v_argument_encoder_set_argument_buffer_array_element(_handle, bh, base + startOffset, arrayElement) && xcmTraceOn())
        fprintf(stderr, "XCM argEnc setArgumentBuffer:startOffset:%lu:arrayElement:%lu FAILED: %s\n",
                (unsigned long)startOffset, (unsigned long)arrayElement, xm2v_last_error());
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vBuffer *bh = nullptr;
    NSUInteger base = 0;
    if (buffer && [buffer isKindOfClass:[XcmBuffer class]]) {
        bh = ((XcmBuffer *)buffer)->_handle;
        base = ((XcmBuffer *)buffer)->_heapOffset;
    }
    xm2v_argument_encoder_set_buffer(_handle, bh, base + offset, (uint32_t)index);
}
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)texture;
        [xt syncFromIOSurfaceIfNeeded];
        th = xt->_handle;
    }
    xm2v_argument_encoder_set_texture(_handle, th, (uint32_t)index);
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = (sampler && [sampler isKindOfClass:[XcmSampler class]]) ? ((XcmSampler *)sampler)->_handle : nullptr;
    xm2v_argument_encoder_set_sampler(_handle, sh, (uint32_t)index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vComputePipeline *ph = (pipeline && [pipeline isKindOfClass:[XcmComputePipeline class]]) ? ((XcmComputePipeline *)pipeline)->_handle : nullptr;
    xm2v_argument_encoder_set_compute_pipeline(_handle, ph, (uint32_t)index);
}
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setComputePipelineState:pipelines[i] atIndex:range.location + i];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vRenderPipeline *ph = (pipeline && [pipeline isKindOfClass:[XcmRenderPipeline class]]) ? ((XcmRenderPipeline *)pipeline)->_handle : nullptr;
    xm2v_argument_encoder_set_render_pipeline(_handle, ph, (uint32_t)index);
}
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> *)pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setRenderPipelineState:pipelines[i] atIndex:range.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)index {
    return _handle ? xm2v_argument_encoder_constant_data(_handle, (uint32_t)index) : nullptr;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    if (!_handle) return nil;
    Xm2vArgumentEncoder *nested = xm2v_argument_encoder_new_nested(_handle, (uint32_t)index);
    return nested ? (id<MTLArgumentEncoder>)[[XcmArgumentEncoder alloc] initWithHandle:nested device:_device] : nil;
}
@end

@interface XcmDepthStencil : XcmObject {
@public
    Xm2vDepthStencil *_handle;
    id _device;
    BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
}
- (instancetype)initWithHandle:(Xm2vDepthStencil *)h device:(id)dev;
@end
@implementation XcmDepthStencil
- (instancetype)initWithHandle:(Xm2vDepthStencil *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_depth_stencil_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (BOOL)readsDepth { return _readsDepth; }
- (BOOL)writesDepth { return _writesDepth; }
- (BOOL)readsStencil { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{}; }   // argument buffers of depth-stencil states are not built
@end

@interface XcmEvent : XcmObject {
@public
    Xm2vEvent *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vEvent *)h device:(id)dev;
@end
@implementation XcmEvent
- (instancetype)initWithHandle:(Xm2vEvent *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_event_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
@end

@interface XcmSharedEventHandle : NSObject {
@public
    Xm2vSharedEventHandle *_handle;
    NSString *_label;
}
- (instancetype)initWithHandle:(Xm2vSharedEventHandle *)h label:(NSString *)label;
@end

@implementation XcmSharedEventHandle
- (instancetype)initWithHandle:(Xm2vSharedEventHandle *)h label:(NSString *)label {
    if ((self = [super init])) { _handle = h; _label = [label copy]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_shared_event_handle_release(_handle); _handle = nullptr; } }
- (NSString *)label { return _label; }
@end

static void xcmFinishFallbackCopies(XcmCommandBuffer *cb);
static BOOL xcmFallbackCopiesDone(XcmCommandBuffer *cb);

// The GPU signals an event when its own work is done. What it wrote to memory that is copied (-[XcmBuffer
// mirrorsHostMemory]) is then still on its way to the app, which may read it as soon as it sees the value: whoever asks
// for the value first finishes the copies of the command buffers that ran before the signal.
@interface XcmSharedEvent : XcmObject {
@public
    Xm2vSharedEvent *_handle;
    id _device;
    NSMutableArray<NSArray *> *_copiesOwed;   // [value, command buffers]
}
- (instancetype)initWithHandle:(Xm2vSharedEvent *)h device:(id)dev;
- (void)oweCopiesOf:(NSArray<XcmCommandBuffer *> *)buffers atValue:(uint64_t)value;
- (void)finishCopiesUpTo:(uint64_t)value;
@end

static void xcmSharedEventNotified(void *context, uint64_t value) {
    NSArray *job = (__bridge_transfer NSArray *)context;
    id<MTLSharedEvent> event = job[0];
    dispatch_queue_t queue = job[1];
    MTLSharedEventNotificationBlock block = job[2];
    dispatch_async(queue, ^{
        [(XcmSharedEvent *)event finishCopiesUpTo:value];
        block(event, value);
    });
}

@implementation XcmSharedEvent
- (instancetype)initWithHandle:(Xm2vSharedEvent *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_shared_event_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)oweCopiesOf:(NSArray<XcmCommandBuffer *> *)buffers atValue:(uint64_t)value {
    @synchronized(self) {
        if (!_copiesOwed) _copiesOwed = [NSMutableArray array];
        // Those the completion thread has done meanwhile: an event only the GPU waits for would collect them
        [_copiesOwed filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSArray *owed, NSDictionary *) {
            for (XcmCommandBuffer *cb in owed[1]) if (!xcmFallbackCopiesDone(cb)) return YES;
            return NO;
        }]];
        [_copiesOwed addObject:@[@(value), buffers]];
    }
}
- (void)finishCopiesUpTo:(uint64_t)value {
    NSArray<NSArray *> *owed = nil;
    @synchronized(self) { owed = _copiesOwed.count ? [_copiesOwed copy] : nil; }
    for (NSArray *o in owed) {
        if ([o[0] unsignedLongLongValue] > value) continue;
        for (XcmCommandBuffer *cb in o[1]) xcmFinishFallbackCopies(cb);
        @synchronized(self) { [_copiesOwed removeObjectIdenticalTo:o]; }
    }
}
- (uint64_t)signaledValue {
    const uint64_t value = _handle ? xm2v_shared_event_signaled_value(_handle) : 0;
    [self finishCopiesUpTo:value];
    return value;
}
- (void)setSignaledValue:(uint64_t)value {
    if (_handle) xm2v_shared_event_set_signaled_value(_handle, value);
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    if (!_handle || !xm2v_shared_event_wait_until(_handle, value, milliseconds)) return NO;
    [self finishCopiesUpTo:value];
    return YES;
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    if (!_handle || !block) return;
    dispatch_queue_t queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    NSArray *job = @[self, queue, [block copy]];
    void *ctx = (__bridge_retained void *)job;
    if (!xm2v_shared_event_notify(_handle, value, xcmSharedEventNotified, ctx)) {
        (void)(__bridge_transfer NSArray *)ctx;
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: shared event notifyListener failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (MTLSharedEventHandle *)newSharedEventHandle {
    if (!_handle) return nil;
    Xm2vSharedEventHandle *h = xm2v_shared_event_new_handle(_handle);
    return h ? (MTLSharedEventHandle *)[[XcmSharedEventHandle alloc] initWithHandle:h label:self.label] : nil;
}
@end

@interface XcmFence : XcmObject {
@public
    Xm2vFence *_handle;
    id _device;
}
- (instancetype)initWithHandle:(Xm2vFence *)h device:(id)dev;
@end
@implementation XcmFence
- (instancetype)initWithHandle:(Xm2vFence *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_fence_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
@end

@interface XcmHeap : XcmObject {
@public
    id _device;
    NSUInteger _size;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLHeapType _type;
    MTLPurgeableState _purgeable;
    XcmBuffer *_backing;
    Xm2vSparseHeap *_sparse;   // of a MTLHeapTypeSparse heap: its memory, whose tiles its textures map
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc;
- (instancetype)initWithSparse:(Xm2vSparseHeap *)sparse device:(id)dev descriptor:(MTLHeapDescriptor *)desc;
@end

static void xcmLogNoTexture(const char *what, MTLTextureDescriptor *desc, const char *why) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 20) return;
    os_log_error(OS_LOG_DEFAULT,
                 "XnuCpuMetal: %{public}s failed (fmt=%lu type=%lu %lux%lux%lu mip=%lu samp=%lu arr=%lu usage=0x%lx): %{public}s",
                 what, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                 (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                 (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount,
                 (unsigned long)desc.arrayLength, (unsigned long)desc.usage, why);
}

static id xcmNewSparseTexture(XcmHeap *heap, MTLTextureDescriptor *desc) NS_RETURNS_RETAINED;   // with the device, below

@implementation XcmHeap
- (instancetype)initWithDevice:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    if ((self = [super init])) {
        _device = dev;
        _size = desc.size;
        _storageMode = desc.storageMode;
        _cpuCacheMode = desc.cpuCacheMode;
        _hazardTrackingMode = desc.hazardTrackingMode;
        _type = desc.type;
        _purgeable = MTLPurgeableStateNonVolatile;
    }
    return self;
}
// A sparse heap's memory is the GPU's alone, whatever the descriptor asks, and untracked unless it asks for tracking
- (instancetype)initWithSparse:(Xm2vSparseHeap *)sparse device:(id)dev descriptor:(MTLHeapDescriptor *)desc {
    if ((self = [self initWithDevice:dev descriptor:desc])) {
        _sparse = sparse;
        _size = xm2v_sparse_heap_size(sparse);
        _storageMode = MTLStorageModePrivate;
        if (_hazardTrackingMode == MTLHazardTrackingModeDefault) _hazardTrackingMode = MTLHazardTrackingModeUntracked;
    }
    return self;
}
- (void)dealloc { if (_sparse) { xm2v_sparse_heap_release(_sparse); _sparse = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (NSUInteger)size { return _size; }
- (NSUInteger)allocatedSize { return _size; }
- (NSUInteger)usedSize { return _sparse ? xm2v_sparse_heap_used_size(_sparse) : 0; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions {
    return ((MTLResourceOptions)_storageMode << MTLResourceStorageModeShift) |
           ((MTLResourceOptions)_cpuCacheMode << MTLResourceCPUCacheModeShift) |
           ((MTLResourceOptions)_hazardTrackingMode << MTLResourceHazardTrackingModeShift);
}
- (MTLHeapType)type { return _type; }
- (NSUInteger)protectionOptions { return 0; }
// Any free tile will do for any other, so a sparse heap has no fragments
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { (void)alignment; return _size - self.usedSize; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    MTLPurgeableState prev = _purgeable;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    return prev;
}
- (BOOL)refusesBuffer:(NSUInteger)length {
    if (_sparse) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newBufferWithLength:%lu: a sparse heap makes no buffers", (unsigned long)length);
    return _sparse != nullptr;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if ([self refusesBuffer:length]) return nil;
    return [_device newBufferWithLength:length options:options];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if ([self refusesBuffer:length]) return nil;
    if (offset + length > _size || offset + length < offset) {
        return nil;
    }
    @synchronized(self) {
        if (!_backing) {
            MTLResourceOptions bopts = self.resourceOptions;
            _backing = (XcmBuffer *)[_device newBufferWithLength:_size options:bopts];
        }
    }
    if (!_backing || ![_backing isKindOfClass:[XcmBuffer class]]) {
        return [_device newBufferWithLength:length options:options];
    }
    return (id<MTLBuffer>)[[XcmBuffer alloc] initWithHeap:self backing:_backing offset:offset length:length options:options];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return _sparse ? xcmNewSparseTexture(self, desc) : [_device newTextureWithDescriptor:desc];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (_sparse) {
        if (desc) xcmLogNoTexture("newTextureWithDescriptor:offset:", desc, "a sparse heap places no textures");
        return nil;
    }
    return [_device newTextureWithDescriptor:desc];
}
@end

// A residency set. Every Vulkan allocation is resident from when it is made to when it is freed, so there is nothing to
// ask of the GPU: it keeps what the app adds alive and answers for it. Additions and removals count from -commit on.
@interface XcmResidencySet : XcmObject {
@public
    id _device;
    NSMutableSet *_pending, *_committed;
}
- (instancetype)initWithDevice:(id)dev label:(NSString *)label capacity:(NSUInteger)capacity;
@end

@implementation XcmResidencySet
- (instancetype)initWithDevice:(id)dev label:(NSString *)label capacity:(NSUInteger)capacity {
    if ((self = [super init])) {
        _device = dev;
        self.label = label;
        _pending = [NSMutableSet setWithCapacity:capacity];
        _committed = [NSMutableSet setWithCapacity:capacity];
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (void)requestResidency {}
- (void)endResidency {}
- (void)addAllocation:(id<MTLAllocation>)allocation {
    if (allocation) @synchronized(self) { [_pending addObject:allocation]; }
}
- (void)addAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self addAllocation:allocations[i]];
}
- (void)removeAllocation:(id<MTLAllocation>)allocation {
    if (allocation) @synchronized(self) { [_pending removeObject:allocation]; }
}
- (void)removeAllocations:(const id<MTLAllocation> *)allocations count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) [self removeAllocation:allocations[i]];
}
- (void)removeAllAllocations { @synchronized(self) { [_pending removeAllObjects]; } }
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation {
    @synchronized(self) { return allocation && [_pending containsObject:allocation]; }
}
- (NSArray *)allAllocations { @synchronized(self) { return _pending.allObjects; } }
- (NSUInteger)allocationCount { @synchronized(self) { return _pending.count; } }
- (uint64_t)allocatedSize {
    uint64_t size = 0;
    @synchronized(self) { for (id<MTLAllocation> a in _committed) size += a.allocatedSize; }
    return size;
}
- (void)commit { @synchronized(self) { [_committed setSet:_pending]; } }
@end

/* ======================== Forward declaration for CommandBuffer ======================== */

// The place of a command buffer in its queue's order, from -enqueue (or a commit behind one that has only been enqueued)
@interface XcmOrderSlot : NSObject {
@public
    XcmCommandBuffer *_ready;   // committed, and waiting for those before it
    BOOL _abandoned;            // released without a commit: nothing to wait for
}
@end
@implementation XcmOrderSlot
@end

@interface XcmCommandBuffer : XcmObject {
@public
    Xm2vCommandBuffer *_handle;
    id _device;
    id _queue;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    NSMutableArray<XcmTexture *> *_dirtyIOSurfaceTextures;
    NSMutableArray<XcmBuffer *> *_dirtyFallbackBuffers;
    NSMutableArray *_retainedResources;
    dispatch_group_t _handlersGroup;
    pthread_t _handlersThread;
    BOOL _committed;
    BOOL _handlersFired;
    BOOL _iosurfaceFlushed;
    BOOL _retainedReleased;
    BOOL _displayOnly;   // every surface it draws is a framebuffer the display waits for by itself (-[XcmTexture displayFenced])
    BOOL _drewSurfaces;  // it draws IOSurfaces (set at the commit)
    std::atomic<bool> _refused;   // the runtime took the commit back: it ends with an error, not submitted
    NSString *_refusal;           // its text, set before _refused
    NSString *_encodeError;       // the first call encoded in it that the device cannot do: it is not submitted
    NSMutableArray *_signals;     // the shared events it signals as it ends, each with its value
    NSUInteger _signalsBeforeWait;   // how many of them come before a wait for an event in it
    XcmOrderSlot *_slot;          // under gOrderLock
    std::atomic<bool> _held;      // committed by the app, not yet given to the runtime (_slot)
    NSMutableArray *_usedSurfaces;   // video frames it reads, in use from the commit to its end
    BOOL _pacingOpen;             // reported to FramePacing (the Metal performance HUD) as created, not yet as completed
    NSUInteger _protectionOptions;
    BOOL _ordered, _ended, _delivered;   // has handlers and is in its queue's _undelivered; its work is done; they have run.
                                         // Under the queue's _deliveryLock
}
- (instancetype)initWithHandle:(Xm2vCommandBuffer *)h device:(id)dev queue:(id)q;
- (void)markDirtyIOSurfaceTexture:(XcmTexture *)tex;
- (void)markDirtyFallbackBuffer:(XcmBuffer *)buf;
- (void)finishFallbackCopies;
- (void)retainResource:(id)obj;
- (void)failEncoding:(const char *)what because:(const char *)why;
- (void)_commitNow;
- (void)_deliver;
@end

static std::mutex gOrderLock;
static std::condition_variable gOrderChanged;   // a held command buffer went to the runtime
static std::mutex gCopiesLock;
static NSMutableArray<XcmCommandBuffer *> *gCopiesPending;   // committed, with GPU writes to copied memory; in commit order

/* ======================== Encoders ======================== */

@interface XcmComputeEncoder : XcmObject {
@public
    Xm2vComputeEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
    id _boundBuffers[31];
}
- (instancetype)initWithHandle:(Xm2vComputeEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmComputeEncoder
- (instancetype)initWithHandle:(Xm2vComputeEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _cmdBuf = cb;
        _retained = [NSMutableArray array];
    }
    return self;
}
- (void)dealloc {
    if (_handle) { xm2v_compute_encoder_end(_handle); _handle = nullptr; }
}
- (id<MTLDevice>)device { return _device; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (!_handle || !state || ![(id)state isKindOfClass:[XcmComputePipeline class]]) return;
    [_cmdBuf retainResource:state];
    xm2v_compute_encoder_set_pipeline(_handle, ((XcmComputePipeline *)state)->_handle);
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (index < 31) _boundBuffers[index] = buffer;
    Xm2vBuffer *bh = nullptr;
    NSUInteger heapOff = 0;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        XcmBuffer *xb = (XcmBuffer *)buffer;
        [_cmdBuf retainResource:xb];
        bh = xb->_handle;
        heapOff = xb->_heapOffset;
        [_cmdBuf markDirtyFallbackBuffer:xb];
    }
    xm2v_compute_encoder_set_buffer(_handle, bh, heapOff + offset, (uint32_t)index);
}
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < 31 && _boundBuffers[index])
        [self setBuffer:_boundBuffers[index] offset:offset atIndex:index];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_handle) xm2v_compute_encoder_set_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)texture;
        [_cmdBuf retainResource:xt];
        [xt syncFromIOSurfaceIfNeeded];
        if (xt->_iosurface && (xt->_usage & MTLTextureUsageShaderWrite))
            [_cmdBuf markDirtyIOSurfaceTexture:xt];
        if (xt->_usage & MTLTextureUsageShaderWrite) [_cmdBuf markDirtyFallbackBuffer:xt->_buffer];
        th = xt->_handle;
    }
    xm2v_compute_encoder_set_texture(_handle, th, (uint32_t)index);
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_compute_encoder_set_sampler(_handle, sh, (uint32_t)index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_compute_encoder_set_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index);
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMins lodMaxClamps:(const float *)lodMaxs
               withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] lodMinClamp:lodMins[i] lodMaxClamp:lodMaxs[i] atIndex:range.location + i];
}
- (void)setStageInRegion:(MTLRegion)region {
    const uint32_t origin[3] = {(uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z};
    const uint32_t size[3] = {(uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth};
    if (_handle) xm2v_compute_encoder_set_stage_in_region(_handle, origin, size);
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_handle) xm2v_compute_encoder_set_threadgroup_memory_length(_handle, (uint32_t)length, (uint32_t)index);
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (!_handle || !resource) return;
    [_cmdBuf retainResource:resource];
    if ([resource isKindOfClass:[XcmBuffer class]]) {
        XcmBuffer *xb = (XcmBuffer *)resource;
        if (usage & MTLResourceUsageWrite)
            [_cmdBuf markDirtyFallbackBuffer:xb];
        xm2v_compute_encoder_use_buffer(_handle, xb->_handle, (uint64_t)usage);
    } else if ([resource isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)resource;
        if (usage & (MTLResourceUsageRead | MTLResourceUsageSample)) [xt syncFromIOSurfaceIfNeeded];
        if ((usage & MTLResourceUsageWrite) && xt->_iosurface) [_cmdBuf markDirtyIOSurfaceTexture:xt];
        if (usage & MTLResourceUsageWrite) [_cmdBuf markDirtyFallbackBuffer:xt->_buffer];
        xm2v_compute_encoder_use_texture(_handle, xt->_handle, (uint64_t)usage);
    }
}
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++)
        [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
// Every encoder is a serial one, whose dispatches the runtime orders by the resources they use
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { (void)scope; }
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; }
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (!_handle || ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_compute_encoder_dispatch_threadgroups_indirect(_handle, ((XcmBuffer *)indirectBuffer)->_handle,
            ((XcmBuffer *)indirectBuffer)->_heapOffset + indirectBufferOffset,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth))
        fprintf(stderr, "XCM dispatchThreadgroups(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_handle) xm2v_compute_encoder_dispatch_threadgroups(_handle,
            threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
}
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_handle) xm2v_compute_encoder_dispatch_threads(_handle,
            threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
            threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth);
}
- (void)updateFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_compute_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)waitForFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_compute_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)endEncoding {
    if (_handle) { xm2v_compute_encoder_end(_handle); _handle = nullptr; }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

@interface XcmRenderEncoder : XcmObject {
@public
    Xm2vRenderEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
    NSMutableDictionary *_vbufs, *_fbufs, *_tbufs;   // slot -> bound buffer (for set*BufferOffset:atIndex:)
    BOOL _hasPipeline;
    XcmRenderPipeline *_curPso;
    NSUInteger _visibilityBase;             // where the visibility result buffer starts in its heap's
    uint32_t _tVbufMask, _tFbufMask, _tFtexMask, _tFsampMask;
    NSUInteger _tFbytesLen;
    uint32_t _tFbytesSlot;
    uint8_t _tFbytesHead[16];
    BOOL _tHasVp, _tHasScissor;
    MTLViewport _tVp;
    MTLScissorRect _tScissor;
}
- (instancetype)initWithHandle:(Xm2vRenderEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmRenderEncoder
- (instancetype)initWithHandle:(Xm2vRenderEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) { _handle = h; _device = dev; _cmdBuf = cb; _retained = [NSMutableArray array]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_render_encoder_end(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipelineState {
    if (!_handle) return;
    if ([(id)pipelineState isKindOfClass:[XcmTilePipeline class]]) {
        [_cmdBuf retainResource:pipelineState];
        if (!xm2v_render_encoder_set_tile_pipeline(_handle, ((XcmTilePipeline *)pipelineState)->_handle))
            fprintf(stderr, "XCM setRenderPipelineState(tile) FAILED: %s\n", xm2v_last_error());
        return;
    }
    if (!pipelineState || ![pipelineState isKindOfClass:[XcmRenderPipeline class]] || !((XcmRenderPipeline *)pipelineState)->_handle) {
        _hasPipeline = NO;
        _curPso = nil;
        return;
    }
    _hasPipeline = YES;
    _curPso = (XcmRenderPipeline *)pipelineState;
    [_cmdBuf retainResource:pipelineState];
    bool ok = xm2v_render_encoder_set_pipeline(_handle, _curPso->_handle);
    if (!ok) fprintf(stderr, "XCM setRenderPipelineState FAILED: %s\n", xm2v_last_error());
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)depthStencilState {
    if (!_handle) return;
    Xm2vDepthStencil *h = nullptr;
    if (depthStencilState && [(id)depthStencilState isKindOfClass:[XcmDepthStencil class]]) {
        [_cmdBuf retainResource:depthStencilState];
        h = ((XcmDepthStencil *)depthStencilState)->_handle;
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM setDepthStencil(%p)\n", (void *)h);
    xm2v_render_encoder_set_depth_stencil(_handle, h);
}
- (void)setViewport:(MTLViewport)vp {
    if (xcmTraceOn()) { _tHasVp = YES; _tVp = vp; }
    if (_handle) xm2v_render_encoder_set_viewport(_handle, vp.originX, vp.originY, vp.width, vp.height, vp.znear, vp.zfar);
}
- (void)setScissorRect:(MTLScissorRect)r {
    if (xcmTraceOn()) { _tHasScissor = YES; _tScissor = r; }
    if (_handle) xm2v_render_encoder_set_scissor(_handle, r.x, r.y, r.width, r.height);
}
- (void)setCullMode:(MTLCullMode)cullMode {
    if (_handle) if (xcmTraceOn()) fprintf(stderr, "XCM setCullMode(%lu)\n", (unsigned long)cullMode);
    xm2v_render_encoder_set_cull_mode(_handle, (uint64_t)cullMode);
}
- (void)setFrontFacingWinding:(MTLWinding)winding {
    if (_handle) xm2v_render_encoder_set_front_facing_winding(_handle, (uint64_t)winding);
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (!_vbufs) _vbufs = [NSMutableDictionary dictionary];
    if (buffer) _vbufs[@(index)] = buffer; else [_vbufs removeObjectForKey:@(index)];
    Xm2vBuffer *bh = nullptr;
    NSUInteger heapOff = 0;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        XcmBuffer *xb = (XcmBuffer *)buffer;
        [_cmdBuf retainResource:xb];
        bh = xb->_handle;
        heapOff = xb->_heapOffset;
    }
    if (xcmTraceOn() && index < 32) { if (bh) _tVbufMask |= (1u << index); else _tVbufMask &= ~(1u << index); }
    xm2v_render_encoder_set_vertex_buffer(_handle, bh, heapOff + offset, (uint32_t)index);
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (xcmTraceOn() && index < 32) _tVbufMask |= (1u << index);
    if (_handle) xm2v_render_encoder_set_vertex_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        [_cmdBuf retainResource:texture];
        [(XcmTexture *)texture syncFromIOSurfaceIfNeeded];
        th = ((XcmTexture *)texture)->_handle;
    }
    xm2v_render_encoder_set_vertex_texture(_handle, th, (uint32_t)index);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_render_encoder_set_vertex_sampler(_handle, sh, (uint32_t)index);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (!_fbufs) _fbufs = [NSMutableDictionary dictionary];
    if (buffer) _fbufs[@(index)] = buffer; else [_fbufs removeObjectForKey:@(index)];
    Xm2vBuffer *bh = nullptr;
    NSUInteger heapOff = 0;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        XcmBuffer *xb = (XcmBuffer *)buffer;
        [_cmdBuf retainResource:xb];
        bh = xb->_handle;
        heapOff = xb->_heapOffset;
    }
    if (xcmTraceOn() && index < 32) { if (bh) _tFbufMask |= (1u << index); else _tFbufMask &= ~(1u << index); }
    if (!xm2v_render_encoder_set_fragment_buffer(_handle, bh, heapOff + offset, (uint32_t)index))
        fprintf(stderr, "XCM setFragmentBuffer(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (xcmTraceOn()) {
        if (index < 32) _tFbufMask |= (1u << index);
        _tFbytesSlot = (uint32_t)index;
        _tFbytesLen = length;
        memset(_tFbytesHead, 0, sizeof(_tFbytesHead));
        if (bytes && length) memcpy(_tFbytesHead, bytes, length < 16 ? length : 16);
    }
    if (_handle) xm2v_render_encoder_set_fragment_bytes(_handle, bytes, length, (uint32_t)index);
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        [_cmdBuf retainResource:texture];
        [(XcmTexture *)texture syncFromIOSurfaceIfNeeded];
        th = ((XcmTexture *)texture)->_handle;
    }
    if (xcmTraceOn() && index < 32) { if (th) _tFtexMask |= (1u << index); else _tFtexMask &= ~(1u << index); }
    if (!xm2v_render_encoder_set_fragment_texture(_handle, th, (uint32_t)index))
        fprintf(stderr, "XCM setFragmentTexture(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (xcmTraceOn() && index < 32) { if (sh) _tFsampMask |= (1u << index); else _tFsampMask &= ~(1u << index); }
    xm2v_render_encoder_set_fragment_sampler(_handle, sh, (uint32_t)index);
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
              samplerState:(id<MTLSamplerState>)sampler atSamplerIndex:(NSUInteger)sampIdx {
    [self setFragmentTexture:texture atIndex:texIdx];
    [self setFragmentSamplerState:sampler atIndex:sampIdx];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (xcmTraceOn() && index < 32) { if (sh) _tFsampMask |= (1u << index); else _tFsampMask &= ~(1u << index); }
    xm2v_render_encoder_set_fragment_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index);
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    xm2v_render_encoder_set_vertex_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index);
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMins
                    lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentSamplerState:samplers[i] lodMinClamp:lodMins[i] lodMaxClamp:lodMaxs[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMins
                  lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexSamplerState:samplers[i] lodMinClamp:lodMins[i] lodMaxClamp:lodMaxs[i] atIndex:range.location + i];
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
              samplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
            atSamplerIndex:(NSUInteger)sampIdx {
    [self setFragmentTexture:texture atIndex:texIdx];
    [self setFragmentSamplerState:sampler lodMinClamp:lodMin lodMaxClamp:lodMax atIndex:sampIdx];
}
- (void)setVertexTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
            samplerState:(id<MTLSamplerState>)sampler atSamplerIndex:(NSUInteger)sampIdx {
    [self setVertexTexture:texture atIndex:texIdx];
    [self setVertexSamplerState:sampler atIndex:sampIdx];
}
- (void)setVertexTexture:(id<MTLTexture>)texture atTextureIndex:(NSUInteger)texIdx
            samplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
          atSamplerIndex:(NSUInteger)sampIdx {
    [self setVertexTexture:texture atIndex:texIdx];
    [self setVertexSamplerState:sampler lodMinClamp:lodMin lodMaxClamp:lodMax atIndex:sampIdx];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id b = _vbufs[@(index)]; if (b) [self setVertexBuffer:b offset:offset atIndex:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id b = _fbufs[@(index)]; if (b) [self setFragmentBuffer:b offset:offset atIndex:index];
}
- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
// The tile stage. Its function reads and writes as a kernel does, so what is bound to it is taken for written, as in the
// compute encoder; its state stands beside the drawing one, which a draw after the dispatch still uses.
- (NSUInteger)tileWidth { return _handle ? (NSUInteger)xm2v_render_encoder_tile_width(_handle) : 0; }
- (NSUInteger)tileHeight { return _handle ? (NSUInteger)xm2v_render_encoder_tile_height(_handle) : 0; }
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_handle) return;
    if (!_tbufs) _tbufs = [NSMutableDictionary dictionary];
    if (buffer) _tbufs[@(index)] = buffer; else [_tbufs removeObjectForKey:@(index)];
    Xm2vBuffer *bh = nullptr;
    NSUInteger heapOff = 0;
    if (buffer && [(id)buffer isKindOfClass:[XcmBuffer class]]) {
        XcmBuffer *xb = (XcmBuffer *)buffer;
        [_cmdBuf retainResource:xb];
        [_cmdBuf markDirtyFallbackBuffer:xb];
        bh = xb->_handle;
        heapOff = xb->_heapOffset;
    }
    if (!xm2v_render_encoder_set_tile_buffer(_handle, bh, heapOff + offset, (uint32_t)index))
        fprintf(stderr, "XCM setTileBuffer(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    id b = _tbufs[@(index)];
    if (b) [self setTileBuffer:b offset:offset atIndex:index];
    else fprintf(stderr, "XCM setTileBufferOffset(%lu) FAILED: no buffer is bound there\n", (unsigned long)index);
}
- (void)setTileBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTileBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_handle) return;
    [_tbufs removeObjectForKey:@(index)];
    if (!xm2v_render_encoder_set_tile_bytes(_handle, bytes, length, (uint32_t)index))
        fprintf(stderr, "XCM setTileBytes(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vTexture *th = nullptr;
    if (texture && [texture isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)texture;
        [_cmdBuf retainResource:xt];
        [xt syncFromIOSurfaceIfNeeded];
        if (xt->_usage & MTLTextureUsageShaderWrite) {
            if (xt->_iosurface) [_cmdBuf markDirtyIOSurfaceTexture:xt];
            [_cmdBuf markDirtyFallbackBuffer:xt->_buffer];
        }
        th = xt->_handle;
    }
    if (!xm2v_render_encoder_set_tile_texture(_handle, th, (uint32_t)index))
        fprintf(stderr, "XCM setTileTexture(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setTileTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTileTexture:textures[i] atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (!xm2v_render_encoder_set_tile_sampler(_handle, sh, (uint32_t)index))
        fprintf(stderr, "XCM setTileSamplerState(%lu) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) [self setTileSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {
    if (!_handle) return;
    Xm2vSampler *sh = nullptr;
    if (sampler && [(id)sampler isKindOfClass:[XcmSampler class]]) {
        [_cmdBuf retainResource:sampler];
        sh = ((XcmSampler *)sampler)->_handle;
    }
    if (!xm2v_render_encoder_set_tile_sampler_lod(_handle, sh, lodMin, lodMax, (uint32_t)index))
        fprintf(stderr, "XCM setTileSamplerState(%lu, lod) FAILED: %s\n", (unsigned long)index, xm2v_last_error());
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMins
                lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileSamplerState:samplers[i] lodMinClamp:lodMins[i] lodMaxClamp:lodMaxs[i] atIndex:range.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_handle && !xm2v_render_encoder_set_threadgroup_memory_length(_handle, length, offset, (uint32_t)index))
        fprintf(stderr, "XCM setThreadgroupMemoryLength(%lu, %lu, %lu) FAILED: %s\n", (unsigned long)length,
                (unsigned long)offset, (unsigned long)index, xm2v_last_error());
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    if (_handle && !xm2v_render_encoder_dispatch_threads_per_tile(_handle, threadsPerTile.width, threadsPerTile.height, threadsPerTile.depth))
        fprintf(stderr, "XCM dispatchThreadsPerTile(%lu, %lu, %lu) FAILED: %s\n", (unsigned long)threadsPerTile.width,
                (unsigned long)threadsPerTile.height, (unsigned long)threadsPerTile.depth, xm2v_last_error());
}
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (count == 1) { [self setViewport:viewports[0]]; return; }
    static_assert(sizeof(MTLViewport) == sizeof(Xm2vViewport), "MTLViewport is six doubles");
    if (_handle && !xm2v_render_encoder_set_viewports(_handle, (const Xm2vViewport *)viewports, count))
        fprintf(stderr, "XCM setViewports(%lu) FAILED: %s\n", (unsigned long)count, xm2v_last_error());
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (count == 1) { [self setScissorRect:rects[0]]; return; }
    static_assert(sizeof(MTLScissorRect) == sizeof(Xm2vScissorRect), "MTLScissorRect is four words");
    if (_handle && !xm2v_render_encoder_set_scissor_rects(_handle, (const Xm2vScissorRect *)rects, count))
        fprintf(stderr, "XCM setScissorRects(%lu) FAILED: %s\n", (unsigned long)count, xm2v_last_error());
}
// State the CPU backend keeps at its defaults (fill, clip, bias, blend constant, stencil reference) and residency hints.
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    if (_handle && !xm2v_render_encoder_set_triangle_fill_mode(_handle, (uint64_t)mode))
        fprintf(stderr, "XCM setTriangleFillMode(%lu) FAILED: %s\n", (unsigned long)mode, xm2v_last_error());
}
- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    if (_handle && !xm2v_render_encoder_set_depth_clip_mode(_handle, (uint64_t)mode))
        fprintf(stderr, "XCM setDepthClipMode(%lu) FAILED: %s\n", (unsigned long)mode, xm2v_last_error());
}
- (void)setDepthBias:(float)b slopeScale:(float)s clamp:(float)c {
    if (_handle && !xm2v_render_encoder_set_depth_bias(_handle, b, s, c))
        fprintf(stderr, "XCM setDepthBias FAILED: %s\n", xm2v_last_error());
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    if (_handle && !xm2v_render_encoder_set_color_store_action(_handle, (uint64_t)action, index))
        fprintf(stderr, "XCM setColorStoreAction(%lu, %lu) FAILED: %s\n", (unsigned long)action, (unsigned long)index, xm2v_last_error());
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    if (_handle && !xm2v_render_encoder_set_depth_store_action(_handle, (uint64_t)action))
        fprintf(stderr, "XCM setDepthStoreAction(%lu) FAILED: %s\n", (unsigned long)action, xm2v_last_error());
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    if (_handle && !xm2v_render_encoder_set_stencil_store_action(_handle, (uint64_t)action))
        fprintf(stderr, "XCM setStencilStoreAction(%lu) FAILED: %s\n", (unsigned long)action, xm2v_last_error());
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!_handle || !_hasPipeline || ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_render_encoder_draw_primitives_indirect(_handle, (uint64_t)primitiveType, ((XcmBuffer *)indirectBuffer)->_handle,
                                                      ((XcmBuffer *)indirectBuffer)->_heapOffset + indirectBufferOffset))
        fprintf(stderr, "XCM drawPrimitives(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!_handle || !_hasPipeline || ![(id)indexBuffer isKindOfClass:[XcmBuffer class]] ||
        ![(id)indirectBuffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:indexBuffer]; [_cmdBuf retainResource:indirectBuffer];
    if (!xm2v_render_encoder_draw_indexed_primitives_indirect(_handle, (uint64_t)primitiveType, (uint64_t)indexType,
            ((XcmBuffer *)indexBuffer)->_handle, ((XcmBuffer *)indexBuffer)->_heapOffset + indexBufferOffset,
            ((XcmBuffer *)indirectBuffer)->_handle, ((XcmBuffer *)indirectBuffer)->_heapOffset + indirectBufferOffset))
        fprintf(stderr, "XCM drawIndexedPrimitives(indirect) FAILED: %s\n", xm2v_last_error());
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (_handle) xm2v_render_encoder_set_blend_color(_handle, r, g, b, a);
}
- (void)setStencilReferenceValue:(uint32_t)v {
    if (_handle) xm2v_render_encoder_set_stencil_reference_values(_handle, v, v);
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    if (_handle) xm2v_render_encoder_set_stencil_reference_values(_handle, f, b);
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (_handle && !xm2v_render_encoder_set_visibility_result_mode(_handle, (uint64_t)mode, _visibilityBase + offset))
        fprintf(stderr, "XCM setVisibilityResultMode(%lu, %lu) FAILED: %s\n", (unsigned long)mode, (unsigned long)offset, xm2v_last_error());
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {
    if (!_handle || !r) return;
    [_cmdBuf retainResource:r];
    if ([r isKindOfClass:[XcmBuffer class]]) {
        // A write by a vertex or fragment function reaches copied memory only when the app announces it here; to take
        // every buffer bound to a draw for written would make each frame wait for the one before.
        if (u & MTLResourceUsageWrite) [_cmdBuf markDirtyFallbackBuffer:(XcmBuffer *)r];
        xm2v_render_encoder_use_buffer(_handle, ((XcmBuffer *)r)->_handle, (uint64_t)u, (uint64_t)st);
    } else if ([r isKindOfClass:[XcmTexture class]]) {
        XcmTexture *xt = (XcmTexture *)r;
        if (u & (MTLResourceUsageRead | MTLResourceUsageSample)) [xt syncFromIOSurfaceIfNeeded];
        if ((u & MTLResourceUsageWrite) && xt->_iosurface) [_cmdBuf markDirtyIOSurfaceTexture:xt];
        if (u & MTLResourceUsageWrite) [_cmdBuf markDirtyFallbackBuffer:xt->_buffer];
        xm2v_render_encoder_use_texture(_handle, xt->_handle, (uint64_t)u, (uint64_t)st);
    }
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    [self useResource:r usage:u stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useResources:(const id<MTLResource> *)r count:(NSUInteger)n usage:(MTLResourceUsage)u stages:(MTLRenderStages)st {
    for (NSUInteger i = 0; i < n; i++) [self useResource:r[i] usage:u stages:st];
}
- (void)useResources:(const id<MTLResource> *)r count:(NSUInteger)n usage:(MTLResourceUsage)u {
    [self useResources:r count:n usage:u stages:(MTLRenderStageVertex | MTLRenderStageFragment)];
}
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)st { (void)h; (void)st; }
- (void)useHeaps:(const id<MTLHeap> *)h count:(NSUInteger)n { (void)h; (void)n; }
- (void)useHeaps:(const id<MTLHeap> *)h count:(NSUInteger)n stages:(MTLRenderStages)st { (void)h; (void)n; (void)st; }
- (void)textureBarrier {}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)resources; (void)count; (void)after; (void)before;
}
- (void)_traceDraw:(const char *)kind prim:(MTLPrimitiveType)prim start:(NSUInteger)start count:(NSUInteger)count inst:(NSUInteger)inst {
    if (!xcmTraceOn()) return;
    char fbHex[40] = "-";
    if (_tFbytesLen > 0) {
        size_t n = _tFbytesLen < 16 ? _tFbytesLen : 16;
        char *p = fbHex;
        for (size_t i = 0; i < n; i++) p += snprintf(p, 4, "%02x", _tFbytesHead[i]);
    }
    fprintf(stderr, "XCM %s(prim=%lu start=%lu cnt=%lu inst=%lu pso=%s/%s blend=%d mask=0x%llx vb=0x%x fb=0x%x ft=0x%x fs=0x%x fbytes[%u]=%lu:%s vp=%.0f,%.0f,%.0fx%.0f sc=%lu,%lu,%lux%lu)\n",
            kind, (unsigned long)prim, (unsigned long)start, (unsigned long)count, (unsigned long)inst,
            _curPso && _curPso->_vName ? _curPso->_vName.UTF8String : "?",
            _curPso && _curPso->_fName ? _curPso->_fName.UTF8String : "?",
            _curPso ? (int)_curPso->_blendEnabled : -1,
            _curPso ? (unsigned long long)_curPso->_writeMask : 0ull,
            _tVbufMask, _tFbufMask, _tFtexMask, _tFsampMask,
            _tFbytesSlot, (unsigned long)_tFbytesLen, fbHex,
            _tHasVp ? _tVp.originX : -1.0, _tHasVp ? _tVp.originY : -1.0,
            _tHasVp ? _tVp.width : 0.0, _tHasVp ? _tVp.height : 0.0,
            _tHasScissor ? (unsigned long)_tScissor.x : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.y : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.width : 0ul,
            _tHasScissor ? (unsigned long)_tScissor.height : 0ul);
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_handle && _hasPipeline) {
        [self _traceDraw:"draw" prim:primitiveType start:vertexStart count:vertexCount inst:instanceCount];
        bool ok = xm2v_render_encoder_draw_primitives(_handle, (uint64_t)primitiveType, vertexStart, vertexCount, instanceCount, baseInstance);
        if (!ok) fprintf(stderr, "XCM drawPrimitives FAILED: %s\n", xm2v_last_error());
    }
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    if (!_handle || !_hasPipeline || !indexBuffer || ![(id)indexBuffer isKindOfClass:[XcmBuffer class]]) return;
    [self _traceDraw:"drawIdx" prim:primitiveType start:indexBufferOffset count:indexCount inst:instanceCount];
    [_cmdBuf retainResource:indexBuffer];
    bool ok = xm2v_render_encoder_draw_indexed_primitives(_handle, (uint64_t)primitiveType, indexCount, (uint64_t)indexType,
        ((XcmBuffer *)indexBuffer)->_handle, ((XcmBuffer *)indexBuffer)->_heapOffset + indexBufferOffset, instanceCount, baseVertex, baseInstance);
    if (!ok) fprintf(stderr, "XCM drawIndexedPrimitives FAILED: %s\n", xm2v_last_error());
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount baseVertex:0 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:instanceCount baseInstance:0];
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_render_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle, (uint64_t)stages);
}
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_render_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle, (uint64_t)stages);
}
- (void)endEncoding {
    if (_handle) {
        bool ok = xm2v_render_encoder_end(_handle);
        if (!ok) fprintf(stderr, "XCM render endEncoding FAILED: %s\n", xm2v_last_error());
        _handle = nullptr;
    }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

@interface XcmBlitEncoder : XcmObject {
@public
    Xm2vBlitEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
    NSMutableArray *_retained;
}
- (instancetype)initWithHandle:(Xm2vBlitEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

@implementation XcmBlitEncoder
- (instancetype)initWithHandle:(Xm2vBlitEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) { _handle = h; _device = dev; _cmdBuf = cb; _retained = [NSMutableArray array]; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_blit_encoder_end(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff size:(NSUInteger)size {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmBuffer class]] || ![(id)dst isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    XcmBuffer *xd = (XcmBuffer *)dst;
    [_cmdBuf markDirtyFallbackBuffer:xd];
    xm2v_blit_encoder_copy_buffer_to_buffer(_handle, ((XcmBuffer *)src)->_handle, ((XcmBuffer *)src)->_heapOffset + srcOff,
                                            xd->_handle, xd->_heapOffset + dstOff, size);
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:sz toTexture:dst
        destinationSlice:slice destinationLevel:level destinationOrigin:origin options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
               options:(MTLBlitOption)options {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmBuffer class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    [_cmdBuf markDirtyFallbackBuffer:((XcmTexture *)dst)->_buffer];
    xm2v_blit_encoder_copy_buffer_to_texture(_handle, ((XcmBuffer *)src)->_handle, ((XcmBuffer *)src)->_heapOffset + srcOff, bpr, bpi,
        sz.width, sz.height, sz.depth, ((XcmTexture *)dst)->_handle, slice, level, origin.x, origin.y, origin.z, options);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:sz toBuffer:dst
        destinationOffset:dstOff destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst
      destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    XcmBuffer *xd = (XcmBuffer *)dst;
    [_cmdBuf markDirtyFallbackBuffer:xd];
    xm2v_blit_encoder_copy_texture_to_buffer(_handle, ((XcmTexture *)src)->_handle, slice, level,
        origin.x, origin.y, origin.z, sz.width, sz.height, sz.depth, xd->_handle, xd->_heapOffset + dstOff, bpr, bpi, options);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst
       destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)do_ {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    [_cmdBuf markDirtyFallbackBuffer:((XcmTexture *)dst)->_buffer];
    xm2v_blit_encoder_copy_texture_to_texture(_handle, ((XcmTexture *)src)->_handle, ss, sl,
        so.x, so.y, so.z, sz.width, sz.height, sz.depth, ((XcmTexture *)dst)->_handle, ds, dl, do_.x, do_.y, do_.z);
}
// Source and destination of a texture copy
- (BOOL)copyTakes:(id<MTLTexture>)src to:(id<MTLTexture>)dst {
    if (!_handle || !src || !dst || ![(id)src isKindOfClass:[XcmTexture class]] || ![(id)dst isKindOfClass:[XcmTexture class]]) return NO;
    [_cmdBuf retainResource:src]; [_cmdBuf retainResource:dst];
    [(XcmTexture *)src syncFromIOSurfaceIfNeeded];
    if (((XcmTexture *)dst)->_iosurface) {
        [(XcmTexture *)dst syncFromIOSurfaceIfNeeded];   // the copy may cover a part; the write-back covers all
        [_cmdBuf markDirtyIOSurfaceTexture:(XcmTexture *)dst];
    }
    [_cmdBuf markDirtyFallbackBuffer:((XcmTexture *)dst)->_buffer];
    return YES;
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (![self copyTakes:src to:dst]) return;
    xm2v_blit_encoder_copy_texture(_handle, ((XcmTexture *)src)->_handle, ((XcmTexture *)dst)->_handle);
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    if (![self copyTakes:src to:dst]) return;
    xm2v_blit_encoder_copy_texture_slices(_handle, ((XcmTexture *)src)->_handle, ss, sl, ((XcmTexture *)dst)->_handle, ds, dl,
        sliceCount, levelCount);
}
// Hints about who reads a texture next: the contents stay what they are
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents(_handle, ((XcmTexture *)texture)->_handle, true);
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents_slice_level(_handle, ((XcmTexture *)texture)->_handle, slice, level, true);
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents(_handle, ((XcmTexture *)texture)->_handle, false);
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_optimize_contents_slice_level(_handle, ((XcmTexture *)texture)->_handle, slice, level, false);
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (!_handle || !buffer || ![(id)buffer isKindOfClass:[XcmBuffer class]]) return;
    [_cmdBuf retainResource:buffer];
    XcmBuffer *xb = (XcmBuffer *)buffer;
    [_cmdBuf markDirtyFallbackBuffer:xb];
    xm2v_blit_encoder_fill_buffer(_handle, xb->_handle, xb->_heapOffset + range.location, range.length, value);
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_generate_mipmaps(_handle, ((XcmTexture *)texture)->_handle);
}
- (void)synchronizeResource:(id<MTLResource>)resource {
    if (!_handle || !resource) return;
    [_cmdBuf retainResource:resource];
    if ([resource isKindOfClass:[XcmBuffer class]])
        xm2v_blit_encoder_synchronize_buffer(_handle, ((XcmBuffer *)resource)->_handle);
    else if ([resource isKindOfClass:[XcmTexture class]])
        xm2v_blit_encoder_synchronize_texture(_handle, ((XcmTexture *)resource)->_handle);
}
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    if (!_handle || !texture || ![(id)texture isKindOfClass:[XcmTexture class]]) return;
    [_cmdBuf retainResource:texture];
    xm2v_blit_encoder_synchronize_texture_slice_level(_handle, ((XcmTexture *)texture)->_handle, slice, level);
}
- (void)updateFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_blit_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle);
}
- (void)waitForFence:(id<MTLFence>)fence {
    if (!_handle || !fence || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    xm2v_blit_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle);
}
// Vulkan counts no accesses to a sparse texture's tiles
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)level
                           slice:(NSUInteger)slice resetCounters:(BOOL)reset
                  countersBuffer:(id<MTLBuffer>)buffer countersBufferOffset:(NSUInteger)offset {
    (void)texture; (void)region; (void)level; (void)slice; (void)reset; (void)buffer; (void)offset;
    [_cmdBuf failEncoding:"getTextureAccessCounters" because:"the device has no texture access counters"];
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)level
                             slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)level; (void)slice;
    [_cmdBuf failEncoding:"resetTextureAccessCounters" because:"the device has no texture access counters"];
}
- (void)endEncoding {
    if (_handle) { xm2v_blit_encoder_end(_handle); _handle = nullptr; }
    [_retained removeAllObjects];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

// Maps and unmaps the tiles of sparse textures, between the GPU work before it and the work after it
@interface XcmResourceStateEncoder : XcmObject <MTLResourceStateCommandEncoder> {
@public
    Xm2vResourceStateEncoder *_handle;
    id _device;
    XcmCommandBuffer *_cmdBuf;
}
- (instancetype)initWithHandle:(Xm2vResourceStateEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb;
@end

static_assert(sizeof(Xm2vRegion) == sizeof(MTLRegion) && offsetof(Xm2vRegion, width) == offsetof(MTLRegion, size), "MTLRegion's layout");
static_assert(sizeof(NSUInteger) == sizeof(uint64_t), "NSUInteger is 64 bits");

@implementation XcmResourceStateEncoder
@dynamic label;   // XcmObject's
- (instancetype)initWithHandle:(Xm2vResourceStateEncoder *)h device:(id)dev commandBuffer:(XcmCommandBuffer *)cb {
    if ((self = [super init])) { _handle = h; _device = dev; _cmdBuf = cb; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_resource_state_encoder_end(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)updateTextureMappings:(id<MTLTexture>)texture mode:(const MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions mipLevels:(const NSUInteger *)mipLevels
                       slices:(const NSUInteger *)slices numRegions:(NSUInteger)numRegions {
    if (!_handle) return;
    if (![(id)texture isKindOfClass:[XcmTexture class]]) {
        [_cmdBuf failEncoding:"updateTextureMappings" because:"no texture of this device"];
        return;
    }
    [_cmdBuf retainResource:texture];
    if (!xm2v_resource_state_encoder_update_mappings(_handle, ((XcmTexture *)texture)->_handle, mode, (const Xm2vRegion *)regions,
                                                     (const uint64_t *)mipLevels, (const uint64_t *)slices, numRegions))
        [_cmdBuf failEncoding:"updateTextureMappings" because:xm2v_last_error() ?: "?"];
}
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(const MTLSparseTextureMappingMode)mode region:(const MTLRegion)region
                    mipLevel:(const NSUInteger)mipLevel slice:(const NSUInteger)slice {
    [self updateTextureMappings:texture mode:mode regions:&region mipLevels:&mipLevel slices:&slice numRegions:1];
}
// The regions are what the GPU left in the buffer by then, and Vulkan takes a texture's mappings from the CPU
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(const MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)buffer indirectBufferOffset:(NSUInteger)offset {
    (void)texture; (void)mode; (void)buffer; (void)offset;
    [_cmdBuf failEncoding:"updateTextureMapping:mode:indirectBuffer:indirectBufferOffset:" because:"not supported"];
}
- (void)moveTextureMappingsFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice
                           sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize
                             toTexture:(id<MTLTexture>)destination destinationSlice:(NSUInteger)destinationSlice
                      destinationLevel:(NSUInteger)destinationLevel destinationOrigin:(MTLOrigin)destinationOrigin {
    (void)source; (void)sourceSlice; (void)sourceLevel; (void)sourceOrigin; (void)sourceSize;
    (void)destination; (void)destinationSlice; (void)destinationLevel; (void)destinationOrigin;
    [_cmdBuf failEncoding:"moveTextureMappingsFromTexture" because:"not supported"];
}
- (void)updateFence:(id<MTLFence>)fence {
    if (!_handle || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    if (!xm2v_resource_state_encoder_update_fence(_handle, ((XcmFence *)fence)->_handle))
        [_cmdBuf failEncoding:"updateFence" because:xm2v_last_error() ?: "?"];
}
- (void)waitForFence:(id<MTLFence>)fence {
    if (!_handle || ![(id)fence isKindOfClass:[XcmFence class]]) return;
    [_cmdBuf retainResource:fence];
    if (!xm2v_resource_state_encoder_wait_fence(_handle, ((XcmFence *)fence)->_handle))
        [_cmdBuf failEncoding:"waitForFence" because:xm2v_last_error() ?: "?"];
}
// The updates come after all the queue's earlier work already
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before { (void)after; (void)before; }
- (void)endEncoding { if (_handle) { xm2v_resource_state_encoder_end(_handle); _handle = nullptr; } }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
@end

/* ======================== CommandBuffer & Queue ======================== */

// The last two frames committed that draw only display framebuffers (-waitUntilScheduled).
static std::mutex gDisplayFrameLock;
static XcmCommandBuffer *gDisplayFrameLast, *gDisplayFramePrevious;

// FramePacing.framework counts a process's command buffers and GPU time for the Metal performance HUD (MTL_HUD_ENABLED=1).
// Metal reports its own drivers' command buffers there through four C functions, looked up where the framework is loaded.
// Times are mach_absolute_time ticks. After the OnePlus port's FramePacing.h (MIT).
struct XcmFramePacing {
    void (*created)(void *token, uint64_t time);
    void (*committed)(void *token);
    void (*scheduled)(void *token, uint64_t kernelStart, uint64_t kernelEnd);
    void (*completed)(void *token, uint64_t gpuStart, uint64_t gpuEnd);
};
static const XcmFramePacing *xcmFramePacing() {
    static XcmFramePacing hooks;
    static bool present;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!strcmp(getprogname(), "WindowServer")) return;
        hooks.created = (void (*)(void *, uint64_t))dlsym(RTLD_DEFAULT, "FPCommandBufferCreated");
        hooks.committed = (void (*)(void *))dlsym(RTLD_DEFAULT, "FPCommandBufferCommitted");
        hooks.scheduled = (void (*)(void *, uint64_t, uint64_t))dlsym(RTLD_DEFAULT, "FPCommandBufferScheduled");
        hooks.completed = (void (*)(void *, uint64_t, uint64_t))dlsym(RTLD_DEFAULT, "FPCommandBufferCompleted");
        present = hooks.created && hooks.committed && hooks.scheduled && hooks.completed;
    });
    return present ? &hooks : nullptr;
}
static uint64_t xcmMachTicks(uint64_t nanoseconds) {
    static mach_timebase_info_data_t base;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&base); });
    return (uint64_t)((unsigned __int128)nanoseconds * base.denom / base.numer);
}

static BOOL xcmCommandBufferFlushedIOSurfaces(id cmdBuf) {
    if (![cmdBuf isKindOfClass:[XcmCommandBuffer class]]) return YES;
    XcmCommandBuffer *cb = (XcmCommandBuffer *)cmdBuf;
    @synchronized(cb) { return cb->_iosurfaceFlushed; }
}

static void xcmFinishCommandBuffer(id cmdBuf) {
    if ([cmdBuf isKindOfClass:[XcmCommandBuffer class]] && [(id<MTLCommandBuffer>)cmdBuf status] >= MTLCommandBufferStatusCommitted)
        [(XcmCommandBuffer *)cmdBuf finishFallbackCopies];
}

@interface XcmQueue : XcmObject {
@public
    Xm2vQueue *_handle;
    id _device;
    NSUInteger _gpuPriority;
    NSUInteger _bgGpuPriority;
    dispatch_queue_t _submissionQueue;
    dispatch_queue_t _completionQueue;
    NSMutableArray<XcmOrderSlot *> *_order;   // enqueued and not yet with the runtime; under gOrderLock
    BOOL _committing;                         // a thread is giving the first of them to it
    std::mutex _commitLock;                   // the order of the runtime's commits is that of _undelivered
    std::mutex _deliveryLock;
    std::condition_variable _deliveredOne;
    NSMutableArray<XcmCommandBuffer *> *_undelivered;   // committed, with handlers that have not run
    pthread_t _deliverer;                     // the thread that runs handlers now
}
- (instancetype)initWithHandle:(Xm2vQueue *)h device:(id)dev;
@end

// The handlers of a queue's command buffers run one command buffer after the other, in the order of the commits, as Metal's
// do (Parallels checks). The work of several is waited for at once, each on its own thread; whichever ends, a thread that
// finds the first in line ended runs the handlers of all that have. With `last`, it runs them up to that one, also from
// within a handler of the same queue.
static void xcmDeliverInOrder(XcmQueue *q, XcmCommandBuffer *last) {
    const pthread_t me = pthread_self();
    std::unique_lock<std::mutex> lk(q->_deliveryLock);
    const BOOL nested = q->_deliverer && pthread_equal(q->_deliverer, me);
    if (nested ? !last : q->_deliverer != nullptr) return;   // the thread that is at it goes on with what has ended now
    q->_deliverer = me;
    while (!(nested && last->_delivered)) {
        XcmCommandBuffer *next = q->_undelivered.firstObject;
        if (!next || !next->_ended) break;
        [q->_undelivered removeObjectAtIndex:0];
        lk.unlock();
        @autoreleasepool { [next _deliver]; }
        lk.lock();
        next->_delivered = YES;
        q->_deliveredOne.notify_all();
    }
    if (!nested) q->_deliverer = nullptr;
}

// Gives the runtime the command buffers at the head of the queue's order that the app has committed
static void xcmCommitInOrder(XcmQueue *q) {
    for (;;) {
        XcmCommandBuffer *next = nil;
        XcmOrderSlot *head = nil;
        {
            std::lock_guard<std::mutex> lk(gOrderLock);
            if (q->_committing) return;   // that thread goes on with what is ready now
            while ((head = q->_order.firstObject) && head->_abandoned) [q->_order removeObjectAtIndex:0];
            if (!head || !head->_ready) return;
            next = head->_ready;
            head->_ready = nil;
            [q->_order removeObjectAtIndex:0];
            q->_committing = YES;
        }
        [next _commitNow];
        {
            std::lock_guard<std::mutex> lk(gOrderLock);
            q->_committing = NO;
            next->_held.store(false, std::memory_order_release);
        }
        gOrderChanged.notify_all();
    }
}
static void xcmFinishFallbackCopies(XcmCommandBuffer *cb) { [cb finishFallbackCopies]; }
static BOOL xcmFallbackCopiesDone(XcmCommandBuffer *cb) { @synchronized(cb) { return cb->_iosurfaceFlushed; } }

@implementation XcmCommandBuffer
- (instancetype)initWithHandle:(Xm2vCommandBuffer *)h device:(id)dev queue:(id)q {
    if ((self = [super init])) {
        _handle = h;
        _device = dev;
        _queue = q;
        _scheduledHandlers = [NSMutableArray array];
        _completedHandlers = [NSMutableArray array];
        _dirtyIOSurfaceTextures = [NSMutableArray array];
        _retainedResources = [NSMutableArray array];
        _handlersGroup = dispatch_group_create();
        if (const XcmFramePacing *pacing = xcmFramePacing()) {
            _pacingOpen = YES;
            pacing->created((__bridge void *)self, mach_absolute_time());
        }
    }
    return self;
}
- (void)dealloc {
    if (_slot && !_committed) {
        { std::lock_guard<std::mutex> lk(gOrderLock); _slot->_abandoned = YES; }
        xcmCommitInOrder((XcmQueue *)_queue);
    }
    if (_pacingOpen) xcmFramePacing()->completed((__bridge void *)self, 0, 0);
    [self _dropUsedSurfaces];
    if (_handle) { xm2v_command_buffer_release(_handle); _handle = nullptr; }
}
- (void)retainResource:(id)obj {
    if (!obj) return;
    @synchronized(self) {
        if (!_retainedReleased) [_retainedResources addObject:obj];
    }
}
// A void method has no other way to say that what it encodes will not happen: the command buffer ends with the error
- (void)failEncoding:(const char *)what because:(const char *)why {
    NSString *text = [NSString stringWithFormat:@"%s failed: %s", what, why];
    os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: %{public}@", text);
    @synchronized(self) { if (!_encodeError) _encodeError = text; }
}
// The GPU reads a video frame (a surface of several planes) where the decoder wrote it. Its pool takes a surface back when
// nobody uses it, and an app may drop its frame right after the commit: the use count says the frame is still read.
- (void)_useSurface:(IOSurfaceRef)surface {
    if (!surface || IOSurfaceGetPlaneCount(surface) < 2) return;
    @synchronized(self) {
        if (!_usedSurfaces) _usedSurfaces = [NSMutableArray array];
        if ([_usedSurfaces indexOfObjectIdenticalTo:(__bridge id)surface] != NSNotFound) return;
        [_usedSurfaces addObject:(__bridge id)surface];
        IOSurfaceIncrementUseCount(surface);
    }
}
- (void)_dropUsedSurfaces {
    @synchronized(self) {
        for (id surface in _usedSurfaces) IOSurfaceDecrementUseCount((__bridge IOSurfaceRef)surface);
        _usedSurfaces = nil;
    }
}
- (void)markDirtyFallbackBuffer:(XcmBuffer *)buf {
    if (!buf || ![buf mirrorsHostMemory]) return;
    @synchronized(self) {
        if (_iosurfaceFlushed) return;
        if (!_dirtyFallbackBuffers) _dirtyFallbackBuffers = [NSMutableArray array];
        if (![_dirtyFallbackBuffers containsObject:buf]) [_dirtyFallbackBuffers addObject:buf];
    }
}
- (void)markDirtyIOSurfaceTexture:(XcmTexture *)tex {
    if (!tex || !tex->_iosurface) return;
    BOOL added = NO;
    @synchronized(self) {
        if (!_iosurfaceFlushed && ![_dirtyIOSurfaceTextures containsObject:tex]) {
            [_dirtyIOSurfaceTextures addObject:tex];
            added = YES;
        }
    }
    if (added) xcmRecordIOSurfaceWriter(tex->_iosurface, self, tex);
}
- (id<MTLDevice>)device { return _device; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
// The runtime's times (kernel start and end, GPU start and end) on Metal's clock, which stands still while the system
// sleeps where the runtime's (CLOCK_MONOTONIC_RAW) goes on. Nanoseconds; 0 for one not known yet.
- (void)_times:(uint64_t[4])out {
    memset(out, 0, 4 * sizeof(uint64_t));
    if (!_handle || !xm2v_command_buffer_times(_handle, out)) return;
    const uint64_t raw = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), up = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t slept = raw > up ? raw - up : 0;
    for (int i = 0; i < 4; i++)
        if (out[i]) out[i] = out[i] > slept ? out[i] - slept : 0;
}
- (CFTimeInterval)kernelStartTime { uint64_t t[4]; [self _times:t]; return (double)t[0] * 1e-9; }
- (CFTimeInterval)kernelEndTime { uint64_t t[4]; [self _times:t]; return (double)t[1] * 1e-9; }
- (CFTimeInterval)GPUStartTime { uint64_t t[4]; [self _times:t]; return (double)t[2] * 1e-9; }
- (CFTimeInterval)GPUEndTime { uint64_t t[4]; [self _times:t]; return (double)t[3] * 1e-9; }
- (void)_reportPacingOnce {
    @synchronized(self) {
        if (!_pacingOpen) return;
        _pacingOpen = NO;
    }
    uint64_t t[4];
    [self _times:t];
    const XcmFramePacing *pacing = xcmFramePacing();
    pacing->scheduled((__bridge void *)self, xcmMachTicks(t[0]), xcmMachTicks(t[1]));
    pacing->completed((__bridge void *)self, xcmMachTicks(t[2]), xcmMachTicks(t[3]));
}
- (MTLCommandBufferStatus)status {
    if (_refused.load(std::memory_order_acquire)) return MTLCommandBufferStatusError;
    if (_held.load(std::memory_order_acquire)) return MTLCommandBufferStatusCommitted;
    return _handle ? (MTLCommandBufferStatus)xm2v_command_buffer_status(_handle) : MTLCommandBufferStatusError;
}
- (NSError *)error {
    if (self.status == MTLCommandBufferStatusError) {
        // This command buffer's own text. Not xcmError: it prefers the thread's last bridge error, which is whatever
        // call failed last on this thread (a function a library does not have, long ago), not this failure.
        char buf[512] = {};
        NSString *text = nil;
        if (_refused.load(std::memory_order_acquire)) text = _refusal;
        else if (_handle && xm2v_command_buffer_error(_handle, buf, sizeof(buf)) > 0) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: command buffer error (cb=%p): %{public}s", (__bridge void *)self, buf);
            text = [NSString stringWithUTF8String:buf];
        }
        return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                               userInfo:@{NSLocalizedDescriptionKey: text ?: @"Command buffer failed"}];
    }
    return nil;
}
// Command buffers run in the order they were enqueued, a commit enqueuing one that was not. The runtime's order is that
// of its commits: one committed before those enqueued ahead of it is held until they are.
- (void)enqueue {
    XcmQueue *q = (XcmQueue *)_queue;
    std::lock_guard<std::mutex> lk(gOrderLock);
    if (_slot || _committed || !q) return;
    _slot = [XcmOrderSlot new];
    if (!q->_order) q->_order = [NSMutableArray array];
    [q->_order addObject:_slot];
}
- (void)_waitUntilCommitted {
    if (!_held.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lk(gOrderLock);
    gOrderChanged.wait(lk, [&] { return !_held.load(std::memory_order_acquire); });
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    @synchronized(self) {
        if (!_handlersFired) [_scheduledHandlers addObject:[block copy]];
    }
}
// Metal gives each drawable a handler to call as it is presented. A drawable class of a program's own may call it
// without a check (Parallels' AsyncDrawable), so it gets one, though nothing here waits for it.
- (void)_willPresent:(id)drawable {
    SEL add = sel_registerName("addPresentScheduledHandler:");
    if ([drawable respondsToSelector:add])
        ((void (*)(id, SEL, void (^)(id<MTLDrawable>)))objc_msgSend)(drawable, add, ^(id<MTLDrawable>) {});
}
// A drawable is shown once the frame drawn into it is in its surface: the handlers run after the command buffer's
// IOSurface textures are flushed (_flushIOSurfacesOnce before _fireHandlersOnce)
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    [self _willPresent:drawable];
    [self addCompletedHandler:^(id<MTLCommandBuffer>) { [drawable present]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) return;
    [self _willPresent:drawable];
    [self addCompletedHandler:^(id<MTLCommandBuffer>) { [drawable presentAtTime:presentationTime]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (!drawable) return;
    [self _willPresent:drawable];
    [self addCompletedHandler:^(id<MTLCommandBuffer>) { [drawable presentAfterMinimumDuration:duration]; }];
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    @synchronized(self) {
        if (!_handlersFired) [_completedHandlers addObject:[block copy]];
    }
}
- (void)_flushIOSurfacesOnce {
    @synchronized(self) {
        if (_iosurfaceFlushed) return;
        _iosurfaceFlushed = YES;
        [self _dropUsedSurfaces];
        for (XcmTexture *tex in _dirtyIOSurfaceTextures) {
            [tex syncToIOSurface];
            if (_displayOnly) [tex displayWriteDone];
        }
        [_dirtyIOSurfaceTextures removeAllObjects];
        BOOL done = _handle && (MTLCommandBufferStatus)xm2v_command_buffer_status(_handle) == MTLCommandBufferStatusCompleted;
        for (XcmBuffer *buf in _dirtyFallbackBuffers) {
            if (done) [buf syncToFallbackHostMemory];
            @synchronized(buf) {
                if (buf->_pendingFallbackCB == self) buf->_pendingFallbackCB = nil;
            }
        }
        if (_dirtyFallbackBuffers.count) {
            [_dirtyFallbackBuffers removeAllObjects];
            std::lock_guard<std::mutex> lk(gCopiesLock);
            [gCopiesPending removeObjectIdenticalTo:self];
        }
    }
}
- (void)_fireHandlersOnce {
    NSArray<MTLCommandBufferHandler> *sched = nil;
    NSArray<MTLCommandBufferHandler> *comp = nil;
    NSArray *signals = nil;
    BOOL shouldRun = NO;
    @synchronized(self) {
        if (!_handlersFired) {
            _handlersFired = YES;
            sched = [_scheduledHandlers copy];
            comp = [_completedHandlers copy];
            [_scheduledHandlers removeAllObjects];
            [_completedHandlers removeAllObjects];
            // No GPU work will signal a refused command buffer's shared events, and whoever waits for one would wait
            // forever: they are signalled here (as the OPPO port does, UniXNU cba2db9).
            if (_refused.load(std::memory_order_acquire)) signals = _signals;
            _signals = nil;
            if (sched.count || comp.count || signals.count) {
                shouldRun = YES;
                _handlersThread = pthread_self();
                dispatch_group_enter(_handlersGroup);
            }
        }
    }
    if (shouldRun) {
        for (MTLCommandBufferHandler h in sched) h((id<MTLCommandBuffer>)self);
        for (NSArray *signal in signals) {
            XcmSharedEvent *event = signal[0];
            const uint64_t value = [signal[1] unsignedLongLongValue];
            if (event.signaledValue < value) event.signaledValue = value;
        }
        for (MTLCommandBufferHandler h in comp) h((id<MTLCommandBuffer>)self);
        @synchronized(self) {
            _handlersThread = nullptr;
        }
        dispatch_group_leave(_handlersGroup);
    } else {
        BOOL isSameThread = NO;
        @synchronized(self) {
            isSameThread = (_handlersThread != nullptr && pthread_equal(_handlersThread, pthread_self()) != 0);
        }
        if (!isSameThread) {
            dispatch_group_wait(_handlersGroup, DISPATCH_TIME_FOREVER);
        }
    }
}
- (void)_releaseRetainedResourcesOnce {
    NSArray *toRelease = nil;
    @synchronized(self) {
        if (_retainedReleased) return;
        _retainedReleased = YES;
        toRelease = [_retainedResources copy];
        [_retainedResources removeAllObjects];
    }
    if (toRelease.count && _handle &&
        (MTLCommandBufferStatus)xm2v_command_buffer_status(_handle) == MTLCommandBufferStatusError) {
        char ebuf[256] = {};
        if (xm2v_command_buffer_error(_handle, ebuf, sizeof(ebuf)) > 0 &&
            (strstr(ebuf, "GpuHang") || strstr(ebuf, "DeviceLost"))) {
            // Driver may still be executing in-flight draws on a parked device; keep resources alive
            // rather than running fallback deallocators or freeing backing memory under lavapipe.
            static NSMutableArray *gParkedResources;
            static dispatch_once_t once;
            dispatch_once(&once, ^{ gParkedResources = [NSMutableArray array]; });
            @synchronized(gParkedResources) { [gParkedResources addObjectsFromArray:toRelease]; }
            return;
        }
    }
    (void)toRelease;
}
// For the next command buffer's commit: the GPU's bytes are back in the app's memory. The completion handlers are left
// to their own thread; the app may hold a lock here that they take.
- (void)finishFallbackCopies {
    [self _waitUntilCommitted];
    if (_handle && !_refused.load(std::memory_order_acquire)) xm2v_command_buffer_wait_until_completed(_handle, 0);
    [self _flushIOSurfacesOnce];
}
- (void)commit {
    XcmQueue *q = (XcmQueue *)_queue;
    @synchronized(self) {
        if (_committed) return;
        _committed = YES;
    }
    BOOL inOrder = NO;   // not _held, which another thread clears once it has given this one to the runtime
    {
        std::lock_guard<std::mutex> lk(gOrderLock);
        if (q && (q->_order.count || q->_committing)) {
            if (!_slot) { _slot = [XcmOrderSlot new]; [q->_order addObject:_slot]; }
            _slot->_ready = self;
            _held.store(true, std::memory_order_release);
            inOrder = YES;
        }
    }
    if (inOrder) xcmCommitInOrder(q);
    else [self _commitNow];
}
- (void)_commitNow {
    XcmQueue *q = (XcmQueue *)_queue;
    BOOL needsWait = NO;
    NSUInteger nSched = 0, nComp = 0, nDirty = 0, nRet = 0;
    NSArray *retSnapshot = nil;
    @synchronized(self) {
        nSched = _scheduledHandlers.count;
        nComp = _completedHandlers.count;
        nDirty = _dirtyIOSurfaceTextures.count;
        _displayOnly = _drewSurfaces = nDirty > 0;
        for (XcmTexture *tex in _dirtyIOSurfaceTextures) {
            if (![tex displayFenced]) { _displayOnly = NO; break; }
        }
        if (_displayOnly) {
            for (XcmTexture *tex in _dirtyIOSurfaceTextures) [tex displayWritePending];
        }
        nRet = _retainedResources.count;
        if (nRet) retSnapshot = [_retainedResources copy];
        needsWait = (nSched || nComp || nDirty || nRet);
    }
    for (id res in retSnapshot) {
        if ([res isKindOfClass:[XcmObject class]]) { @synchronized(res) { ((XcmObject *)res)->_lastUse = self; } }
        if ([res isKindOfClass:[XcmTexture class]]) [self _useSurface:((XcmTexture *)res)->_iosurface];
        XcmBuffer *xb = [res isKindOfClass:[XcmBuffer class]] ? (XcmBuffer *)res
                      : [res isKindOfClass:[XcmTexture class]] ? ((XcmTexture *)res)->_buffer : nil;
        if (!xb || ![xb mirrorsHostMemory]) continue;
        XcmCommandBuffer *prev = nil;
        @synchronized(xb) { prev = xb->_pendingFallbackCB; }
        if (prev && prev != self) [prev finishFallbackCopies];
        [xb syncFromFallbackHostMemory];
    }
    NSArray *signals = nil;
    NSUInteger beforeWait = 0;
    BOOL copies = NO;
    @synchronized(self) {
        for (XcmBuffer *xb in _dirtyFallbackBuffers) {
            [xb takeFallbackShadow];
            @synchronized(xb) { xb->_pendingFallbackCB = self; }
        }
        copies = _dirtyFallbackBuffers.count > 0;
        signals = [_signals copy];
        beforeWait = _signalsBeforeWait;
    }
    if (copies) needsWait = YES;
    if (copies || signals.count) {
        NSMutableArray<XcmCommandBuffer *> *before = [NSMutableArray array];
        {
            std::lock_guard<std::mutex> lk(gCopiesLock);
            for (XcmCommandBuffer *cb in gCopiesPending) if (cb->_queue == _queue) [before addObject:cb];
            if (copies) {
                if (!gCopiesPending) gCopiesPending = [NSMutableArray array];
                [gCopiesPending addObject:self];
            }
        }
        for (NSUInteger i = 0; i < signals.count; i++) {
            // One that waits for an event after the signal may end only when the app, having seen the signal, goes on
            NSArray *owed = copies && i >= beforeWait ? [before arrayByAddingObject:self] : [before copy];
            if (owed.count) [(XcmSharedEvent *)signals[i][0] oweCopiesOf:owed atValue:[signals[i][1] unsignedLongLongValue]];
        }
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM commit cb=%p sched=%lu comp=%lu dirty=%lu ret=%lu\n",
                              (__bridge void *)self, (unsigned long)nSched,
                              (unsigned long)nComp, (unsigned long)nDirty, (unsigned long)nRet);
    if (_handle) {
        if (_pacingOpen) xcmFramePacing()->committed((__bridge void *)self);
        NSString *encodeError = nil;
        @synchronized(self) { encodeError = _encodeError; }
        std::unique_lock<std::mutex> order;
        if (q) order = std::unique_lock<std::mutex>(q->_commitLock);
        const bool taken = !encodeError && xm2v_command_buffer_commit(_handle);
        if (!taken) {
            const char *why = encodeError ? encodeError.UTF8String : xm2v_last_error();
            fprintf(stderr, "XCM commit FAILED cb=%p err=%s\n", (__bridge void *)self, why);
            _refusal = [NSString stringWithUTF8String:why ?: ""] ?: @"commit refused";
            _refused.store(true, std::memory_order_release);
            needsWait = YES;   // its events and handlers
        }
        if (q && (nSched || nComp || (!taken && signals.count))) {
            std::lock_guard<std::mutex> lk(q->_deliveryLock);
            if (!q->_undelivered) q->_undelivered = [NSMutableArray array];
            [q->_undelivered addObject:self];
            _ordered = YES;
        }
        if (_pacingOpen) needsWait = YES;
    }
    if (_displayOnly) {
        std::lock_guard<std::mutex> lk(gDisplayFrameLock);
        gDisplayFramePrevious = gDisplayFrameLast;
        gDisplayFrameLast = self;
    }
    if (needsWait) {
        static dispatch_queue_t waitQ;
        static dispatch_once_t once;
        dispatch_once(&once, ^{ waitQ = dispatch_queue_create("xcm.cb.wait", DISPATCH_QUEUE_CONCURRENT); });
        dispatch_async(waitQ, ^{
            if (_handle && !_refused.load(std::memory_order_acquire)) {
                bool wok = xm2v_command_buffer_wait_until_completed(_handle, 0);
                uint32_t st = xm2v_command_buffer_status(_handle);
                if (!wok || xcmTraceOn()) {
                    char ebuf[256] = {};
                    if (!wok) xm2v_command_buffer_error(_handle, ebuf, sizeof(ebuf));
                    fprintf(stderr, "XCM cb-done cb=%p wok=%d status=%u err=%s\n",
                            (__bridge void *)self, wok, st, ebuf[0] ? ebuf : (wok ? "ok" : xm2v_last_error()));
                }
            }
            [self _flushIOSurfacesOnce];
            [self _end];
        });
    }
}
// SkyLight commits a capture of the screen this way and reads the surface next. As -waitUntilScheduled, a surface another
// process may read is waited for to the end, but without the completion handlers: they may need this thread.
- (BOOL)commitAndWaitUntilSubmitted {
    [self commit];
    [self _waitUntilCommitted];
    BOOL wait = NO, displayOnly = NO;
    @synchronized(self) { displayOnly = _displayOnly; wait = _drewSurfaces && !_displayOnly; }
    if (wait) [self finishFallbackCopies];
    else if (displayOnly) [self waitUntilScheduled];
    return self.status != MTLCommandBufferStatusError;
}
// The deadline is a hint for the GPU's scheduler
- (BOOL)commitAndWaitUntilSubmittedWithDeadline:(uint64_t)deadline { (void)deadline; return [self commitAndWaitUntilSubmitted]; }
- (void)commitWithDeadline:(uint64_t)deadline { (void)deadline; [self commit]; }
// WindowServer asks this of each frame before it swaps the framebuffer. A frame that draws nothing but framebuffers the
// display waits for is scheduled once committed; it waits for the frame before it instead, so that the frames in flight
// stay at two. Anything else that draws a surface is still waited for to the end: its reader may be another process,
// which has only the surface's memory.
- (void)waitUntilScheduled {
    [self _waitUntilCommitted];
    BOOL displayOnly = NO;
    @synchronized(self) { displayOnly = _committed && _displayOnly; }
    if (!displayOnly) {
        BOOL handlers = NO;
        @synchronized(self) { handlers = _scheduledHandlers.count > 0; }
        if (handlers) [self waitUntilCompleted];   // they run along with the completion handlers
        else [self finishFallbackCopies];
        return;
    }
    XcmCommandBuffer *previous = nil;
    {
        std::lock_guard<std::mutex> lk(gDisplayFrameLock);
        if (gDisplayFrameLast == self) previous = gDisplayFramePrevious;
    }
    if (previous) [previous finishFallbackCopies];
}
- (void)_deliver {
    [self _reportPacingOnce];
    [self _fireHandlersOnce];
    [self _releaseRetainedResourcesOnce];
}
// The work is done and in the app's memory: its handlers run when those of the command buffers before it have
- (void)_end {
    XcmQueue *q = (XcmQueue *)_queue;
    if (!_ordered) { [self _deliver]; return; }
    {
        std::lock_guard<std::mutex> lk(q->_deliveryLock);
        _ended = YES;
    }
    xcmDeliverInOrder(q, nil);
}
// Returns when the handlers have run, and so have those of the command buffers before it. It does not count on the threads
// of -_commitNow: an app that waits on all the threads it may have leaves none for them.
- (void)waitUntilCompleted {
    [self finishFallbackCopies];
    if (_ordered) {
        XcmQueue *q = (XcmQueue *)_queue;
        NSArray<XcmCommandBuffer *> *before = nil;
        {
            std::lock_guard<std::mutex> lk(q->_deliveryLock);
            const NSUInteger at = [q->_undelivered indexOfObjectIdenticalTo:self];
            if (at != NSNotFound) before = [q->_undelivered subarrayWithRange:NSMakeRange(0, at + 1)];
        }
        for (XcmCommandBuffer *cb in before) [cb finishFallbackCopies];
        BOOL nested = NO;
        {
            std::lock_guard<std::mutex> lk(q->_deliveryLock);
            for (XcmCommandBuffer *cb in before) cb->_ended = YES;
            nested = q->_deliverer && pthread_equal(q->_deliverer, pthread_self());
        }
        if (before) xcmDeliverInOrder(q, self);   // else its handlers have run, or run now
        if (!nested) {
            std::unique_lock<std::mutex> lk(q->_deliveryLock);
            q->_deliveredOne.wait(lk, [&] { return _delivered; });
        }
    }
    [self _deliver];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    if (!_handle) return nil;
    Xm2vComputeEncoder *eh = xm2v_compute_encoder_new(_handle);
    if (xcmTraceOn()) fprintf(stderr, "XCM computeCommandEncoder -> %p\n", (void *)eh);
    return eh ? (id<MTLComputeCommandEncoder>)[[XcmComputeEncoder alloc] initWithHandle:eh device:_device commandBuffer:self] : nil;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;
    return [self computeCommandEncoder];
}
// Of the descriptor, the counter samples are not taken: the device has no counter sets
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)desc {
    return [self computeCommandEncoderWithDispatchType:desc ? desc.dispatchType : MTLDispatchTypeSerial];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)desc {
    (void)desc;
    return [self blitCommandEncoder];
}
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder {
    if (!_handle) return nil;
    Xm2vResourceStateEncoder *eh = xm2v_resource_state_encoder_new(_handle);
    if (!eh) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: resourceStateCommandEncoder failed: %{public}s", xm2v_last_error() ?: "?");
        return nil;
    }
    return [[XcmResourceStateEncoder alloc] initWithHandle:eh device:_device commandBuffer:self];
}
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoderWithDescriptor:(MTLResourceStatePassDescriptor *)desc {
    (void)desc;
    return [self resourceStateCommandEncoder];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    if (!_handle || !desc) return nil;
    Xm2vRenderPassDesc rd = {};
    rd.color_attachment_count = 8;
    // One attachment; NO where it has no texture of this device
    auto attach = [&](MTLRenderPassAttachmentDescriptor *a, Xm2vRenderPassAttachment &out) -> BOOL {
        if (!a || !a.texture || ![a.texture isKindOfClass:[XcmTexture class]]) return NO;
        XcmTexture *xt = (XcmTexture *)a.texture;
        [self retainResource:xt];
        if (a.loadAction == MTLLoadActionLoad) [xt syncFromIOSurfaceIfNeeded];
        if (xt->_iosurface && a.storeAction != MTLStoreActionDontCare) [self markDirtyIOSurfaceTexture:xt];
        if (a.storeAction != MTLStoreActionDontCare) [self markDirtyFallbackBuffer:xt->_buffer];
        out.texture = xt->_handle;
        out.level = a.level;
        out.slice = a.slice;
        out.depth_plane = a.depthPlane;
        if (a.resolveTexture && [a.resolveTexture isKindOfClass:[XcmTexture class]]) {
            XcmTexture *rt = (XcmTexture *)a.resolveTexture;
            [self retainResource:rt];
            if (rt->_iosurface) {
                [rt syncFromIOSurfaceIfNeeded];   // the pass may cover a part; the write-back covers all
                [self markDirtyIOSurfaceTexture:rt];
            }
            out.resolve_texture = rt->_handle;
            out.resolve_level = a.resolveLevel;
            out.resolve_slice = a.resolveSlice;
            out.resolve_depth_plane = a.resolveDepthPlane;
        }
        out.load_action = (uint64_t)a.loadAction;
        out.store_action = (uint64_t)a.storeAction;
        out.store_action_options = (uint64_t)a.storeActionOptions;
        return YES;
    };
    for (int i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (attach(ca, rd.color_attachments[i].at)) {
            rd.color_attachments[i].clear_r = ca.clearColor.red;
            rd.color_attachments[i].clear_g = ca.clearColor.green;
            rd.color_attachments[i].clear_b = ca.clearColor.blue;
            rd.color_attachments[i].clear_a = ca.clearColor.alpha;
        }
    }
    if (attach(desc.depthAttachment, rd.depth)) {
        rd.clear_depth = desc.depthAttachment.clearDepth;
        rd.depth_resolve_filter = (uint64_t)desc.depthAttachment.depthResolveFilter;
    }
    if (attach(desc.stencilAttachment, rd.stencil)) {
        rd.clear_stencil = desc.stencilAttachment.clearStencil;
        rd.stencil_resolve_filter = (uint64_t)desc.stencilAttachment.stencilResolveFilter;
    }
    if (desc.visibilityResultBuffer && [(id)desc.visibilityResultBuffer isKindOfClass:[XcmBuffer class]]) {
        [self retainResource:desc.visibilityResultBuffer];
        rd.visibility_result_buffer = ((XcmBuffer *)desc.visibilityResultBuffer)->_handle;
    }
    rd.render_target_array_length = desc.renderTargetArrayLength;
    rd.render_target_width = desc.renderTargetWidth;
    rd.render_target_height = desc.renderTargetHeight;
    rd.default_raster_sample_count = desc.defaultRasterSampleCount;
    // imageblockSampleLength sizes only explicit imageblock data kept between draws and dispatches, which no pipeline
    // here is made with; programs set it all the same
    rd.tile_width = desc.tileWidth;
    rd.tile_height = desc.tileHeight;
    rd.threadgroup_memory_length = desc.threadgroupMemoryLength;
    Xm2vRenderEncoder *eh = xm2v_render_encoder_new(_handle, &rd);
    if (!eh) fprintf(stderr, "XCM renderCommandEncoderWithDescriptor FAILED: %s\n", xm2v_last_error());
    if (xcmTraceOn()) {
        MTLRenderPassColorAttachmentDescriptor *ca0 = desc.colorAttachments[0];
        id t0 = ca0 ? ca0.texture : nil;
        fprintf(stderr, "XCM renderEncoder -> %p c0=%p(%lux%lu load=%lu store=%lu clear=%.2f,%.2f,%.2f,%.2f) d=%p s=%p\n",
                (void *)eh, (__bridge void *)t0,
                t0 ? (unsigned long)[t0 width] : 0ul, t0 ? (unsigned long)[t0 height] : 0ul,
                ca0 ? (unsigned long)ca0.loadAction : 0ul, ca0 ? (unsigned long)ca0.storeAction : 0ul,
                ca0 ? ca0.clearColor.red : 0.0, ca0 ? ca0.clearColor.green : 0.0,
                ca0 ? ca0.clearColor.blue : 0.0, ca0 ? ca0.clearColor.alpha : 0.0, (__bridge void *)desc.depthAttachment.texture, (__bridge void *)desc.stencilAttachment.texture);
    }
    if (!eh) return nil;
    XcmRenderEncoder *enc = [[XcmRenderEncoder alloc] initWithHandle:eh device:_device commandBuffer:self];
    if (rd.visibility_result_buffer) enc->_visibilityBase = ((XcmBuffer *)desc.visibilityResultBuffer)->_heapOffset;
    return (id<MTLRenderCommandEncoder>)enc;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    if (!_handle) return nil;
    Xm2vBlitEncoder *eh = xm2v_blit_encoder_new(_handle);
    return eh ? (id<MTLBlitCommandEncoder>)[[XcmBlitEncoder alloc] initWithHandle:eh device:_device commandBuffer:self] : nil;
}
- (void)_signalsAtEnd:(id)event value:(uint64_t)value {
    @synchronized(self) {
        if (!_signals) _signals = [NSMutableArray array];
        [_signals addObject:@[event, @(value)]];
    }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        if (!xm2v_command_buffer_encode_signal_shared_event(_handle, ((XcmSharedEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeSignalEvent(shared) failed: %{public}s", xm2v_last_error() ?: "?");
        else [self _signalsAtEnd:event value:value];
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        if (!xm2v_command_buffer_encode_signal_event(_handle, ((XcmEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeSignalEvent failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (void)encodeSignalEventScheduled:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        if (xm2v_command_buffer_encode_signal_shared_event_scheduled(_handle, ((XcmSharedEvent *)event)->_handle, value))
            [self _signalsAtEnd:event value:value];
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        xm2v_command_buffer_encode_signal_event_scheduled(_handle, ((XcmEvent *)event)->_handle, value);
    }
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!_handle || !event) return;
    @synchronized(self) { _signalsBeforeWait = _signals.count; }
    [self retainResource:event];
    if ([event isKindOfClass:[XcmSharedEvent class]]) {
        if (!xm2v_command_buffer_encode_wait_shared_event(_handle, ((XcmSharedEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeWaitForEvent(shared) failed: %{public}s", xm2v_last_error() ?: "?");
    } else if ([event isKindOfClass:[XcmEvent class]]) {
        if (!xm2v_command_buffer_encode_wait_event(_handle, ((XcmEvent *)event)->_handle, value))
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: encodeWaitForEvent failed: %{public}s", xm2v_last_error() ?: "?");
    }
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
@end


@implementation XcmQueue
- (instancetype)initWithHandle:(Xm2vQueue *)h device:(id)dev {
    if ((self = [super init])) { _handle = h; _device = dev; _gpuPriority = 1; _bgGpuPriority = 2; }
    return self;
}
- (void)dealloc { if (_handle) { xm2v_queue_release(_handle); _handle = nullptr; } }
- (id<MTLDevice>)device { return _device; }
- (void)setSubmissionQueue:(dispatch_queue_t)q { _submissionQueue = q; }
- (void)setCompletionQueue:(dispatch_queue_t)q { _completionQueue = q; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _bgGpuPriority; }
- (BOOL)setGPUPriority:(NSUInteger)p { _gpuPriority = p; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; _gpuPriority = p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p { _bgGpuPriority = p; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)p offset:(unsigned short)o { (void)o; _bgGpuPriority = p; return YES; }
- (BOOL)_setGPUPriority:(NSUInteger)p backgroundPriority:(NSUInteger)b { _gpuPriority = p; _bgGpuPriority = b; return YES; }
- (id<MTLCommandBuffer>)commandBuffer {
    if (!_handle) return nil;
    Xm2vCommandBuffer *cb = xm2v_command_buffer_new(_handle);
    return cb ? (id<MTLCommandBuffer>)[[XcmCommandBuffer alloc] initWithHandle:cb device:_device queue:self] : nil;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    (void)desc;
    return [self commandBuffer];
}
@end

/* ======================== Dynamic _MTLDevice Subclass ======================== */

// The bridge's device. A process that finds what the device can do in the registry (XcmCaps, below) gets its Metal device
// at once and opens this one behind it, on another thread: whoever needs the handle first waits for it there. Metal
// makes the device while the application's first window waits for it, and what the open takes (a Vulkan instance and
// a device made on the host: 0.6 s on an NVIDIA host) is time the main thread has work for. An open that fails there
// ends the process (initWithAcceleratorPort).
static Xm2vDevice *gXm2vDeviceOpened = nullptr;
static std::atomic<bool> gDeviceOpening{false};
static dispatch_group_t gDeviceOpenGroup;
static Xm2vDevice *xcmDeviceHandle() {
    if (__builtin_expect(gDeviceOpening.load(std::memory_order_acquire), 0))
        dispatch_group_wait(gDeviceOpenGroup, DISPATCH_TIME_FOREVER);
    return gXm2vDeviceOpened;
}
#define gXm2vDevice xcmDeviceHandle()

// What Metal asks of a device before it draws with it. The first process that opens the GPU after a boot (WindowServer)
// leaves this on the accelerator's registry entry (kexts/XnuDrm: the property "XnuMetalCaps", written once), and later
// processes answer from it while their own device is still opening. In memory only: a new boot asks the device again.
struct XcmCaps {
    uint32_t magic, version;            // 'XCAP', 1
    char backend[16];                   // "venus": the driver the answers are of
    char name[128];
    uint64_t maxBufferLength, threads[3];
    uint32_t nFamilies, pad;
    struct { int64_t family; uint64_t yes; } families[32];
};
static const uint32_t kXcmCapsMagic = 0x58434150, kXcmCapsVersion = 1;
static const int64_t kXcmCapsFamilies[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010,   // Apple1..
                                            2001, 2002, 3001, 3002, 3003, 4001, 4002, 5001, 5002 };  // Mac, Common, MacCatalyst, Metal3, Metal4
static XcmCaps gCaps;
static bool gCapsKnown;     // set before the device object is made, never changed after
static uint64_t gRegistryID = 0x584e554350550001ULL;
static id gSingletonDevice = nil;

static NSString *xcmDev_name(id, SEL) {
    char buf[256] = {};
    if (gCapsKnown && gCaps.name[0]) return [NSString stringWithUTF8String:gCaps.name];
    if (gXm2vDevice && xm2v_device_name(gXm2vDevice, buf, sizeof(buf)) > 0)
        return [NSString stringWithUTF8String:buf];
    return @"XnuMetal";
}
static uint64_t xcmDev_registryID(id, SEL) { return gRegistryID; }
static BOOL xcmDev_isLowPower(id, SEL) { return NO; }
static BOOL xcmDev_isHeadless(id, SEL) { return NO; }
static BOOL xcmDev_isRemovable(id, SEL) { return NO; }
static BOOL xcmDev_hasUnifiedMemory(id, SEL) { return YES; }
static NSUInteger xcmBridgeMaxBufferLength(void) {
    if (gCapsKnown) return (NSUInteger)gCaps.maxBufferLength;
    return gXm2vDevice ? (NSUInteger)xm2v_device_max_buffer_length(gXm2vDevice) : (256 * 1024 * 1024);
}
// XnuDrm makes no resource of more than 1 GiB, whatever the host's driver allows. An app that is told so divides its data
// (llama.cpp a model, by this length).
static NSUInteger xcmDev_maxBufferLength(id, SEL) { return MIN(xcmBridgeMaxBufferLength(), (NSUInteger)1 << 30); }
static MTLSize xcmDev_maxThreadsPerThreadgroup(id, SEL) {
    uint64_t v[3] = {256, 256, 256};
    if (gCapsKnown) memcpy(v, gCaps.threads, sizeof(v));
    else if (gXm2vDevice) xm2v_device_max_threads_per_threadgroup(gXm2vDevice, v);
    return MTLSizeMake((NSUInteger)v[0], (NSUInteger)v[1], (NSUInteger)v[2]);
}
static NSUInteger xcmDev_maxTex2D(id, SEL) { return 16384; }
static NSUInteger xcmDev_maxTex3D(id, SEL) { return 2048; }
static NSUInteger xcmDev_maxTexLayers(id, SEL) { return 2048; }
static NSUInteger xcmDev_maxColorAtt(id, SEL) { return 8; }
static NSUInteger xcmDev_maxTGMem(id, SEL) { return 32768; }
static NSUInteger xcmDev_minLinearAlign(id, SEL, MTLPixelFormat) { return 16; }
static NSUInteger xcmDev_minTileAlign(id, SEL, MTLPixelFormat) { return 16; }
static NSUInteger xcmDev_align16(id, SEL) { return 16; }
static NSUInteger xcmDev_rwTexTier(id, SEL) { return MTLReadWriteTextureTier2; }
static BOOL xcmDev_yes(id, SEL) { return YES; }
// The device's own answer: the counts its textures take as render targets and as multisample textures in a shader
static BOOL xcmDev_supportsSampleCount(id, SEL, NSUInteger c) {
    return gXm2vDevice && xm2v_device_supports_texture_sample_count(gXm2vDevice, c);
}
static BOOL xcmDev_supportsFeatureSet(id, SEL, NSUInteger) { return YES; }
// A device's families do not change, and the bridge audits its whole format table to answer for one. Metal asks
// several times for every MTLPixelFormatGetInfoForDevice, which CoreAnimation calls for each surface it makes: half of
// WindowServer's time in a display update went there. Each answer is kept (per device, a handful of families).
static bool xcmBridgeSupportsFamily(int64_t family) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static const void *dev;
    static struct { int64_t family; bool yes; } known[32];
    static unsigned n;
    if (gCapsKnown) {
        for (uint32_t i = 0; i < gCaps.nFamilies; i++) if (gCaps.families[i].family == family) return gCaps.families[i].yes != 0;
    }
    const void *d = gXm2vDevice;
    if (!d) return false;
    os_unfair_lock_lock(&lock);
    if (dev != d) { dev = d; n = 0; }
    for (unsigned i = 0; i < n; i++) {
        if (known[i].family == family) { bool yes = known[i].yes; os_unfair_lock_unlock(&lock); return yes; }
    }
    os_unfair_lock_unlock(&lock);
    bool yes = xm2v_device_supports_family(gXm2vDevice, family);
    os_unfair_lock_lock(&lock);
    if (dev == d && n < sizeof(known) / sizeof(known[0])) { known[n].family = family; known[n].yes = yes; n++; }
    os_unfair_lock_unlock(&lock);
    return yes;
}
// Whether code of the system's shared cache called: the frameworks, not the program or a library it brought.
extern "C" const void *_dyld_get_shared_cache_range(size_t *length);
static bool xcmIsSystemCode(const void *address) {
    static size_t length;
    static const uintptr_t start = (uintptr_t)_dyld_get_shared_cache_range(&length);
    uintptr_t a = (uintptr_t)ptrauth_strip(address, ptrauth_key_return_address);
    return start && a >= start && a - start < length;
}
static BOOL xcmDev_supportsFamily(id, SEL, MTLGPUFamily family) {
    // Apple3..Apple7 are for programs, which ask for Apple7 before they use simdgroup matrices. The window system takes
    // paths there that need more of the device than it has: SkyLight signals IOSurface shared events through it, and
    // aborts, and QuartzCore's vertex function for these families gets no pipeline. Its frameworks are told Apple2.
    if (family > MTLGPUFamilyApple2 && family <= MTLGPUFamilyApple7 && xcmIsSystemCode(__builtin_return_address(0))) return NO;
    if (xcmBridgeSupportsFamily((int64_t)family)) return YES;
    // Report Apple1..Apple7, Mac1/Mac2, Common1..3 so QuartzCore enables framebuffer fetch (programmable blending)
    // and standard macOS/Apple GPU paths that lavapipe + metal2vulkan support.
    switch ((int64_t)family) {
        case 1001 ... 1007:               // MTLGPUFamilyApple1..Apple7 (the bridge's supports_family says what is missing)
        case 2001: case 2002:             // MTLGPUFamilyMac1..Mac2
        case 3001: case 3002: case 3003:  // MTLGPUFamilyCommon1..Common3
            return YES;
        default:
            return NO;
    }
}

static id xcmDev_newCommandQueue(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newCommandQueueMax(id self, SEL, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newCommandQueueWithDescriptor(id self, SEL, id) NS_RETURNS_RETAINED;
static id xcmDev_newBufferLen(id self, SEL, NSUInteger, MTLResourceOptions) NS_RETURNS_RETAINED;
static id xcmDev_newBufferBytes(id self, SEL, const void *, NSUInteger, MTLResourceOptions) NS_RETURNS_RETAINED;
static id xcmDev_newBufferNoCopy(id self, SEL, void *, NSUInteger, MTLResourceOptions, void (^)(void *, NSUInteger)) NS_RETURNS_RETAINED;
static id xcmDev_newTexture(id self, SEL, MTLTextureDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newTextureIOSurface(id self, SEL, MTLTextureDescriptor *, IOSurfaceRef, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newTextureIOSurfaceSlice(id self, SEL, MTLTextureDescriptor *, IOSurfaceRef, NSUInteger, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newDefaultLibrary(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newDefaultLibraryWithBundle(id self, SEL, NSBundle *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithSource(id self, SEL, NSString *, MTLCompileOptions *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithData(id self, SEL, dispatch_data_t, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithURL(id self, SEL, NSURL *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithFile(id self, SEL, NSString *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithStitched(id self, SEL, MTLStitchedLibraryDescriptor *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithStitchedArchive(id self, SEL, MTLStitchedLibraryDescriptor *, id, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithDAGText(id self, NSString *, NSArray<id<MTLFunction>> *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newLibraryWithDAG(id self, SEL, NSString *, NSArray<id<MTLFunction>> *, NSError **) NS_RETURNS_RETAINED;
// ---------------------------------------------------------------------------
// Pipeline reflection
//
// Engines that compile their shaders at run time (3DMark's among them) ask for a
// pipeline's reflection (MTLPipelineOptionBindingInfo / BufferTypeInfo) and look up
// each argument's [[buffer(n)]] / [[texture(n)]] index by name. A nil reflection
// leaves them binding everything at an invalid index, so nothing reaches the shaders.
// metal2vulkan answers the reflection from the functions' AIR; the bridge hands it
// over as JSON (shape documented in xnu-m2v-bridge), built into these objects here.
// They subclass Metal's own classes so isKindOfClass: holds, and one binding object
// serves both the MTLBinding protocols and the deprecated MTLArgument interface.
// ---------------------------------------------------------------------------

@class XcmStructType, XcmArrayType, XcmPointerType, XcmTextureReferenceType;
static XcmStructType *xcmReflStruct(NSDictionary *d);
static XcmArrayType *xcmReflArray(NSDictionary *d);
static XcmPointerType *xcmReflPointer(NSDictionary *d);
static XcmTextureReferenceType *xcmReflTextureRef(NSDictionary *d);

static inline NSUInteger xcmReflU(NSDictionary *d, NSString *k) {
    id v = d[k];
    return [v isKindOfClass:[NSNumber class]] ? (NSUInteger)[v unsignedLongLongValue] : 0;
}
static inline BOOL xcmReflB(NSDictionary *d, NSString *k) {
    id v = d[k];
    return [v isKindOfClass:[NSNumber class]] ? [v boolValue] : NO;
}
static inline NSDictionary *xcmReflD(NSDictionary *d, NSString *k) {
    id v = d[k];
    return [v isKindOfClass:[NSDictionary class]] ? v : nil;
}

@interface XcmStructMember : MTLStructMember {
@public
    NSString *_xName;
    NSUInteger _xOffset, _xArgumentIndex;
    MTLDataType _xDataType;
    MTLStructType *_xStruct;
    MTLArrayType *_xArray;
    MTLTextureReferenceType *_xTexRef;
    MTLPointerType *_xPointer;
}
@end
@implementation XcmStructMember
- (NSString *)name { return _xName; }
- (NSUInteger)offset { return _xOffset; }
- (MTLDataType)dataType { return _xDataType; }
- (NSUInteger)argumentIndex { return _xArgumentIndex; }
- (MTLStructType *)structType { return _xStruct; }
- (MTLArrayType *)arrayType { return _xArray; }
- (MTLTextureReferenceType *)textureReferenceType { return _xTexRef; }
- (MTLPointerType *)pointerType { return _xPointer; }
@end

@interface XcmStructType : MTLStructType {
@public
    NSArray<MTLStructMember *> *_xMembers;
}
@end
@implementation XcmStructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember *> *)members { return _xMembers; }
- (MTLStructMember *)memberByName:(NSString *)name {
    for (MTLStructMember *m in _xMembers)
        if ([m.name isEqualToString:name]) return m;
    return nil;
}
@end

@interface XcmArrayType : MTLArrayType {
@public
    MTLDataType _xElementType;
    NSUInteger _xLength, _xStride, _xArgumentIndexStride;
    MTLStructType *_xStruct;
    MTLArrayType *_xArray;
    MTLTextureReferenceType *_xTexRef;
    MTLPointerType *_xPointer;
}
@end
@implementation XcmArrayType
- (MTLDataType)dataType { return MTLDataTypeArray; }
- (MTLDataType)elementType { return _xElementType; }
- (NSUInteger)arrayLength { return _xLength; }
- (NSUInteger)stride { return _xStride; }
- (NSUInteger)argumentIndexStride { return _xArgumentIndexStride; }
- (MTLStructType *)elementStructType { return _xStruct; }
- (MTLArrayType *)elementArrayType { return _xArray; }
- (MTLTextureReferenceType *)elementTextureReferenceType { return _xTexRef; }
- (MTLPointerType *)elementPointerType { return _xPointer; }
@end

@interface XcmPointerType : MTLPointerType {
@public
    MTLDataType _xElementType;
    MTLBindingAccess _xAccess;
    NSUInteger _xAlignment, _xDataSize;
    BOOL _xArgumentBuffer;
    MTLStructType *_xStruct;
    MTLArrayType *_xArray;
}
@end
@implementation XcmPointerType
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return _xElementType; }
- (MTLBindingAccess)access { return _xAccess; }
- (NSUInteger)alignment { return _xAlignment; }
- (NSUInteger)dataSize { return _xDataSize; }
- (BOOL)elementIsArgumentBuffer { return _xArgumentBuffer; }
- (MTLStructType *)elementStructType { return _xStruct; }
- (MTLArrayType *)elementArrayType { return _xArray; }
@end

@interface XcmTextureReferenceType : MTLTextureReferenceType {
@public
    MTLDataType _xTexDataType;
    MTLTextureType _xTexType;
    MTLBindingAccess _xAccess;
    BOOL _xDepth;
}
@end
@implementation XcmTextureReferenceType
- (MTLDataType)dataType { return MTLDataTypeTexture; }
- (MTLDataType)textureDataType { return _xTexDataType; }
- (MTLTextureType)textureType { return _xTexType; }
- (MTLBindingAccess)access { return _xAccess; }
- (BOOL)isDepthTexture { return _xDepth; }
@end

// One binding: MTLBufferBinding, MTLTextureBinding, MTLThreadgroupBinding and
// MTLObjectPayloadBinding by its type, and MTLArgument for the deprecated arrays.
@interface XcmBinding : MTLArgument <MTLBufferBinding, MTLTextureBinding, MTLThreadgroupBinding, MTLObjectPayloadBinding> {
@public
    NSString *_xName;
    MTLBindingType _xType;
    MTLBindingAccess _xAccess;
    NSUInteger _xIndex;
    BOOL _xUsed, _xArgument;
    NSUInteger _xBufAlignment, _xBufDataSize;
    MTLDataType _xBufDataType;
    MTLStructType *_xBufStruct;
    MTLPointerType *_xBufPointer;
    MTLTextureType _xTexType;
    MTLDataType _xTexDataType;
    BOOL _xTexDepth;
    NSUInteger _xArrayLength;
    NSUInteger _xTgAlignment, _xTgDataSize;
    NSUInteger _xPayloadAlignment, _xPayloadDataSize;
}
@end
@implementation XcmBinding
- (NSString *)name { return _xName; }
- (MTLBindingType)type { return _xType; }
- (MTLBindingAccess)access { return _xAccess; }
- (NSUInteger)index { return _xIndex; }
- (BOOL)isUsed { return _xUsed; }
- (BOOL)isActive { return _xUsed; }
- (BOOL)isArgument { return _xArgument; }
- (NSUInteger)bufferAlignment { return _xBufAlignment; }
- (NSUInteger)bufferDataSize { return _xBufDataSize; }
- (MTLDataType)bufferDataType { return _xBufDataType; }
- (MTLStructType *)bufferStructType { return _xBufStruct; }
- (MTLPointerType *)bufferPointerType { return _xBufPointer; }
- (MTLTextureType)textureType { return _xTexType; }
- (MTLDataType)textureDataType { return _xTexDataType; }
- (BOOL)isDepthTexture { return _xTexDepth; }
- (NSUInteger)arrayLength { return _xArrayLength; }
- (NSUInteger)threadgroupMemoryAlignment { return _xTgAlignment; }
- (NSUInteger)threadgroupMemoryDataSize { return _xTgDataSize; }
- (NSUInteger)objectPayloadAlignment { return _xPayloadAlignment; }
- (NSUInteger)objectPayloadDataSize { return _xPayloadDataSize; }
- (NSString *)description {
    return [NSString stringWithFormat:@"<XcmBinding %@ type=%lu index=%lu used=%d>", _xName,
            (unsigned long)_xType, (unsigned long)_xIndex, _xUsed];
}
@end

static XcmStructType *xcmReflStruct(NSDictionary *d) {
    if (!d) return nil;
    NSMutableArray *members = [NSMutableArray array];
    id list = d[@"members"];
    if ([list isKindOfClass:[NSArray class]]) {
        for (NSDictionary *md in (NSArray *)list) {
            if (![md isKindOfClass:[NSDictionary class]]) continue;
            XcmStructMember *m = [XcmStructMember new];
            m->_xName = [md[@"name"] isKindOfClass:[NSString class]] ? md[@"name"] : @"";
            m->_xOffset = xcmReflU(md, @"offset");
            m->_xDataType = (MTLDataType)xcmReflU(md, @"dataType");
            m->_xArgumentIndex = xcmReflU(md, @"argumentIndex");
            m->_xStruct = xcmReflStruct(xcmReflD(md, @"struct"));
            m->_xArray = xcmReflArray(xcmReflD(md, @"array"));
            m->_xTexRef = xcmReflTextureRef(xcmReflD(md, @"textureReference"));
            m->_xPointer = xcmReflPointer(xcmReflD(md, @"pointer"));
            [members addObject:m];
        }
    }
    XcmStructType *s = [XcmStructType new];
    s->_xMembers = members;
    return s;
}
static XcmArrayType *xcmReflArray(NSDictionary *d) {
    if (!d) return nil;
    XcmArrayType *a = [XcmArrayType new];
    a->_xElementType = (MTLDataType)xcmReflU(d, @"elementType");
    a->_xLength = xcmReflU(d, @"arrayLength");
    a->_xStride = xcmReflU(d, @"stride");
    a->_xArgumentIndexStride = xcmReflU(d, @"argumentIndexStride");
    a->_xStruct = xcmReflStruct(xcmReflD(d, @"struct"));
    a->_xArray = xcmReflArray(xcmReflD(d, @"array"));
    a->_xTexRef = xcmReflTextureRef(xcmReflD(d, @"textureReference"));
    a->_xPointer = xcmReflPointer(xcmReflD(d, @"pointer"));
    return a;
}
static XcmPointerType *xcmReflPointer(NSDictionary *d) {
    if (!d) return nil;
    XcmPointerType *p = [XcmPointerType new];
    p->_xElementType = (MTLDataType)xcmReflU(d, @"elementType");
    p->_xAccess = (MTLBindingAccess)xcmReflU(d, @"access");
    p->_xAlignment = xcmReflU(d, @"alignment");
    p->_xDataSize = xcmReflU(d, @"dataSize");
    p->_xArgumentBuffer = xcmReflB(d, @"elementIsArgumentBuffer");
    p->_xStruct = xcmReflStruct(xcmReflD(d, @"struct"));
    p->_xArray = xcmReflArray(xcmReflD(d, @"array"));
    return p;
}
static XcmTextureReferenceType *xcmReflTextureRef(NSDictionary *d) {
    if (!d) return nil;
    XcmTextureReferenceType *t = [XcmTextureReferenceType new];
    t->_xTexDataType = (MTLDataType)xcmReflU(d, @"dataType");
    t->_xTexType = (MTLTextureType)xcmReflU(d, @"textureType");
    t->_xAccess = (MTLBindingAccess)xcmReflU(d, @"access");
    t->_xDepth = xcmReflB(d, @"depth");
    return t;
}
static NSArray<id<MTLBinding>> *xcmReflBindings(id list) {
    NSMutableArray *out = [NSMutableArray array];
    if (![list isKindOfClass:[NSArray class]]) return out;
    for (NSDictionary *bd in (NSArray *)list) {
        if (![bd isKindOfClass:[NSDictionary class]]) continue;
        XcmBinding *b = [XcmBinding new];
        b->_xName = [bd[@"name"] isKindOfClass:[NSString class]] ? bd[@"name"] : @"";
        b->_xType = (MTLBindingType)xcmReflU(bd, @"type");
        b->_xAccess = (MTLBindingAccess)xcmReflU(bd, @"access");
        b->_xIndex = xcmReflU(bd, @"index");
        b->_xUsed = xcmReflB(bd, @"used");
        b->_xArgument = xcmReflB(bd, @"argument");
        b->_xArrayLength = 1;
        if (NSDictionary *buf = xcmReflD(bd, @"buffer")) {
            b->_xBufAlignment = xcmReflU(buf, @"alignment");
            b->_xBufDataSize = xcmReflU(buf, @"dataSize");
            b->_xBufDataType = (MTLDataType)xcmReflU(buf, @"dataType");
            b->_xBufStruct = xcmReflStruct(xcmReflD(buf, @"struct"));
            b->_xBufPointer = xcmReflPointer(xcmReflD(buf, @"pointer"));
        }
        if (NSDictionary *tex = xcmReflD(bd, @"texture")) {
            b->_xTexType = (MTLTextureType)xcmReflU(tex, @"textureType");
            b->_xTexDataType = (MTLDataType)xcmReflU(tex, @"dataType");
            b->_xTexDepth = xcmReflB(tex, @"depth");
            b->_xArrayLength = xcmReflU(tex, @"arrayLength");
        }
        if (NSDictionary *tg = xcmReflD(bd, @"threadgroup")) {
            b->_xTgAlignment = xcmReflU(tg, @"alignment");
            b->_xTgDataSize = xcmReflU(tg, @"dataSize");
        }
        if (NSDictionary *pl = xcmReflD(bd, @"payload")) {
            b->_xPayloadAlignment = xcmReflU(pl, @"alignment");
            b->_xPayloadDataSize = xcmReflU(pl, @"dataSize");
        }
        [out addObject:b];
    }
    return out;
}

@interface XcmRenderPipelineReflection : MTLRenderPipelineReflection {
@public
    NSArray<id<MTLBinding>> *_xVertex, *_xFragment, *_xTile;
    NSData *_xVertexReturn, *_xFragmentReturn;   // of GLSL functions (XnuCpuMetalGL.h)
}
@end
@implementation XcmRenderPipelineReflection
- (NSData *)vertexPluginReturnData { return _xVertexReturn; }
- (NSData *)fragmentPluginReturnData { return _xFragmentReturn; }
- (NSDictionary *)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0; }
- (NSArray<id<MTLBinding>> *)vertexBindings { return _xVertex; }
- (NSArray<id<MTLBinding>> *)fragmentBindings { return _xFragment; }
- (NSArray<id<MTLBinding>> *)tileBindings { return _xTile; }
- (NSArray<id<MTLBinding>> *)objectBindings { return @[]; }
- (NSArray<id<MTLBinding>> *)meshBindings { return @[]; }
- (NSArray<MTLArgument *> *)vertexArguments { return (NSArray<MTLArgument *> *)_xVertex; }
- (NSArray<MTLArgument *> *)fragmentArguments { return (NSArray<MTLArgument *> *)_xFragment; }
- (NSArray<MTLArgument *> *)tileArguments { return (NSArray<MTLArgument *> *)_xTile; }
@end

@interface XcmComputePipelineReflection : MTLComputePipelineReflection {
@public
    NSArray<id<MTLBinding>> *_xBindings;
    NSData *_xReturn;
}
@end
@implementation XcmComputePipelineReflection
- (NSData *)pluginReturnData { return _xReturn; }
- (NSDictionary *)performanceStatistics { return @{}; }
- (uint64_t)usageFlags { return 0; }
- (NSArray<id<MTLBinding>> *)bindings { return _xBindings; }
- (NSArray<MTLArgument *> *)arguments { return (NSArray<MTLArgument *> *)_xBindings; }
@end

static NSDictionary *xcmReflParse(char *json) {
    if (!json) return nil;
    NSData *data = [NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:NO];
    id root = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [root isKindOfClass:[NSDictionary class]] ? root : nil;
}

// The bridge's reflected creations, looked up at run time: an arm64e slice of the
// plugin may sit beside an older libxnu_m2v that lacks them, and then answers no
// reflection as before.
typedef Xm2vRenderPipeline *(*XcmRenderReflectedFn)(Xm2vDevice *, const Xm2vRenderPipelineDesc *, uint64_t, char **);
typedef Xm2vComputePipeline *(*XcmComputeReflectedFn)(Xm2vDevice *, Xm2vFunction *, Xm2vFunction *const *, uint32_t,
                                                      Xm2vFunction *const *, uint32_t, uint64_t, char **);
typedef void (*XcmStringFreeFn)(char *);
// Metal loads the plugin bundle RTLD_LOCAL, so its libxnu_m2v is not in the global
// namespace: look the symbols up in the image that holds a bridge call it links.
static void *xcmBridgeSym(const char *name) {
    static void *handle = [] {
        Dl_info info = {};
        if (!dladdr((const void *)&xm2v_last_error, &info) || !info.dli_fname) return (void *)nullptr;
        return dlopen(info.dli_fname, RTLD_LAZY | RTLD_LOCAL | RTLD_NOLOAD);
    }();
    return handle ? dlsym(handle, name) : nullptr;
}
static XcmRenderReflectedFn xcmRenderReflectedFn() {
    static XcmRenderReflectedFn fn = (XcmRenderReflectedFn)xcmBridgeSym("xm2v_render_pipeline_new_reflected");
    return fn;
}
static XcmComputeReflectedFn xcmComputeReflectedFn() {
    static XcmComputeReflectedFn fn = (XcmComputeReflectedFn)xcmBridgeSym("xm2v_compute_pipeline_new_reflected");
    return fn;
}
static void xcmReflFree(char *s) {
    static XcmStringFreeFn fn = (XcmStringFreeFn)xcmBridgeSym("xm2v_string_free");
    if (s && fn) fn(s);
}
// Metal answers a reflection for any options word but MTLPipelineOptionNone.
// Whether the bridge's last failure was metal2vulkan refusing the reflection itself.
static bool xcmReflectionRefused() {
    const char *err = xm2v_last_error();
    return err && strstr(err, "feature: Reflection");
}
static inline bool xcmWantsReflection(MTLPipelineOption opts, void *refl) {
    return refl && opts != MTLPipelineOptionNone;
}

static id xcmDev_newComputePSO(id self, SEL, id<MTLFunction>, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSOOpts(id self, SEL, id<MTLFunction>, MTLPipelineOption, MTLComputePipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSODesc(id self, SEL, MTLComputePipelineDescriptor *, MTLPipelineOption, MTLComputePipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newRenderPSO(id self, SEL, MTLRenderPipelineDescriptor *, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newRenderPSOOpts(id self, SEL, MTLRenderPipelineDescriptor *, MTLPipelineOption, MTLRenderPipelineReflection **, NSError **) NS_RETURNS_RETAINED;
static id xcmDev_newSampler(id self, SEL, MTLSamplerDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newDepthStencil(id self, SEL, MTLDepthStencilDescriptor *) NS_RETURNS_RETAINED;
static id xcmDev_newEvent(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEvent(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEventOpts(id self, SEL, NSUInteger) NS_RETURNS_RETAINED;
static id xcmDev_newSharedEventWithHandle(id self, SEL, MTLSharedEventHandle *) NS_RETURNS_RETAINED;
static id xcmDev_newFence(id self, SEL) NS_RETURNS_RETAINED;
static id xcmDev_newHeap(id self, SEL, MTLHeapDescriptor *) NS_RETURNS_RETAINED;

static id xcmDev_newCommandQueue(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vQueue *q = xm2v_queue_new(gXm2vDevice);
    return q ? [[XcmQueue alloc] initWithHandle:q device:self] : nil;
}
static id xcmDev_newCommandQueueMax(id self, SEL, NSUInteger) {
    return xcmDev_newCommandQueue(self, nullptr);
}
// Apple's OpenGL renderer (AppleMetalOpenGLRenderer) makes its queue this way only.
static id xcmDev_newCommandQueueWithDescriptor(id self, SEL, id) {
    return xcmDev_newCommandQueue(self, nullptr);
}
static id xcmDev_newBufferLen(id self, SEL, NSUInteger length, MTLResourceOptions opts) {
    if (!gXm2vDevice || length == 0) return nil;
    Xm2vBuffer *b = xm2v_buffer_new(gXm2vDevice, length, opts, nullptr);
    if (xcmTraceOn()) fprintf(stderr, "XCM newBufferLen(%lu, 0x%lx) -> %p\n", (unsigned long)length, (unsigned long)opts, (void *)b);
    return b ? [[XcmBuffer alloc] initWithHandle:b device:self options:opts] : nil;
}
static id xcmDev_newBufferBytes(id self, SEL, const void *pointer, NSUInteger length, MTLResourceOptions opts) {
    if (!gXm2vDevice || !pointer || length == 0) return nil;
    Xm2vBuffer *b = xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
    return b ? [[XcmBuffer alloc] initWithHandle:b device:self options:opts] : nil;
}
static void xcmBufferDeallocCallback(void *ptr, uint64_t length, void *ctx) {
    if (!ctx) return;
    void (^block)(void *, NSUInteger) = (__bridge_transfer void (^)(void *, NSUInteger))ctx;
    block(ptr, (NSUInteger)length);
}
static NSDictionary *xcmDev_noCopyStats(id, SEL) {
    return @{
        @"aliased": @(gNoCopyAliased.load(std::memory_order_relaxed)),
        @"fallbackNoDeallocator": @(gNoCopyFallbackNoDeallocator.load(std::memory_order_relaxed)),
        @"fallbackUnaligned": @(gNoCopyFallbackUnaligned.load(std::memory_order_relaxed)),
        @"fallbackReadOnly": @(gNoCopyFallbackReadOnly.load(std::memory_order_relaxed)),
        @"fallbackShared": @(gNoCopyFallbackShared.load(std::memory_order_relaxed)),
        @"fallbackRemapErr": @(gNoCopyFallbackRemapErr.load(std::memory_order_relaxed)),
        @"commitSyncCopies": @(gNoCopyCommitSyncCopies.load(std::memory_order_relaxed)),
        @"commitSyncBytes": @(gNoCopyCommitSyncBytes.load(std::memory_order_relaxed)),
        @"maxAliasedLen": @(gNoCopyMaxAliasedLen.load(std::memory_order_relaxed)),
        @"maxNoDeallocLen": @(gNoCopyMaxNoDeallocLen.load(std::memory_order_relaxed)),
    };
}
static id xcmDev_newBufferNoCopy(id self, SEL, void *pointer, NSUInteger length, MTLResourceOptions opts, void (^deallocator)(void *, NSUInteger)) {
    // Match real macOS Metal: NULL pointer or 0 length returns nil without invoking deallocator.
    if (!gXm2vDevice || !pointer || length == 0) return nil;
    static int sForceNoCopyFallback = -1;
    if (sForceNoCopyFallback < 0) {
        const char *e = getenv("XNU_CPU_METAL_FORCE_NOCOPY_FALLBACK");
        sForceNoCopyFallback = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    // Only import caller memory directly via VK_EXT_external_memory_host when the
    // caller supplies a deallocator (transferring exclusive ownership until dealloc).
    // With deallocator == nil, callers such as CoreAnimation can unmap `pointer`
    // while in-flight command buffers are still executing in lavapipe (causing
    // EXC_BAD_ACCESS in util_copy_box).
    void *ctx = (!sForceNoCopyFallback && deallocator) ? (__bridge_retained void *)[deallocator copy] : nullptr;
    Xm2vBuffer *b = (sForceNoCopyFallback || !deallocator) ? nullptr :
        xm2v_buffer_new_no_copy_dealloc(gXm2vDevice, pointer, length, opts,
                                        ctx ? xcmBufferDeallocCallback : nullptr, ctx);
    if (!b) {
        if (ctx) (void)(__bridge_transfer id)ctx;
        size_t pageSz = (size_t)vm_page_size;
        bool callerAligned = (pageSz > 0) &&
                             (((uintptr_t)pointer & (pageSz - 1)) == 0) &&
                             ((length & (pageSz - 1)) == 0);
        if (callerAligned) {
            xcmSweepAliases(length >= (16u << 20));
            if (auto alias = xcmAliasOver(pointer, length)) {
                XcmBuffer *buf = [[XcmBuffer alloc] initWithHandle:alias->handle device:self options:opts];
                buf->_alias = alias;
                buf->_heapOffset = (NSUInteger)((mach_vm_address_t)pointer - alias->start);
                buf->_length = length;
                buf->_fallbackPtr = pointer;
                buf->_fallbackLen = length;
                buf->_fallbackAliased = YES;
                buf->_fallbackDeallocator = [deallocator copy];
                gNoCopyAliased.fetch_add(1, std::memory_order_relaxed);
                return buf;
            }
        }
        b = callerAligned
            ? xm2v_buffer_new_page_aligned(gXm2vDevice, length, opts, pointer)
            : xm2v_buffer_new(gXm2vDevice, length, opts, pointer);
        if (!b) return nil;
        XcmBuffer *buf = [[XcmBuffer alloc] initWithHandle:b device:self options:opts];
        if (!buf) return nil;
        buf->_fallbackPtr = pointer;
        buf->_fallbackLen = length;
        if (deallocator) buf->_fallbackDeallocator = [deallocator copy];

        // True zero-copy physical-page aliasing: the GPU blob's pages take the place of the caller's.
        // Only private memory can have that; shared memory is copied (xcmRangeIsPrivate). See XcmAlias
        // for what happens when the buffer or the memory goes.
        void *gpuPtr = xm2v_buffer_contents(b);
        bool aligned = callerAligned &&
                       (gpuPtr != nullptr) &&
                       (((uintptr_t)gpuPtr & (pageSz - 1)) == 0);
        if (!aligned) {
            if (!deallocator) {
                gNoCopyFallbackNoDeallocator.fetch_add(1, std::memory_order_relaxed);
                xcmAtomicMax(gNoCopyMaxNoDeallocLen, (uint64_t)length);
            }
            uint64_t n = gNoCopyFallbackUnaligned.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 5 || (n % 256) == 0) {
                os_log_info(OS_LOG_DEFAULT,
                            "XnuCpuMetal: NoCopy alias skipped (unaligned, count=%llu ptr=%p len=%lu gpu=%p page=%zu)",
                            (unsigned long long)n, pointer, (unsigned long)length, gpuPtr, pageSz);
            }
        } else if (!xcmRangeIsFullyWritable(pointer, length)) {
            buf->_fallbackReadOnly = YES;
            uint64_t n = gNoCopyFallbackReadOnly.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 5 || (n % 256) == 0) {
                os_log_info(OS_LOG_DEFAULT,
                            "XnuCpuMetal: NoCopy alias skipped (read-only mapping, count=%llu ptr=%p len=%lu)",
                            (unsigned long long)n, pointer, (unsigned long)length);
            }
        } else if (!xcmRangeIsPrivate(pointer, length)) {
            gNoCopyFallbackShared.fetch_add(1, std::memory_order_relaxed);
            xcmMaybeLogNoCopyStats();
        } else {
            mach_vm_address_t target = (mach_vm_address_t)pointer;
            vm_prot_t curProt = 0, maxProt = 0;
            kern_return_t kr = mach_vm_remap(
                mach_task_self(),
                &target,
                (mach_vm_size_t)length,
                0,
                VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                mach_task_self(),
                (mach_vm_address_t)gpuPtr,
                FALSE,
                &curProt,
                &maxProt,
                VM_INHERIT_NONE);
            if (kr == KERN_SUCCESS && target == (mach_vm_address_t)pointer && (curProt & VM_PROT_WRITE)) {
                buf->_fallbackAliased = YES;
                buf->_alias = xcmAddAlias(pointer, length, b);
                xcmAtomicMax(gNoCopyMaxAliasedLen, (uint64_t)length);
                uint64_t n = gNoCopyAliased.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n == 1) {
                    os_log_info(OS_LOG_DEFAULT,
                                "XnuCpuMetal: newBufferWithBytesNoCopy using mach_vm_remap physical-page aliasing (page=%zu)",
                                pageSz);
                }
                xcmMaybeLogNoCopyStats();
            } else {
                uint64_t n = gNoCopyFallbackRemapErr.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 10 || (n % 256) == 0) {
                    os_log_info(OS_LOG_DEFAULT,
                                "XnuCpuMetal: NoCopy mach_vm_remap failed (kr=%d curProt=0x%x count=%llu ptr=%p len=%lu gpu=%p), using bounded fallback",
                                kr, curProt, (unsigned long long)n, pointer, (unsigned long)length, gpuPtr);
                }
            }
        }
        return buf;
    }
    return [[XcmBuffer alloc] initWithHandle:b device:self options:opts];
}
static id xcmDev_newTexture(id self, SEL, MTLTextureDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    if (desc.placementSparsePageSize) {
        xcmLogNoTexture("newTextureWithDescriptor:", desc, "the device has no placement sparse textures");
        return nil;
    }
    Xm2vTextureDesc td = {};
    td.texture_type = (uint64_t)desc.textureType;
    td.pixel_format = (uint64_t)desc.pixelFormat;
    td.width = desc.width;
    td.height = desc.height;
    td.depth = desc.depth;
    td.mipmap_level_count = desc.mipmapLevelCount;
    td.sample_count = desc.sampleCount;
    td.array_length = desc.arrayLength;
    td.resource_options = (uint64_t)desc.resourceOptions;
    td.usage = (uint64_t)desc.usage;
    td.swizzle = xcmSwizzleWord(desc.swizzle);
    Xm2vTexture *t = xm2v_texture_new(gXm2vDevice, &td);
    if (!t) {
        const char *err = xm2v_last_error() ?: "?";
        static int sNewTexFailLogs = 0;
        if (sNewTexFailLogs < 20) {
            sNewTexFailLogs++;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newTexture failed (fmt=%lu type=%lu %lux%lux%lu mip=%lu samp=%lu arr=%lu usage=0x%lx opts=0x%lx): %{public}s",
                         (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                         (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                         (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.sampleCount,
                         (unsigned long)desc.arrayLength, (unsigned long)desc.usage,
                         (unsigned long)desc.resourceOptions, err);
        }
        fprintf(stderr, "XCM newTexture -> %p fmt=%lu type=%lu %lux%lux%lu mip=%lu usage=0x%lx opts=0x%lx err=%s\n",
                (void *)t, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.usage, (unsigned long)desc.resourceOptions, err);
    } else if (xcmTraceOn()) {
        fprintf(stderr, "XCM newTexture -> %p fmt=%lu type=%lu %lux%lux%lu mip=%lu usage=0x%lx opts=0x%lx err=ok\n",
                (void *)t, (unsigned long)desc.pixelFormat, (unsigned long)desc.textureType,
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.depth,
                (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.usage, (unsigned long)desc.resourceOptions);
    }
    return t ? [[XcmTexture alloc] initWithHandle:t device:self descriptor:desc] : nil;
}
// The buffer over a surface's pages, kept for a second after its last use: a window server makes a texture of the same
// surface again and again, and each import is a round trip to the host.
struct XcmSurfaceBacking { XcmBuffer *buffer; IOSurfaceRef surface; uint8_t *root; size_t size; uint64_t used; bool mapped; uint64_t offset; };
static const uint64_t kSurfaceBackingKeepNs = 1000000000ull;
static std::mutex gSurfaceBackingLock;
static std::unordered_map<uint32_t, XcmSurfaceBacking> gSurfaceBackings;
static bool gSurfaceBackingSweep;

static void xcmSweepSurfaceBackings() {
    std::vector<XcmSurfaceBacking> gone;
    {
        std::lock_guard<std::mutex> lk(gSurfaceBackingLock);
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (auto it = gSurfaceBackings.begin(); it != gSurfaceBackings.end();) {
            if (now - it->second.used >= kSurfaceBackingKeepNs) { gone.push_back(it->second); it = gSurfaceBackings.erase(it); }
            else ++it;
        }
        gSurfaceBackingSweep = !gSurfaceBackings.empty();
        if (gSurfaceBackingSweep)
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)kSurfaceBackingKeepNs), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ xcmSweepSurfaceBackings(); });
    }
    for (auto &g : gone) CFRelease(g.surface);
}

static io_connect_t xcmBridgeConnection() {
    static io_connect_t conn;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        io_service_t sv = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuCpuMetalAccelerator"));
        kern_return_t kr = sv ? IOServiceOpen(sv, mach_task_self(), 0x584e4452 /* 'XNDR' */, &conn) : KERN_FAILURE;
        if (sv) IOObjectRelease(sv);
        if (kr != KERN_SUCCESS) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: the bridge's user client did not open (%#x)", kr);
    });
    return conn;
}

static void xcmSurfacePagesUnmap(void *ptr, uint64_t, void *) {
    uint64_t address = (uint64_t)ptr;
    IOConnectCallScalarMethod(xcmBridgeConnection(), 6, &address, 1, nullptr, nullptr);
}

// nil where the device does not import the pages. No root: IOSurface gives the process no address for the surface (a
// protected one), the kernel maps its pages (kexts/XnuDrm) and *offset is where its first plane starts in them.
static XcmBuffer *xcmSurfaceBacking(id self, IOSurfaceRef surface, uint8_t *root, size_t size, uint64_t *offset) {
    std::lock_guard<std::mutex> lk(gSurfaceBackingLock);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    bool mapped = !root;
    auto it = gSurfaceBackings.find(IOSurfaceGetID(surface));
    if (it != gSurfaceBackings.end()) {
        if (it->second.size == size && (mapped ? it->second.mapped : it->second.root == root)) {
            it->second.used = now;
            if (mapped) *offset = it->second.offset;
            return it->second.buffer;
        }
        CFRelease(it->second.surface);
        gSurfaceBackings.erase(it);
    }
    if (mapped) {
        uint64_t sid = IOSurfaceGetID(surface), pages[3] = {};
        uint32_t count = 3;
        kern_return_t kr = IOConnectCallScalarMethod(xcmBridgeConnection(), 5, &sid, 1, pages, &count);
        if (kr != KERN_SUCCESS) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: surface %u has no address and the kernel did not map it (%#x)", (unsigned)sid, kr);
            return nil;
        }
        root = (uint8_t *)pages[0];
        *offset = pages[2];
        if (pages[1] < size) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: surface %u maps %llu bytes of %zu", (unsigned)sid, pages[1], size);
            xcmSurfacePagesUnmap(root, 0, nullptr);
            return nil;
        }
    }
    Xm2vBuffer *bh = xm2v_buffer_new_no_copy_dealloc(gXm2vDevice, root, size, MTLResourceStorageModeShared,
                                                     mapped ? xcmSurfacePagesUnmap : nullptr, nullptr);
    if (!bh) {
        if (mapped) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no buffer over the mapped pages of surface %u: %{public}s", IOSurfaceGetID(surface), xm2v_last_error() ?: "?");
            xcmSurfacePagesUnmap(root, 0, nullptr);   // a refused buffer runs no deallocator
        }
        return nil;
    }
    if (!xm2v_buffer_imported(bh)) {
        if (mapped) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: the device does not use the mapped pages of surface %u", IOSurfaceGetID(surface));
        xm2v_buffer_release(bh);
        return nil;
    }
    XcmBuffer *buffer = [[XcmBuffer alloc] initWithHandle:bh device:self options:MTLResourceStorageModeShared];
    CFRetain(surface);
    gSurfaceBackings[IOSurfaceGetID(surface)] = { buffer, surface, root, size, now, mapped, mapped ? *offset : 0 };
    if (!gSurfaceBackingSweep) {
        gSurfaceBackingSweep = true;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)kSurfaceBackingKeepNs), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ xcmSweepSurfaceBackings(); });
    }
    return buffer;
}

// A texture over the surface's own pages; nil where the device does not import them.
static XcmTexture *xcmNewTextureOverIOSurface(id self, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane) {
    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return nil;
    uint8_t *root = (uint8_t *)IOSurfaceGetBaseAddress(surface);
    size_t alloc = IOSurfaceGetAllocSize(surface), page = (size_t)getpagesize();
    size_t planes = IOSurfaceGetPlaneCount(surface);
    uint8_t *base = planes ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(surface, plane) : root;
    size_t bpr = planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    if (!alloc || ((uintptr_t)root & (page - 1)) || (planes && plane >= planes) || base < root) return nil;
    if (!root && plane) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: surface %u has no address: no texture of its plane %lu", IOSurfaceGetID(surface), (unsigned long)plane);
        return nil;
    }
    uint64_t offset = (uint64_t)(base - root);
    XcmBuffer *backing = xcmSurfaceBacking(self, surface, root, (alloc + page - 1) & ~(page - 1), &offset);
    if (!backing) return nil;
    Xm2vBuffer *bh = backing->_handle;
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = MTLStorageModeShared;
    Xm2vTextureDesc td;
    xcmFillTextureDesc(copy, td);
    Xm2vTexture *t = xm2v_buffer_new_texture_with_iosurface_plane(bh, &td, offset, bpr, planes > 1);
    if (!t) {
        if (!root) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no texture over the mapped pages of surface %u: %{public}s", IOSurfaceGetID(surface), xm2v_last_error() ?: "?");
        if (xcmTraceOn()) fprintf(stderr, "XCM newTextureIOSurface: not over the surface's pages: %s\n", xm2v_last_error() ?: "?");
        return nil;
    }
    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:self descriptor:copy];
    if (!tex) return nil;
    CFRetain(surface);
    tex->_buffer = backing;
    tex->_iosurface = surface;
    tex->_iosurfacePlane = plane;
    tex->_iosurfaceInPlace = YES;
    return tex;
}

static id xcmDev_newTextureIOSurface(id self, SEL, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane) {
    if (xcmTraceOn()) fprintf(stderr, "XCM enter newTextureIOSurface desc=%p surf=%p plane=%lu\n", (__bridge void *)desc, surface, (unsigned long)plane);
    if (!gXm2vDevice || !desc) return nil;
    // Two-plane YCbCr IOSurface formats (YCBCR8_420_2P, YCBCR10_420_2P, etc.) are created over
    // a shared backing buffer via metal2vulkan-runtime's IoSurfacePlane + IoSurfaceYCbCr path.
    if (surface && xm2v_pixel_format_is_ycbcr((uint64_t)desc.pixelFormat)) {
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            void *rootBase = IOSurfaceGetBaseAddress(surface);
            size_t allocSz = IOSurfaceGetAllocSize(surface);
            size_t planeCount = IOSurfaceGetPlaneCount(surface);
            uint32_t surfFmt = IOSurfaceGetPixelFormat(surface);
            uint64_t surfW = IOSurfaceGetWidth(surface);
            uint64_t surfH = IOSurfaceGetHeight(surface);
            bool planar = (planeCount > 1);
            void *lumaBase = (planeCount > 0 && plane < planeCount) ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : rootBase;
            uint64_t lumaBpr = (planeCount > 0 && plane < planeCount) ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
            uint64_t lumaOff = (rootBase && lumaBase && (uintptr_t)lumaBase >= (uintptr_t)rootBase)
                ? (uint64_t)((uint8_t *)lumaBase - (uint8_t *)rootBase) : 0;
            uint64_t chromaOff = 0, chromaBpr = 0;
            if (planeCount > 1) {
                void *chromaBase = IOSurfaceGetBaseAddressOfPlane(surface, 1);
                chromaBpr = IOSurfaceGetBytesPerRowOfPlane(surface, 1);
                if (rootBase && chromaBase && (uintptr_t)chromaBase >= (uintptr_t)rootBase) {
                    chromaOff = (uint64_t)((uint8_t *)chromaBase - (uint8_t *)rootBase);
                }
            }
            char matBuf[64] = {};
            CFTypeRef matRef = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
            if (matRef) {
                if (CFGetTypeID(matRef) == CFStringGetTypeID()) {
                    CFStringGetCString((CFStringRef)matRef, matBuf, sizeof(matBuf), kCFStringEncodingUTF8);
                }
                CFRelease(matRef);
            }
            uint32_t seed = IOSurfaceGetSeed(surface);
            Xm2vBuffer *bh = (rootBase && allocSz > 0)
                ? xm2v_buffer_new(gXm2vDevice, allocSz, MTLResourceStorageModeShared, rootBase)
                : nullptr;
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
            if (bh) {
                XcmBuffer *backingBuf = [[XcmBuffer alloc] initWithHandle:bh device:self options:MTLResourceStorageModeShared];
                MTLTextureDescriptor *copy = [desc copy];
                copy.storageMode = MTLStorageModeShared;
                Xm2vTextureDesc td;
                xcmFillTextureDesc(copy, td);
                Xm2vTexture *t = xm2v_buffer_new_texture_with_iosurface_ycbcr(
                    bh, &td, lumaOff, lumaBpr, planar, surfFmt, plane, surfW, surfH,
                    chromaOff, chromaBpr, matBuf[0] ? matBuf : nullptr);
                if (t) {
                    XcmTexture *tex = [[XcmTexture alloc] initWithHandle:t device:self descriptor:copy];
                    if (tex) {
                        CFRetain(surface);
                        tex->_buffer = backingBuf;
                        tex->_iosurface = surface;
                        tex->_iosurfacePlane = plane;
                        tex->_iosurfaceSeed = seed;
                        tex->_iosurfaceSyncedIn = YES;
                        tex->_iosurfaceIsYCbCrBacking = YES;
                    }
                    return tex;
                } else {
                    static int sYcbcrFailLogs = 0;
                    if (sYcbcrFailLogs < 10) {
                        sYcbcrFailLogs++;
                        os_log_error(OS_LOG_DEFAULT,
                                     "XnuCpuMetal: newTextureIOSurface YCbCr failed (sid=0x%x surfFmt=0x%x plane=%lu descFmt=%lu %lux%lu luma=(%llu,%llu) chroma=(%llu,%llu) mat=%{public}s): %{public}s",
                                     IOSurfaceGetID(surface), surfFmt, (unsigned long)plane,
                                     (unsigned long)desc.pixelFormat, (unsigned long)desc.width, (unsigned long)desc.height,
                                     (unsigned long long)lumaOff, (unsigned long long)lumaBpr,
                                     (unsigned long long)chromaOff, (unsigned long long)chromaBpr,
                                     matBuf[0] ? matBuf : "(none)", xm2v_last_error() ?: "?");
                    }
                }
            }
        }
    }
    if (surface) {
        XcmTexture *over = xcmNewTextureOverIOSurface(self, desc, surface, plane);
        if (over) return over;
    }
    // Force Shared storage internally so replaceRegion/getBytes sync with IOSurface directly.
    MTLTextureDescriptor *copy = [desc copy];
    copy.storageMode = MTLStorageModeShared;
    XcmTexture *tex = xcmDev_newTexture(self, nullptr, copy);
    if (!tex) {
        static int sIosFailLogs = 0;
        if (sIosFailLogs < 20) {
            sIosFailLogs++;
            uint32_t sid = surface ? IOSurfaceGetID(surface) : 0;
            uint32_t pf = surface ? IOSurfaceGetPixelFormat(surface) : 0;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newTextureIOSurface failed (sid=0x%x surfFmt=0x%x plane=%lu descFmt=%lu %lux%lu usage=0x%lx origOpts=0x%lx)",
                         sid, pf, (unsigned long)plane, (unsigned long)desc.pixelFormat,
                         (unsigned long)desc.width, (unsigned long)desc.height,
                         (unsigned long)desc.usage, (unsigned long)desc.resourceOptions);
        }
    }
    if (xcmTraceOn()) fprintf(stderr, "XCM newTextureIOSurface -> %p surf=%p plane=%lu\n", (__bridge void *)tex, surface, (unsigned long)plane);
    if (tex && surface) {
        CFRetain(surface);
        tex->_iosurface = surface;
        tex->_iosurfacePlane = plane;
        [tex syncFromIOSurfaceIfNeeded];
    }
    return tex;
}
static id xcmDev_newTextureIOSurfaceSlice(id self, SEL, MTLTextureDescriptor *desc, IOSurfaceRef surface, NSUInteger plane, NSUInteger slice) {
    (void)slice;
    return xcmDev_newTextureIOSurface(self, nullptr, desc, surface, plane);
}
static id xcmDev_newLibraryFromNSData(id self, NSData *nsdata, const char *origin, NSError **error) {
    // Diagnostics: XCM_DUMP_METALLIB=<dir> keeps every library the process makes, by size and hash.
    if (const char *dumpDir = getenv("XCM_DUMP_METALLIB"); dumpDir && nsdata.length) {
        uint64_t h = 1469598103934665603ull;
        const uint8_t *p = (const uint8_t *)nsdata.bytes;
        for (NSUInteger i = 0; i < nsdata.length; i++) h = (h ^ p[i]) * 1099511628211ull;
        NSString *name = [@(origin ?: "lib").lastPathComponent stringByDeletingPathExtension];
        [nsdata writeToFile:[NSString stringWithFormat:@"%s/%@-%016llx.metallib", dumpDir, name, (unsigned long long)h] atomically:NO];
    }
    if (!gXm2vDevice || !nsdata || nsdata.length == 0) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibrary empty (origin=%{public}s data=%p len=%lu)",
                     origin ?: "?", (__bridge void *)nsdata, (unsigned long)nsdata.length);
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "empty library data");
        return nil;
    }
    Xm2vLibrary *lib = xm2v_library_new_with_data(gXm2vDevice, nsdata.bytes, nsdata.length);
    if (!lib) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: xm2v_library_new_with_data failed (origin=%{public}s len=%lu): %{public}s",
                     origin ?: "?", (unsigned long)nsdata.length, xm2v_last_error() ?: "?");
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Library load failed");
        return nil;
    }
    return [[XcmLibrary alloc] initWithHandle:lib device:self data:nsdata];
}
static id xcmDev_newLibraryWithData(id self, SEL, dispatch_data_t data, NSError **error) {
    if (!gXm2vDevice || !data) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Null library data");
        return nil;
    }
    const void *buf = nullptr;
    size_t len = 0;
    dispatch_data_t contig = dispatch_data_create_map(data, &buf, &len);
    NSData *nsdata = nil;
    if (contig && buf && len > 0) {
        // dispatch_data_t is toll-free bridged to NSData; avoid copying 187 MB default.metallib into dirty heap.
        nsdata = (NSData *)contig;
    } else {
        size_t total = dispatch_data_get_size(data);
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibraryWithData map returned empty (data=%p cls=%{public}s total=%zu buf=%p len=%zu)",
                     (__bridge void *)data, object_getClassName((id)data), total, buf, len);
        if (total > 0) {
            NSMutableData *flat = [NSMutableData dataWithCapacity:total];
            if (flat) {
                dispatch_data_apply(data, ^bool(dispatch_data_t, size_t, const void *ptr, size_t sz) {
                    [flat appendBytes:ptr length:sz];
                    return true;
                });
                nsdata = flat;
            }
        }
    }
    return xcmDev_newLibraryFromNSData(self, nsdata, "dispatch_data", error);
}
static id xcmDev_newLibraryWithURL(id self, SEL, NSURL *url, NSError **error) {
    if (!url) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, "Nil library URL");
        return nil;
    }
    NSData *nsdata = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:error];
    if (!nsdata) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newLibraryWithURL read failed (url=%{public}s): %{public}s",
                     url.path.UTF8String ?: "?", (error && *error) ? (*error).localizedDescription.UTF8String : "?");
        return nil;
    }
    return xcmDev_newLibraryFromNSData(self, nsdata, url.path.UTF8String ?: "url", error);
}
static id xcmDev_newLibraryWithFile(id self, SEL, NSString *filepath, NSError **error) {
    return xcmDev_newLibraryWithURL(self, nullptr, [NSURL fileURLWithPath:filepath], error);
}
static NSString *xcmQuoteArg(NSString *text) {
    if ([text rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@" \t\"\\'"]].location == NSNotFound)
        return text;
    NSString *escaped = [[text stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"]
        stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return [NSString stringWithFormat:@"\"%@\"", escaped];
}

static NSString *xcmCompileArguments(MTLCompileOptions *options) {
    // -w: warnings are not reported
    NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:@"--driver-mode=metal", @"-x", @"metal", @"-w", nil];
    NSUInteger version = (options && options.languageVersion) ? (NSUInteger)options.languageVersion : (NSUInteger)MTLLanguageVersion3_1;
    unsigned major = (unsigned)(version >> 16), minor = (unsigned)(version & 0xffff);
    [args addObject:[NSString stringWithFormat:(major >= 3 ? @"-std=metal%u.%u" : @"-std=macos-metal%u.%u"), major, minor]];
    SEL modeSel = sel_registerName("mathMode"), fnSel = sel_registerName("mathFloatingPointFunctions");
    NSString *modeName = nil, *fnName = nil;
    if (options && [options respondsToSelector:modeSel] && [options respondsToSelector:fnSel]) {
        switch (((NSInteger (*)(id, SEL))objc_msgSend)(options, modeSel)) {
            case MTLMathModeSafe: modeName = @"safe"; break;
            case MTLMathModeRelaxed: modeName = @"relaxed"; break;
            case MTLMathModeFast: modeName = @"fast"; break;
        }
        switch (((NSInteger (*)(id, SEL))objc_msgSend)(options, fnSel)) {
            case MTLMathFloatingPointFunctionsFast: fnName = @"fast"; break;
            case MTLMathFloatingPointFunctionsPrecise: fnName = @"precise"; break;
        }
    }
    if (modeName && fnName) {
        [args addObject:[@"-fmetal-math-mode=" stringByAppendingString:modeName]];
        [args addObject:[@"-fmetal-math-fp32-functions=" stringByAppendingString:fnName]];
    } else {
        BOOL fast = options ? ((BOOL (*)(id, SEL))objc_msgSend)(options, sel_registerName("fastMathEnabled")) : YES;
        [args addObject:fast ? @"-ffast-math" : @"-fno-fast-math"];
    }
    if (options.preserveInvariance) [args addObject:@"-fpreserve-invariance"];
    if (options.optimizationLevel == MTLLibraryOptimizationLevelSize) [args addObject:@"-Os"];
    [options.preprocessorMacros enumerateKeysAndObjectsUsingBlock:^(NSString *name, NSObject *value, BOOL *) {
        [args addObject:xcmQuoteArg([NSString stringWithFormat:@"-D%@=%@", name, value])];
    }];
    // Arguments a framework passes as they are, in the compiler's own syntax (MTLCompileOptions' private
    // additionalCompilerArguments). Core Image's CIKL kernels need them: their Metal source carries Core Image's
    // headers inline and -D__BUILDING_RUNTIME_COMPILE_HEADER__ turns off the #include of the files, which no
    // search path finds; without it every CIKL kernel failed to compile, and Photo Booth crashed at launch.
    SEL extraSel = sel_registerName("additionalCompilerArguments");
    if (options && [options respondsToSelector:extraSel]) {
        NSString *extra = ((NSString *(*)(id, SEL))objc_msgSend)(options, extraSel);
        if ([extra isKindOfClass:[NSString class]] && extra.length) [args addObject:extra];
    }
    return [args componentsJoinedByString:@" "];
}

static id xcmDev_newDefaultLibraryWithBundle(id self, SEL, NSBundle *bundle, NSError **error) {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound, "Bundle has no default.metallib");
        return nil;
    }
    return xcmDev_newLibraryWithURL(self, nullptr, url, error);
}
static id xcmDev_newDefaultLibrary(id self, SEL) {
    return xcmDev_newDefaultLibraryWithBundle(self, nullptr, [NSBundle mainBundle], nil);
}
static id xcmDev_newLibraryWithSource(id self, SEL, NSString *source, MTLCompileOptions *options, NSError **error) {
    if (!source) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Nil source");
        return nil;
    }
    NSData *text = [source dataUsingEncoding:NSUTF8StringEncoding];
    NSString *argStr = xcmCompileArguments(options);
    const char *argC = argStr.UTF8String ?: "";
    uint64_t sourceBytes = (text.length + 1 + 3) & ~uint64_t(3);
    uint64_t optionBytes = strlen(argC) + 1;
    std::vector<uint8_t> req(16 + sourceBytes + optionBytes, 0);
    memcpy(req.data(), &sourceBytes, 8);
    memcpy(req.data() + 8, &optionBytes, 8);
    memcpy(req.data() + 16, text.bytes, text.length);
    memcpy(req.data() + 16 + sourceBytes, argC, optionBytes);
    NSString *failure = nil;
    NSData *metallib = xcmCodeGenRequest(13, req, &failure);
    if (!metallib) {
        if (xcmTraceOn()) fprintf(stderr, "XCM newLibraryWithSource failed: %s\n", failure.UTF8String ?: "?");
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey: failure ?: @"Metal source compilation failed"}];
        return nil;
    }
    // A source that compiles leaves `error` nil, warnings or not, as a Mac's own device does
    return xcmDev_newLibraryFromNSData(self, metallib, "source", error);
}
static void xcmDev_newLibraryWithSourceAsync(id self, SEL, NSString *source, MTLCompileOptions *options, MTLNewLibraryCompletionHandler handler) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = xcmDev_newLibraryWithSource(self, nullptr, source, options, &err);
        if (handler) handler(lib, err);
    });
}
static id xcmDev_newLibraryWithStitched(id self, SEL, MTLStitchedLibraryDescriptor *d, NSError **error) {
    NSArray<MTLFunctionStitchingGraph *> *graphs = d.functionGraphs;
    NSArray<id<MTLFunction>> *functions = d.functions;
    if (!graphs.count || !functions.count) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Stitched library needs graphs and functions");
        return nil;
    }
    NSString *dag = [(id<XcmOriginalStitching>)self newDagStringWithGraphs:graphs];
    return xcmDev_newLibraryWithDAGText(self, dag, functions, error);
}
// A stitched library from Metal's DAG text and its input functions, through MTLCompiler's stitching codegen.
// newLibraryWithDAG:functions:error: takes it directly (MPS: MPSLibrary::CreateUberShaderKey); _MTLDevice's
// own sends the plugin's functions to Metal's stitching request, which asks each for -bitCodeOffset and
// aborts (Geekbench 7 Metal, Background Blur).
static id xcmDev_newLibraryWithDAGText(id self, NSString *dag, NSArray<id<MTLFunction>> *functions, NSError **error) {
    if (!dag.length || !functions.count) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Empty stitching DAG text");
        return nil;
    }
    std::vector<uint8_t> req;
    auto pushWord = [&](uint32_t v) {
        const uint8_t *b = (const uint8_t *)&v;
        req.insert(req.end(), b, b + 4);
    };
    const char *text = dag.UTF8String;
    pushWord(0x64616720); // 'dag '
    req.insert(req.end(), text, text + strlen(text) + 1);
    pushWord(0x6e756d66); // 'numf'
    pushWord((uint32_t)functions.count);
    for (id fn in functions) {
        NSData *bc = [fn isKindOfClass:[XcmFunction class]] ? xcmExtractFunctionBitcode((XcmFunction *)fn) : nil;
        if (!bc) {
            if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Missing bitcode for stitched function");
            return nil;
        }
        pushWord(0x62697463); // 'bitc'
        pushWord((uint32_t)bc.length);
        const uint8_t *b = (const uint8_t *)bc.bytes;
        req.insert(req.end(), b, b + bc.length);
    }
    // macOS 27 MTLCompilerObject::stitchFunctionDag trailing slots
    pushWord(0x6e756d73); pushWord(0); // 'nums'
    pushWord(0x7074666d); pushWord(0); // 'ptfm'
    pushWord(0x61726964); pushWord(0); // 'arid'

    NSString *failure = nil;
    NSData *metallib = xcmCodeGenRequest(14, req, &failure);
    if (!metallib) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain
                                                code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey: failure ?: @"Stitched library compilation failed"}];
        return nil;
    }
    return xcmDev_newLibraryFromNSData(self, metallib, "stitched", error);
}
static id xcmDev_newLibraryWithDAG(id self, SEL, NSString *dag, NSArray<id<MTLFunction>> *functions, NSError **error) {
    return xcmDev_newLibraryWithDAGText(self, dag, functions, error);
}
static id xcmDev_newLibraryWithStitchedArchive(id self, SEL, MTLStitchedLibraryDescriptor *d, id, NSError **error) {
    return xcmDev_newLibraryWithStitched(self, nullptr, d, error);
}
static void xcmDev_newLibraryWithStitchedAsync(id self, SEL, MTLStitchedLibraryDescriptor *d, MTLNewLibraryCompletionHandler handler) {
    NSError *err = nil;
    id<MTLLibrary> lib = xcmDev_newLibraryWithStitched(self, nullptr, d, &err);
    if (handler) handler(lib, err);
}
#include "XnuCpuMetalGL.h"
#include "XnuCpuMetalGLDrawable.h"
static id xcmDev_newComputePSO(id self, SEL, id<MTLFunction> fn, NSError **error) {
    fn = xcmDeviceFunction(self, fn);
    if (!gXm2vDevice || ![fn isKindOfClass:[XcmFunction class]] || !((XcmFunction *)fn)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid function");
        return nil;
    }
    Xm2vComputePipeline *pso = xm2v_compute_pipeline_new(gXm2vDevice, ((XcmFunction *)fn)->_handle);
    if (!pso) {
        static int sCpsoFailLogs = 0;
        if (sCpsoFailLogs < 20) {
            sCpsoFailLogs++;
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newComputePSO failed (fn=%{public}s): %{public}s",
                         fn.name.UTF8String ?: "?", xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        fprintf(stderr, "XCM newComputePSO(%s) -> %p err=%s\n",
                fn.name.UTF8String ?: "?", (void *)pso, pso ? "ok" : xm2v_last_error());
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Compute PSO failed");
        return nil;
    }
    return [[XcmComputePipeline alloc] initWithHandle:pso device:self];
}
static id xcmDev_newComputePSOOpts(id self, SEL, id<MTLFunction> fn, MTLPipelineOption opts, MTLComputePipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    if (xcmWantsReflection(opts, refl) && xcmComputeReflectedFn()) {
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = fn;
        return xcmDev_newComputePSODesc(self, nullptr, desc, opts, refl, error);
    }
    return xcmDev_newComputePSO(self, nullptr, fn, error);
}
static void xcmCollectLinkedFunctions(MTLLinkedFunctions *linked,
                                      std::vector<Xm2vFunction *> &pubOut,
                                      std::vector<Xm2vFunction *> &privOut) {
    if (!linked) return;
    auto push = [](NSArray<id<MTLFunction>> *arr, std::vector<Xm2vFunction *> &dst) {
        for (id fn in arr) {
            if ([fn isKindOfClass:[XcmFunction class]] && ((XcmFunction *)fn)->_handle)
                dst.push_back(((XcmFunction *)fn)->_handle);
        }
    };
    push(linked.functions, pubOut);
    push(linked.binaryFunctions, pubOut);
    push(linked.privateFunctions, privOut);
}

static id xcmDev_newComputePSODesc(id self, SEL, MTLComputePipelineDescriptor *desc, MTLPipelineOption opts, MTLComputePipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    id<MTLFunction> stated = desc.computeFunction, made = xcmDeviceFunction(self, stated);
    if (made != stated) { desc = [desc copy]; desc.computeFunction = made; }
    if (!gXm2vDevice || !desc || ![desc.computeFunction isKindOfClass:[XcmFunction class]] || !((XcmFunction *)desc.computeFunction)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid compute pipeline descriptor");
        return nil;
    }
    std::vector<Xm2vFunction *> pubLinked, privLinked;
    xcmCollectLinkedFunctions(desc.linkedFunctions, pubLinked, privLinked);
    char *reflJson = nullptr;
    Xm2vComputePipeline *pso = nullptr;
    bool makePlain = true;
    if (xcmWantsReflection(opts, refl) && xcmComputeReflectedFn()) {
        pso = xcmComputeReflectedFn()(
            gXm2vDevice, ((XcmFunction *)desc.computeFunction)->_handle,
            pubLinked.empty() ? nullptr : pubLinked.data(), (uint32_t)pubLinked.size(),
            privLinked.empty() ? nullptr : privLinked.data(), (uint32_t)privLinked.size(),
            (uint64_t)opts, &reflJson);
        // Only a refused reflection retries without one; a real failure is reported below.
        makePlain = !pso && xcmReflectionRefused();
    }
    if (makePlain) pso = (pubLinked.empty() && privLinked.empty())
        ? xm2v_compute_pipeline_new(gXm2vDevice, ((XcmFunction *)desc.computeFunction)->_handle)
        : xm2v_compute_pipeline_new_with_linked(
              gXm2vDevice, ((XcmFunction *)desc.computeFunction)->_handle,
              pubLinked.empty() ? nullptr : pubLinked.data(), (uint32_t)pubLinked.size(),
              privLinked.empty() ? nullptr : privLinked.data(), (uint32_t)privLinked.size());
    if (!pso) {
        static int sCpsoDescFailLogs = 0;
        if (sCpsoDescFailLogs < 20) {
            sCpsoDescFailLogs++;
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newComputePSODesc failed (fn=%{public}s): %{public}s",
                         desc.computeFunction.name.UTF8String ?: "?", xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        fprintf(stderr, "XCM newComputePSODesc(%s, linked=%zu+%zu) -> %p err=%s\n",
                desc.computeFunction.name.UTF8String ?: "?", pubLinked.size(), privLinked.size(),
                (void *)pso, pso ? "ok" : xm2v_last_error());
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Compute PSO failed");
        return nil;
    }
    if (NSDictionary *r = xcmReflParse(reflJson)) {
        XcmComputePipelineReflection *x = [XcmComputePipelineReflection new];
        x->_xBindings = xcmReflBindings(r[@"bindings"]);
        x->_xReturn = xcmGLReturnData(stated);
        if (xcmTraceOn())
            fprintf(stderr, "XCM newComputePSODesc reflection(%s): %s\n",
                    desc.computeFunction.name.UTF8String ?: "?", reflJson);
        if (refl) *refl = x;
    }
    xcmReflFree(reflJson);
    return [[XcmComputePipeline alloc] initWithHandle:pso device:self];
}
static void xcmDev_newComputePSOAsync(id self, SEL, id<MTLFunction> fn, void (^handler)(id<MTLComputePipelineState>, NSError *)) {
    NSError *err = nil;
    id pso = xcmDev_newComputePSO(self, nullptr, fn, &err);
    if (handler) handler(pso, err);
}
// _MTLDevice implements the remaining compute entry points itself and returns nil
// without an error for a plugin device; route them all to the descriptor path.
// QuartzCore's compute_average_luma uses newComputePipelineStateWithDescriptor:error:.
static id xcmDev_newComputePSODescErr(id self, SEL, MTLComputePipelineDescriptor *desc, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev_newComputePSODescErr(id self, SEL, MTLComputePipelineDescriptor *desc, NSError **error) {
    return xcmDev_newComputePSODesc(self, nullptr, desc, MTLPipelineOptionNone, nullptr, error);
}
static void xcmDev_newComputePSODescAsync(id self, SEL, MTLComputePipelineDescriptor *desc, void (^handler)(id<MTLComputePipelineState>, NSError *)) {
    NSError *err = nil;
    id pso = xcmDev_newComputePSODesc(self, nullptr, desc, MTLPipelineOptionNone, nullptr, &err);
    if (handler) handler(pso, err);
}
static void xcmDev_newComputePSODescOptsAsync(id self, SEL, MTLComputePipelineDescriptor *desc, MTLPipelineOption opts,
                                              void (^handler)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *)) {
    NSError *err = nil;
    MTLComputePipelineReflection *refl = nil;
    id pso = xcmDev_newComputePSODesc(self, nullptr, desc, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static void xcmDev_newComputePSOOptsAsync(id self, SEL, id<MTLFunction> fn, MTLPipelineOption opts,
                                          void (^handler)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *)) {
    NSError *err = nil;
    MTLComputePipelineReflection *refl = nil;
    id pso = xcmDev_newComputePSOOpts(self, nullptr, fn, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static id xcmNewRenderPSO(id self, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                          MTLRenderPipelineReflection **refl, NSError **error) NS_RETURNS_RETAINED;
static id xcmNewRenderPSO(id self, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                          MTLRenderPipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    // RenderBox draws with one pipeline for everything while the ones for the shapes at hand compile. Its fragment function
    // reads the pixel it writes, for the fragments of one draw that overlap too, in their order. NVIDIA's Vulkan driver has
    // no such order (VK_EXT_rasterization_order_attachment_access), so glyphs came out filled and in blocks, and an icon
    // drawn that way stays in the icon cache. Without this pipeline RenderBox waits for the others.
    if ([desc.vertexFunction.name isEqualToString:@"uber_vertex"]) {
        // Not xcmError, which logs: every process that draws with RenderBox asks for it
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey: @"overlapping fragments of a draw are not ordered"}];
        return nil;
    }
    id<MTLFunction> statedVertex = desc.vertexFunction, statedFragment = desc.fragmentFunction;
    id<MTLFunction> madeVertex = xcmDeviceFunction(self, statedVertex), madeFragment = xcmDeviceFunction(self, statedFragment);
    if (statedFragment && !madeFragment) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "GLSL fragment function");
        return nil;
    }
    if (madeVertex != statedVertex || madeFragment != statedFragment) {
        desc = [desc copy];
        desc.vertexFunction = madeVertex;
        desc.fragmentFunction = madeFragment;
    }
    const bool wantRefl = xcmWantsReflection(opts, refl) && xcmRenderReflectedFn();
    char *reflJson = nullptr;
    auto makePSO = [&](const Xm2vRenderPipelineDesc *d) -> Xm2vRenderPipeline * {
        if (!wantRefl) return xm2v_render_pipeline_new(gXm2vDevice, d);
        xcmReflFree(reflJson);
        reflJson = nullptr;
        Xm2vRenderPipeline *made = xcmRenderReflectedFn()(gXm2vDevice, d, (uint64_t)opts, &reflJson);
        // A reflection metal2vulkan cannot answer must not cost the pipeline: make it
        // without one, as before reflection was answered at all.
        if (!made && xcmReflectionRefused()) {
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: no reflection (v=%{public}s f=%{public}s): %{public}s",
                         desc.vertexFunction.name.UTF8String ?: "?", desc.fragmentFunction.name.UTF8String ?: "-", xm2v_last_error());
            made = xm2v_render_pipeline_new(gXm2vDevice, d);
        }
        return made;
    };
    if (!gXm2vDevice || !desc || ![desc.vertexFunction isKindOfClass:[XcmFunction class]] || !((XcmFunction *)desc.vertexFunction)->_handle) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorInternal, "Invalid render pipeline descriptor");
        return nil;
    }
    Xm2vRenderPipelineDesc rd = {};
    rd.vertex_function = ((XcmFunction *)desc.vertexFunction)->_handle;
    if (desc.fragmentFunction && [desc.fragmentFunction isKindOfClass:[XcmFunction class]])
        rd.fragment_function = ((XcmFunction *)desc.fragmentFunction)->_handle;
    std::vector<Xm2vFunction *> vPub, vPriv, fPub, fPriv;
    xcmCollectLinkedFunctions(desc.vertexLinkedFunctions, vPub, vPriv);
    xcmCollectLinkedFunctions(desc.fragmentLinkedFunctions, fPub, fPriv);
    rd.vertex_linked_functions = vPub.empty() ? nullptr : vPub.data();
    rd.vertex_linked_function_count = (uint32_t)vPub.size();
    rd.vertex_private_linked_functions = vPriv.empty() ? nullptr : vPriv.data();
    rd.vertex_private_linked_function_count = (uint32_t)vPriv.size();
    rd.fragment_linked_functions = fPub.empty() ? nullptr : fPub.data();
    rd.fragment_linked_function_count = (uint32_t)fPub.size();
    rd.fragment_private_linked_functions = fPriv.empty() ? nullptr : fPriv.data();
    rd.fragment_private_linked_function_count = (uint32_t)fPriv.size();
    rd.color_attachment_count = 8;
    for (int i = 0; i < 8; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (ca && ca.pixelFormat != MTLPixelFormatInvalid) {
            rd.color_attachments[i].pixel_format = (uint64_t)ca.pixelFormat;
            rd.color_attachments[i].blending_enabled = ca.isBlendingEnabled;
            rd.color_attachments[i].rgb_blend_op = (uint64_t)ca.rgbBlendOperation;
            rd.color_attachments[i].alpha_blend_op = (uint64_t)ca.alphaBlendOperation;
            rd.color_attachments[i].src_rgb_blend = (uint64_t)ca.sourceRGBBlendFactor;
            rd.color_attachments[i].dst_rgb_blend = (uint64_t)ca.destinationRGBBlendFactor;
            rd.color_attachments[i].src_alpha_blend = (uint64_t)ca.sourceAlphaBlendFactor;
            rd.color_attachments[i].dst_alpha_blend = (uint64_t)ca.destinationAlphaBlendFactor;
            rd.color_attachments[i].write_mask = (uint64_t)ca.writeMask;
        }
    }
    rd.depth_attachment_pixel_format = (uint64_t)desc.depthAttachmentPixelFormat;
    rd.stencil_attachment_pixel_format = (uint64_t)desc.stencilAttachmentPixelFormat;
    rd.sample_count = desc.rasterSampleCount;
    rd.alpha_to_coverage = desc.isAlphaToCoverageEnabled;
    rd.alpha_to_one = desc.isAlphaToOneEnabled;
    rd.rasterization_enabled = desc.isRasterizationEnabled;
    rd.input_primitive_topology = (uint64_t)desc.inputPrimitiveTopology;
    std::vector<Xm2vVertexAttribute> vattrs;
    std::vector<Xm2vVertexLayout> vlayouts;
    if (MTLVertexDescriptor *vd = desc.vertexDescriptor) {
        for (NSUInteger i = 0; i < 31; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (a && a.format != MTLVertexFormatInvalid) {
                Xm2vVertexAttribute xa = {};
                xa.index = (uint32_t)i;
                xa.format = (uint64_t)a.format;
                xa.offset = (uint32_t)a.offset;
                xa.buffer_index = (uint32_t)a.bufferIndex;
                vattrs.push_back(xa);
            }
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            if (l && (l.stride != 0 || l.stride == MTLBufferLayoutStrideDynamic)) {
                Xm2vVertexLayout xl = {};
                xl.index = (uint32_t)i;
                xl.dynamic_stride = (l.stride == MTLBufferLayoutStrideDynamic);
                xl.stride = xl.dynamic_stride ? 0 : (uint64_t)l.stride;
                xl.step_function = (uint64_t)l.stepFunction;
                xl.step_rate = (uint32_t)l.stepRate;
                vlayouts.push_back(xl);
            }
        }
        // A layout no attribute names is no part of the pipeline, but the translator refuses it. Blender's polyline
        // shaders read their vertices from a storage buffer and still leave layout 0 with a stride.
        vlayouts.erase(std::remove_if(vlayouts.begin(), vlayouts.end(), [&](const Xm2vVertexLayout &l) {
            return std::none_of(vattrs.begin(), vattrs.end(),
                                [&](const Xm2vVertexAttribute &a) { return a.buffer_index == l.index; });
        }), vlayouts.end());
    }
    rd.vertex_attributes = vattrs.empty() ? nullptr : vattrs.data();
    rd.vertex_attribute_count = (uint32_t)vattrs.size();
    rd.vertex_layouts = vlayouts.empty() ? nullptr : vlayouts.data();
    rd.vertex_layout_count = (uint32_t)vlayouts.size();
    Xm2vRenderPipeline *pso = makePSO(&rd);
    if (!pso) {
        // Retry once with unspecified declared function constants defaulted to zero
        // (QuartzCore/RenderBox omit default-false constants that gate stage_in attributes / color inputs).
        auto rebuildZeroRest = [](id fnObj) -> Xm2vFunction * {
            if (!fnObj || ![fnObj isKindOfClass:[XcmFunction class]]) return nullptr;
            XcmFunction *xf = (XcmFunction *)fnObj;
            if (!xf->_library || !xf->_library->_handle) return nullptr;
            NSString *srcName = xf->_sourceName ?: xf->_name;
            if (!srcName) return nullptr;
            std::vector<Xm2vConstant> constants;
            std::deque<std::string> nameStorage;
            std::deque<std::vector<uint8_t>> byteStorage;
            xcmExtractConstants(xf->_constantValues, constants, nameStorage, byteStorage);
            return xm2v_library_new_function_specialized_zero_rest(
                xf->_library->_handle, srcName.UTF8String,
                constants.empty() ? nullptr : constants.data(), (uint32_t)constants.size());
        };
        Xm2vFunction *zv = rebuildZeroRest(desc.vertexFunction);
        Xm2vFunction *zf = desc.fragmentFunction ? rebuildZeroRest(desc.fragmentFunction) : nullptr;
        if (zv || zf) {
            Xm2vRenderPipelineDesc rd2 = rd;
            if (zv) rd2.vertex_function = zv;
            if (zf) rd2.fragment_function = zf;
            pso = makePSO(&rd2);
            if (xcmTraceOn()) {
                fprintf(stderr, "XCM newRenderPSO zeroRest retry(v=%s,f=%s) -> %p err=%s\n",
                        desc.vertexFunction.name.UTF8String ?: "?",
                        desc.fragmentFunction.name.UTF8String ?: "-",
                        (void *)pso, pso ? "ok" : xm2v_last_error());
            }
            if (zv) xm2v_function_release(zv);
            if (zf) xm2v_function_release(zf);
        }
    }
    // If Metal's vertex/fragment shader declares a stage_in attribute or color input attachment
    // that the descriptor omitted (e.g. QuartzCore Vfx unused attribute 4, or sparse RenderBox
    // color attachments), fill the missing slot with a safe default and retry.
    for (int attempt = 0; !pso && attempt < 8; attempt++) {
        const char *err = xm2v_last_error();
        if (!err) break;
        unsigned missingIdx = 0;
        if (const char *va = strstr(err, "InvalidDescriptor(VertexAttribute { attribute: ")) {
            if (sscanf(va, "InvalidDescriptor(VertexAttribute { attribute: %u", &missingIdx) == 1 && missingIdx < 31) {
                bool exists = false;
                for (const auto &a : vattrs) if (a.index == missingIdx) { exists = true; break; }
                if (exists) break;
                uint32_t bufIdx = vlayouts.empty() ? 0 : vlayouts[0].index;
                if (vlayouts.empty()) {
                    Xm2vVertexLayout xl = {};
                    xl.index = 0; xl.stride = 16; xl.step_function = (uint64_t)MTLVertexStepFunctionConstant; xl.step_rate = 0;
                    vlayouts.push_back(xl);
                }
                Xm2vVertexAttribute xa = {};
                xa.index = missingIdx;
                xa.format = (uint64_t)MTLVertexFormatFloat4;
                xa.offset = 0;
                xa.buffer_index = bufIdx;
                vattrs.push_back(xa);
                rd.vertex_attributes = vattrs.data();
                rd.vertex_attribute_count = (uint32_t)vattrs.size();
                rd.vertex_layouts = vlayouts.data();
                rd.vertex_layout_count = (uint32_t)vlayouts.size();
                pso = makePSO(&rd);
                if (xcmTraceOn()) fprintf(stderr, "XCM newRenderPSO missing-vattr(%u) retry -> %p err=%s\n", missingIdx, (void *)pso, pso ? "ok" : xm2v_last_error());
                continue;
            }
        }
        if (const char *ca = strstr(err, "InvalidDescriptor(ColorAttachment { index: ")) {
            if (sscanf(ca, "InvalidDescriptor(ColorAttachment { index: %u", &missingIdx) == 1 && missingIdx < 8) {
                if (rd.color_attachments[missingIdx].pixel_format != 0) break;
                uint64_t fallbackFmt = rd.color_attachments[0].pixel_format ? rd.color_attachments[0].pixel_format : (uint64_t)MTLPixelFormatRGBA16Float;
                rd.color_attachments[missingIdx].pixel_format = fallbackFmt;
                rd.color_attachments[missingIdx].write_mask = (uint64_t)MTLColorWriteMaskAll;
                pso = makePSO(&rd);
                if (xcmTraceOn()) fprintf(stderr, "XCM newRenderPSO missing-color(%u) retry -> %p err=%s\n", missingIdx, (void *)pso, pso ? "ok" : xm2v_last_error());
                continue;
            }
        }
        break;
    }
    if (!pso) {
        static int sPsoFailLogs = 0;
        if (sPsoFailLogs < 20) {
            sPsoFailLogs++;
            os_log_error(OS_LOG_DEFAULT,
                         "XnuCpuMetal: newRenderPSO failed (v=%{public}s f=%{public}s fmt0=%llu): %{public}s",
                         desc.vertexFunction.name.UTF8String ?: "?",
                         desc.fragmentFunction.name.UTF8String ?: "-",
                         (unsigned long long)rd.color_attachments[0].pixel_format,
                         xm2v_last_error() ?: "?");
        }
    }
    if (xcmTraceOn() || !pso) {
        const auto &c0 = rd.color_attachments[0];
        fprintf(stderr, "XCM newRenderPSO(v=%s,f=%s, fmt0=%llu blend=%d[op=%llu/%llu rgb=%llu,%llu a=%llu,%llu] mask=0x%llx, vl=%zu+%zu, fl=%zu+%zu) -> %p err=%s\n",
                desc.vertexFunction.name.UTF8String ?: "?",
                desc.fragmentFunction.name.UTF8String ?: "-",
                (unsigned long long)c0.pixel_format, (int)c0.blending_enabled,
                (unsigned long long)c0.rgb_blend_op, (unsigned long long)c0.alpha_blend_op,
                (unsigned long long)c0.src_rgb_blend, (unsigned long long)c0.dst_rgb_blend,
                (unsigned long long)c0.src_alpha_blend, (unsigned long long)c0.dst_alpha_blend,
                (unsigned long long)c0.write_mask,
                vPub.size(), vPriv.size(), fPub.size(), fPriv.size(),
                (void *)pso, pso ? "ok" : xm2v_last_error());
        if (!pso && !vattrs.empty()) {
            fprintf(stderr, "  vattrs(%zu):", vattrs.size());
            for (const auto &a : vattrs) fprintf(stderr, " [idx=%u fmt=%llu off=%u buf=%u]", a.index, a.format, a.offset, a.buffer_index);
            fprintf(stderr, "\n  vlayouts(%zu):", vlayouts.size());
            for (const auto &l : vlayouts) fprintf(stderr, " [idx=%u stride=%llu dyn=%d step=%llu rate=%u]", l.index, l.stride, l.dynamic_stride, l.step_function, l.step_rate);
            fprintf(stderr, "\n");
        }
        if (!pso && desc.fragmentLinkedFunctions) {
            MTLLinkedFunctions *fl = desc.fragmentLinkedFunctions;
            fprintf(stderr, "  fl.functions=%lu binary=%lu private=%lu groups=%lu\n",
                    (unsigned long)fl.functions.count, (unsigned long)fl.binaryFunctions.count,
                    (unsigned long)fl.privateFunctions.count, (unsigned long)fl.groups.count);
            for (id fn in fl.functions)
                fprintf(stderr, "    fn: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
            for (id fn in fl.privateFunctions)
                fprintf(stderr, "    priv: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
            for (id fn in fl.binaryFunctions)
                fprintf(stderr, "    bin: %s (%s)\n", object_getClassName(fn), [fn respondsToSelector:@selector(name)] ? [[fn name] UTF8String] : "?");
        }
    }
    if (!pso) {
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Render PSO failed");
        return nil;
    }
    XcmRenderPipeline *rp = [[XcmRenderPipeline alloc] initWithHandle:pso device:self];
    if (rp) {
        rp->_vName = [desc.vertexFunction.name copy];
        rp->_fName = [desc.fragmentFunction.name copy];
        rp->_blendEnabled = rd.color_attachments[0].blending_enabled ? YES : NO;
        rp->_writeMask = rd.color_attachments[0].write_mask;
    }
    if (NSDictionary *r = xcmReflParse(reflJson)) {
        XcmRenderPipelineReflection *x = [XcmRenderPipelineReflection new];
        x->_xVertex = xcmReflBindings(r[@"vertex"]);
        x->_xFragment = xcmReflBindings(r[@"fragment"]);
        x->_xTile = @[];
        x->_xVertexReturn = xcmGLReturnData(statedVertex);
        x->_xFragmentReturn = xcmGLReturnData(statedFragment);
        if (xcmTraceOn())
            fprintf(stderr, "XCM newRenderPSO reflection(v=%s,f=%s): %s\n",
                    desc.vertexFunction.name.UTF8String ?: "?", desc.fragmentFunction.name.UTF8String ?: "-", reflJson);
        if (rp && refl) *refl = x;
    }
    xcmReflFree(reflJson);
    return rp;
}
static id xcmDev_newRenderPSO(id self, SEL, MTLRenderPipelineDescriptor *desc, NSError **error) {
    return xcmNewRenderPSO(self, desc, MTLPipelineOptionNone, nullptr, error);
}
static id xcmDev_newRenderPSOOpts(id self, SEL, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opts, MTLRenderPipelineReflection **refl, NSError **error) {
    return xcmNewRenderPSO(self, desc, opts, refl, error);
}
static void xcmDev_newRenderPSOAsync(id self, SEL, MTLRenderPipelineDescriptor *desc, void (^handler)(id<MTLRenderPipelineState>, NSError *)) {
    NSError *err = nil;
    id pso = xcmDev_newRenderPSO(self, nullptr, desc, &err);
    if (handler) handler(pso, err);
}
static void xcmDev_newRenderPSOOptsAsync(id self, SEL, MTLRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                                         void (^handler)(id<MTLRenderPipelineState>, MTLRenderPipelineReflection *, NSError *)) {
    NSError *err = nil;
    MTLRenderPipelineReflection *refl = nil;
    id pso = xcmNewRenderPSO(self, desc, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static id xcmDev_newSampler(id self, SEL, MTLSamplerDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    Xm2vSamplerDesc sd = {};
    sd.min_filter = (uint64_t)desc.minFilter;
    sd.mag_filter = (uint64_t)desc.magFilter;
    sd.mip_filter = (uint64_t)desc.mipFilter;
    sd.s_address_mode = (uint64_t)desc.sAddressMode;
    sd.t_address_mode = (uint64_t)desc.tAddressMode;
    sd.r_address_mode = (uint64_t)desc.rAddressMode;
    sd.max_anisotropy = desc.maxAnisotropy;
    sd.compare_function = (uint64_t)desc.compareFunction;
    sd.lod_min_clamp = desc.lodMinClamp;
    sd.lod_max_clamp = desc.lodMaxClamp;
    sd.normalized_coordinates = desc.normalizedCoordinates;
    sd.border_color = (uint64_t)desc.borderColor;
    // One sampler for equal descriptors while it lives. A sampler takes one of the device's 3,999 indices, and an app
    // may ask for the same few over and over: Blender makes about 7,500 at launch, 194 of them different.
    static std::mutex lock;
    static std::unordered_map<std::string, __weak XcmSampler *> samplers;
    std::string key;
    auto add = [&](const auto &field) { key.append((const char *)&field, sizeof(field)); };
    add(sd.min_filter); add(sd.mag_filter); add(sd.mip_filter);
    add(sd.s_address_mode); add(sd.t_address_mode); add(sd.r_address_mode);
    add(sd.max_anisotropy); add(sd.compare_function); add(sd.lod_min_clamp); add(sd.lod_max_clamp);
    add(sd.normalized_coordinates); add(sd.border_color);
    const void *owner = (__bridge const void *)self;
    add(owner);
    std::lock_guard<std::mutex> guard(lock);
    if (XcmSampler *kept = samplers[key]) return kept;
    Xm2vSampler *s = xm2v_sampler_new(gXm2vDevice, &sd);
    if (!s) return nil;
    XcmSampler *made = [[XcmSampler alloc] initWithHandle:s device:self];
    samplers[key] = made;
    return made;
}
static id xcmDev_newDepthStencil(id self, SEL, MTLDepthStencilDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    Xm2vDepthStencilDesc dsd = {};
    dsd.depth_compare_function = (uint64_t)desc.depthCompareFunction;
    dsd.depth_write_enabled = desc.isDepthWriteEnabled;
    auto fillStencil = [](MTLStencilDescriptor *s, Xm2vStencilDesc &dst) {
        if (!s) return;
        dst.enabled = true;
        dst.stencil_compare_function = (uint64_t)s.stencilCompareFunction;
        dst.stencil_failure_operation = (uint64_t)s.stencilFailureOperation;
        dst.depth_failure_operation = (uint64_t)s.depthFailureOperation;
        dst.depth_stencil_pass_operation = (uint64_t)s.depthStencilPassOperation;
        dst.read_mask = s.readMask;
        dst.write_mask = s.writeMask;
    };
    fillStencil(desc.frontFaceStencil, dsd.front_face_stencil);
    fillStencil(desc.backFaceStencil, dsd.back_face_stencil);
    Xm2vDepthStencil *ds = xm2v_depth_stencil_new(gXm2vDevice, &dsd);
    if (!ds) return nil;
    XcmDepthStencil *state = [[XcmDepthStencil alloc] initWithHandle:ds device:self];
    state->_writesDepth = desc.isDepthWriteEnabled;
    state->_readsDepth = desc.depthCompareFunction != MTLCompareFunctionAlways && desc.depthCompareFunction != MTLCompareFunctionNever;
    for (MTLStencilDescriptor *s : {desc.frontFaceStencil, desc.backFaceStencil}) {
        if (!s) continue;
        state->_readsStencil |= s.stencilCompareFunction != MTLCompareFunctionAlways && s.stencilCompareFunction != MTLCompareFunctionNever;
        state->_writesStencil |= s.writeMask && (s.stencilFailureOperation || s.depthFailureOperation || s.depthStencilPassOperation);
    }
    return state;
}
static id xcmDev_newEvent(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vEvent *ev = xm2v_event_new(gXm2vDevice);
    return ev ? [[XcmEvent alloc] initWithHandle:ev device:self] : nil;
}
static id xcmDev_newSharedEvent(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vSharedEvent *ev = xm2v_shared_event_new(gXm2vDevice);
    return ev ? [[XcmSharedEvent alloc] initWithHandle:ev device:self] : nil;
}
static id xcmDev_newSharedEventOpts(id self, SEL, NSUInteger options) {
    (void)options;
    return xcmDev_newSharedEvent(self, nullptr);
}
static id xcmDev_newSharedEventWithHandle(id self, SEL, MTLSharedEventHandle *handle) {
    if (!gXm2vDevice || !handle || ![(id)handle isKindOfClass:[XcmSharedEventHandle class]]) return nil;
    Xm2vSharedEvent *ev = xm2v_shared_event_new_with_handle(gXm2vDevice, ((XcmSharedEventHandle *)handle)->_handle);
    return ev ? [[XcmSharedEvent alloc] initWithHandle:ev device:self] : nil;
}
static id xcmDev_newFence(id self, SEL) {
    if (!gXm2vDevice) return nil;
    Xm2vFence *f = xm2v_fence_new(gXm2vDevice);
    return f ? [[XcmFence alloc] initWithHandle:f device:self] : nil;
}
static id xcmDev_newHeap(id self, SEL, MTLHeapDescriptor *desc) {
    if (xcmTraceOn()) fprintf(stderr, "XCM newHeap(size=%lu storage=%lu)\n", (unsigned long)(desc ? desc.size : 0), (unsigned long)(desc ? desc.storageMode : 0));
    if (!desc) return nil;
    if (desc.type != MTLHeapTypeSparse) return [[XcmHeap alloc] initWithDevice:self descriptor:desc];
    if (!gXm2vDevice) return nil;
    Xm2vSparseHeap *sparse = xm2v_sparse_heap_new(gXm2vDevice, desc.size, (uint64_t)desc.sparsePageSize);
    if (!sparse) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newHeap failed (sparse size=%lu page=%ld): %{public}s", (unsigned long)desc.size,
                     (long)desc.sparsePageSize, xm2v_last_error() ?: "?");
        return nil;
    }
    return [[XcmHeap alloc] initWithSparse:sparse device:self descriptor:desc];
}
static id xcmNewSparseTexture(XcmHeap *heap, MTLTextureDescriptor *desc) {
    if (!gXm2vDevice || !desc) return nil;
    // The texture has its heap's storage, whatever the app's descriptor says (Managed is the default on a Mac)
    MTLTextureDescriptor *own = [desc copy];
    own.resourceOptions = heap.resourceOptions;
    Xm2vTextureDesc td;
    xcmFillTextureDesc(own, td);
    Xm2vTexture *t = xm2v_sparse_heap_new_texture(gXm2vDevice, heap->_sparse, &td);
    if (!t) {
        xcmLogNoTexture("newTexture in a sparse heap", own, xm2v_last_error() ?: "?");
        return nil;
    }
    XcmTexture *texture = [[XcmTexture alloc] initWithHandle:t device:heap->_device descriptor:own];
    texture->_sparseHeap = heap;
    return texture;
}
static id xcmDev_newResidencySet(id self, SEL, MTLResidencySetDescriptor *desc, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev_newResidencySet(id self, SEL, MTLResidencySetDescriptor *desc, NSError **error) {
    if (error) *error = nil;
    return [[XcmResidencySet alloc] initWithDevice:self label:desc.label capacity:desc.initialCapacity];
}
static MTLSizeAndAlign xcmDev_heapTexSizeAndAlign(id, SEL, MTLTextureDescriptor *desc) {
    if (!desc) return MTLSizeAndAlign{0, 256};
    Xm2vTextureDesc td;
    xcmFillTextureDesc(desc, td);
    uint64_t size = 0, align = 0;
    if (gXm2vDevice && xm2v_heap_texture_size_and_align(gXm2vDevice, &td, &size, &align)) return MTLSizeAndAlign{size, align};
    // A texture the device gives memory of its own: 16 bytes a texel, and a third more for the smaller mipmaps
    const NSUInteger faces = desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray ? 6 : 1;
    size = MAX(1ul, desc.width) * MAX(1ul, desc.height) * MAX(1ul, desc.depth) * 16 * MAX(1ul, desc.arrayLength) * faces *
           MAX(1ul, desc.sampleCount);
    if (desc.mipmapLevelCount > 1) size += size / 3 + 16 * desc.mipmapLevelCount;
    return MTLSizeAndAlign{(size + 65535) & ~65535ull, 65536};
}
static MTLSizeAndAlign xcmDev_heapBufSizeAndAlign(id, SEL, NSUInteger len, MTLResourceOptions) { return MTLSizeAndAlign{len, 256}; }

// Metal's loader picks a slice of a binary archive / fat metallib by [device targetDeviceArchitecture] (cpuType, cpuSubtype);
// nil asserts in +[MTLLoader sliceIDForDevice:...]. This device runs AIR (through metal2vulkan), so it names the AIR type.
static id xcmDev_targetDeviceArchitecture(id, SEL) {
    static id arch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        int type = 0x01000017, subtype = 0;
        if (const char *e = getenv("XNU_CPU_METAL_ARCH_TYPE")) type = (int)strtol(e, nullptr, 0);
        if (const char *e = getenv("XNU_CPU_METAL_ARCH_SUBTYPE")) subtype = (int)strtol(e, nullptr, 0);
        // Metal's internal MTLTargetDeviceArchitecture (cpuType, subType, driverVersion), not the public MTLArchitecture.
        Class c = objc_getClass("MTLTargetDeviceArchitecture");
        if (c) {
            arch = [[c alloc] init];
            ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setCpuType:"), (unsigned)type);
            ((void (*)(id, SEL, unsigned))objc_msgSend)(arch, sel_registerName("setSubType:"), (unsigned)subtype);
            unsigned long long dv = 0;
            if (const char *e = getenv("XNU_CPU_METAL_DRIVER_VERSION")) dv = strtoull(e, nullptr, 0);
            ((void (*)(id, SEL, unsigned long long))objc_msgSend)(arch, sel_registerName("setDriverVersion:"), dv);
        }
        if (xcmTraceOn()) fprintf(stderr, "XCM targetDeviceArchitecture -> %p (0x%x/%d)\n", (__bridge void *)arch, type, subtype);
    });
    return arch;
}

static MTLArgumentBuffersTier xcmDev_argBufTier(id, SEL) { return MTLArgumentBuffersTier2; }
static BOOL xcmDev_no(id, SEL) { return NO; }
static void xcmDev_noop(id, SEL) {}
static void xcmDev_noopBool(id, SEL, BOOL) {}
static void xcmDev_noopReserve(id, SEL, NSUInteger, NSUInteger *, NSUInteger) {}
static NSUInteger xcmDev_zeroU(id, SEL) { return 0; }
static NSUInteger xcmDev_zeroU1(id, SEL, NSUInteger) { return 0; }
static NSUInteger xcmDev_singleFPConfig(id, SEL) { return 0x54; }
static NSUInteger xcmDev_halfFPConfig(id, SEL) { return 0xe; }
static NSUInteger xcmDev_maxViewportCount(id, SEL) { return 16; }
static NSUInteger xcmDev_maxArgBufSamplers(id, SEL) { return 16; }
// Vulkan binds a sparse image by blocks of 64 KiB, so a tile of the 16 KiB page is one too: every answer about tiles and
// every region is in the tile the device has, and what an app maps is what it asked for. The conversions between texels
// and tiles are _MTLDevice's own: they take the tile size from the app.
static MTLSize xcmDev_sparseTileSizePage(id, SEL, MTLTextureType type, MTLPixelFormat format, NSUInteger samples, MTLSparsePageSize page) {
    uint64_t tile[3] = {};
    if (!gXm2vDevice || !xm2v_device_sparse_tile_size(gXm2vDevice, type, format, samples, (uint64_t)page, tile)) return MTLSizeMake(0, 0, 0);
    return MTLSizeMake(tile[0], tile[1], tile[2]);
}
static MTLSize xcmDev_sparseTileSize(id self, SEL, MTLTextureType type, MTLPixelFormat format, NSUInteger samples) {
    return xcmDev_sparseTileSizePage(self, nullptr, type, format, samples, MTLSparsePageSize16);
}
static MTLSize xcmDev_tileSizeSparse(id self, SEL, MTLSparsePageSize page, MTLTextureType type, MTLPixelFormat format, NSUInteger samples) {
    return xcmDev_sparseTileSizePage(self, nullptr, type, format, samples, page);
}
static NSUInteger xcmDev_sparseTileBytesPage(id, SEL, MTLSparsePageSize page) { return xm2v_sparse_tile_size_in_bytes((uint64_t)page); }
static NSUInteger xcmDev_sparseTileBytes(id, SEL) { return xm2v_sparse_tile_size_in_bytes(MTLSparsePageSize16); }
static id xcmDev_newBufferPlacementSparse(id, SEL, NSUInteger length, MTLResourceOptions, MTLSparsePageSize) {
    os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newBufferWithLength:%lu options:placementSparsePageSize: failed: the device has no placement sparse buffers",
                 (unsigned long)length);
    return nil;
}
static id xcmDev_nil1(id, SEL, id) { return nil; }
static id xcmDev_nilPtr1(id, SEL, void *) { return nil; }
static id xcmDev_nil2(id, SEL, id, BOOL) { return nil; }
static id xcmDev_nilResGrp(id, SEL, const id *, NSUInteger) { return nil; }
static id xcmDev_nilICB(id, SEL, id, NSUInteger, MTLResourceOptions) { return nil; }
static id xcmDev_nilTexNoCopy(id, SEL, void *, NSUInteger, id, id) { return nil; }
static BOOL xcmDev_noMapSample(id, SEL, void *, NSUInteger, NSUInteger) { return NO; }
// The four forms of newRenderPipelineStateWithTileDescriptor: come here.
static id xcmNewTilePSO(id self, MTLTileRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                        MTLRenderPipelineReflection **refl, NSError **error) NS_RETURNS_RETAINED;
static id xcmNewTilePSO(id self, MTLTileRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                        MTLRenderPipelineReflection **refl, NSError **error) {
    if (refl) *refl = nil;
    id<MTLFunction> fn = desc.tileFunction;
    if (!gXm2vDevice || ![(id)fn isKindOfClass:[XcmFunction class]] || !((XcmFunction *)fn)->_handle) {
        // Not xcmError, which prefers the thread's last bridge error: the bridge has not been asked
        NSString *why = !desc ? @"Tile render PSO failed: no descriptor"
                      : !fn   ? @"Tile render PSO failed: the descriptor has no tileFunction"
                              : @"Tile render PSO failed: tileFunction is not a function of this device";
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: %{public}@", why);
        fprintf(stderr, "XCM newTilePSO: %s\n", why.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorInternal
                                            userInfo:@{NSLocalizedDescriptionKey: why}];
        return nil;
    }
    std::vector<Xm2vFunction *> pub, priv;
    xcmCollectLinkedFunctions(desc.linkedFunctions, pub, priv);
    Xm2vTilePipelineDesc td = {};
    td.tile_function = ((XcmFunction *)fn)->_handle;
    td.linked_functions = pub.data();
    td.linked_function_count = (uint32_t)pub.size();
    td.private_linked_functions = priv.data();
    td.private_linked_function_count = (uint32_t)priv.size();
    for (int i = 0; i < 8; i++) td.color_pixel_formats[i] = (uint64_t)desc.colorAttachments[i].pixelFormat;
    td.sample_count = desc.rasterSampleCount;
    td.threadgroup_size_matches_tile_size = desc.threadgroupSizeMatchesTileSize;
    td.max_total_threads_per_threadgroup = desc.maxTotalThreadsPerThreadgroup;
    td.max_call_stack_depth = desc.maxCallStackDepth;
    const MTLSize required = desc.requiredThreadsPerThreadgroup;
    td.required_threads_per_threadgroup[0] = required.width;
    td.required_threads_per_threadgroup[1] = required.height;
    td.required_threads_per_threadgroup[2] = required.depth;
    char *reflJson = nullptr;
    Xm2vTilePipeline *pso = xm2v_tile_pipeline_new_reflected(gXm2vDevice, &td, (uint64_t)opts,
                                                             xcmWantsReflection(opts, refl) ? &reflJson : nullptr);
    if (xcmTraceOn() || !pso)
        fprintf(stderr, "XCM newTilePSO(%s, fmt0=%llu samples=%llu tileSized=%d) -> %p err=%s\n", fn.name.UTF8String ?: "?",
                (unsigned long long)td.color_pixel_formats[0], (unsigned long long)td.sample_count,
                (int)td.threadgroup_size_matches_tile_size, (void *)pso, pso ? "ok" : xm2v_last_error());
    if (!pso) {
        static int sTpsoFailLogs = 0;
        if (sTpsoFailLogs < 20) {
            sTpsoFailLogs++;
            os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: newTilePSO failed (t=%{public}s fmt0=%llu samples=%llu): %{public}s",
                         fn.name.UTF8String ?: "?", (unsigned long long)td.color_pixel_formats[0],
                         (unsigned long long)td.sample_count, xm2v_last_error() ?: "?");
        }
        if (error) *error = xcmError(MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure, "Tile render PSO failed");
        return nil;
    }
    XcmTilePipeline *tp = [[XcmTilePipeline alloc] initWithHandle:pso device:self];
    tp.label = desc.label;
    if (NSDictionary *r = xcmReflParse(reflJson)) {
        XcmRenderPipelineReflection *x = [XcmRenderPipelineReflection new];
        x->_xVertex = x->_xFragment = @[];
        x->_xTile = xcmReflBindings(r[@"tile"]);
        if (xcmTraceOn()) fprintf(stderr, "XCM newTilePSO reflection(%s): %s\n", fn.name.UTF8String ?: "?", reflJson);
        *refl = x;
    }
    xcmReflFree(reflJson);
    return tp;
}
static id xcmDev_newTilePSO(id self, SEL, MTLTileRenderPipelineDescriptor *desc, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev_newTilePSO(id self, SEL, MTLTileRenderPipelineDescriptor *desc, NSError **error) {
    return xcmNewTilePSO(self, desc, MTLPipelineOptionNone, nullptr, error);
}
static void xcmDev_newTilePSOAsync(id self, SEL, MTLTileRenderPipelineDescriptor *desc, void (^handler)(id<MTLRenderPipelineState>, NSError *)) {
    NSError *err = nil;
    id pso = xcmNewTilePSO(self, desc, MTLPipelineOptionNone, nullptr, &err);
    if (handler) handler(pso, err);
}
static id xcmDev_newTilePSOOpts(id self, SEL, MTLTileRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                                MTLRenderPipelineReflection **refl, NSError **error) NS_RETURNS_RETAINED;
static id xcmDev_newTilePSOOpts(id self, SEL, MTLTileRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                                MTLRenderPipelineReflection **refl, NSError **error) {
    return xcmNewTilePSO(self, desc, opts, refl, error);
}
static void xcmDev_newTilePSOOptsAsync(id self, SEL, MTLTileRenderPipelineDescriptor *desc, MTLPipelineOption opts,
                                       void (^handler)(id<MTLRenderPipelineState>, MTLRenderPipelineReflection *, NSError *)) {
    NSError *err = nil;
    MTLRenderPipelineReflection *refl = nil;
    id pso = xcmNewTilePSO(self, desc, opts, &refl, &err);
    if (handler) handler(pso, refl, err);
}
static id xcmDev_newBufferWithDescriptor(id self, SEL, id desc) NS_RETURNS_RETAINED;
static id xcmDev_newBufferWithDescriptor(id self, SEL, id desc) {
    if (!gXm2vDevice || !desc) return nil;
    NSUInteger len = [desc respondsToSelector:@selector(length)] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, @selector(length)) : 0;
    if (len == 0) return nil;
    MTLResourceOptions opts = [desc respondsToSelector:@selector(resourceOptions)]
        ? ((MTLResourceOptions (*)(id, SEL))objc_msgSend)(desc, @selector(resourceOptions)) : MTLResourceStorageModeShared;
    void *contents = [desc respondsToSelector:@selector(contents)] ? ((void *(*)(id, SEL))objc_msgSend)(desc, @selector(contents)) : nullptr;
    BOOL noCopy = [desc respondsToSelector:@selector(noCopy)] ? ((BOOL (*)(id, SEL))objc_msgSend)(desc, @selector(noCopy)) : NO;
    if (contents && noCopy) {
        typedef void (^XcmBufDealloc)(void *, NSUInteger);
        XcmBufDealloc dealloc = nil;
        if ([desc respondsToSelector:@selector(deallocator)])
            dealloc = ((XcmBufDealloc (*)(id, SEL))objc_msgSend)(desc, @selector(deallocator));
        return xcmDev_newBufferNoCopy(self, nullptr, contents, len, opts, dealloc);
    }
    if (contents) return xcmDev_newBufferBytes(self, nullptr, contents, len, opts);
    return xcmDev_newBufferLen(self, nullptr, len, opts);
}

static Class createBackendDeviceClass(void) {
    static Class cls = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = objc_getClass("_MTLDevice");
        if (!base) base = [NSObject class];
        cls = objc_allocateClassPair(base, "XcmBackendDevice", 0);
        if (!cls) { cls = objc_getClass("XcmBackendDevice"); return; }

        struct Entry { const char *sel; IMP imp; const char *types; };
        static const Entry entries[] = {
            {"name", (IMP)xcmDev_name, "@16@0:8"},
            {"model", (IMP)xcmDev_name, "@16@0:8"},
            {"productName", (IMP)xcmDev_name, "@16@0:8"},
            {"targetDeviceArchitecture", (IMP)xcmDev_targetDeviceArchitecture, "@16@0:8"},
            {"registryID", (IMP)xcmDev_registryID, "Q16@0:8"},
            {"isLowPower", (IMP)xcmDev_isLowPower, "B16@0:8"},
            {"isHeadless", (IMP)xcmDev_isHeadless, "B16@0:8"},
            {"isRemovable", (IMP)xcmDev_isRemovable, "B16@0:8"},
            {"hasUnifiedMemory", (IMP)xcmDev_hasUnifiedMemory, "B16@0:8"},
            {"maxBufferLength", (IMP)xcmDev_maxBufferLength, "Q16@0:8"},
            {"maxThreadsPerThreadgroup", (IMP)xcmDev_maxThreadsPerThreadgroup, "{?=QQQ}16@0:8"},
            {"maxTextureWidth2D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureHeight2D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureWidth1D", (IMP)xcmDev_maxTex2D, "Q16@0:8"},
            {"maxTextureWidth3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureHeight3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureDepth3D", (IMP)xcmDev_maxTex3D, "Q16@0:8"},
            {"maxTextureLayers", (IMP)xcmDev_maxTexLayers, "Q16@0:8"},
            {"maxColorAttachments", (IMP)xcmDev_maxColorAtt, "Q16@0:8"},
            {"maxViewportCount", (IMP)xcmDev_maxViewportCount, "Q16@0:8"},
            {"maxArgumentBufferSamplerCount", (IMP)xcmDev_maxArgBufSamplers, "Q16@0:8"},
            {"maxThreadgroupMemoryLength", (IMP)xcmDev_maxTGMem, "Q16@0:8"},
            {"minimumLinearTextureAlignmentForPixelFormat:", (IMP)xcmDev_minLinearAlign, "Q24@0:8Q16"},
            {"minimumTextureBufferAlignmentForPixelFormat:", (IMP)xcmDev_minTileAlign, "Q24@0:8Q16"},
            {"linearTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"iosurfaceTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"iosurfaceReadOnlyTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"deviceLinearTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"deviceLinearReadOnlyTextureAlignmentBytes", (IMP)xcmDev_align16, "Q16@0:8"},
            {"readWriteTextureSupport", (IMP)xcmDev_rwTexTier, "Q16@0:8"},
            {"argumentBuffersSupport", (IMP)xcmDev_argBufTier, "Q16@0:8"},
            {"supportsSharedStorageTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsRenderToLinearTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsLinearTextureFromSharedBuffer", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsTextureSwizzle", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsNonPrivateDepthStencilTextures", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsUnalignedVertexFetch", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsBaseVertexInstanceDrawing", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsDepthClipMode", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsTextureCubeArray", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsNonUniformThreadgroupSize", (IMP)xcmDev_yes, "B16@0:8"},
            {"supportsProgrammableBlending", (IMP)xcmDev_yes, "B16@0:8"},
            {"isFramebufferReadSupported", (IMP)xcmDev_yes, "B16@0:8"},
            {"isDepth24Stencil8PixelFormatSupported", (IMP)xcmDev_no, "B16@0:8"},
            {"sparseTileSizeWithTextureType:pixelFormat:sampleCount:", (IMP)xcmDev_sparseTileSize, "{?=QQQ}40@0:8Q16Q24Q32"},
            {"sparseTileSizeWithTextureType:pixelFormat:sampleCount:sparsePageSize:", (IMP)xcmDev_sparseTileSizePage, "{?=QQQ}48@0:8Q16Q24Q32q40"},
            {"tileSizeWithSparsePageSize:textureType:pixelFormat:sampleCount:", (IMP)xcmDev_tileSizeSparse, "{?=QQQ}48@0:8q16Q24Q32Q40"},
            {"sparseTileSizeInBytes", (IMP)xcmDev_sparseTileBytes, "Q16@0:8"},
            {"sparseTileSizeInBytesForSparsePageSize:", (IMP)xcmDev_sparseTileBytesPage, "Q24@0:8q16"},
            {"supportsPlacementSparse", (IMP)xcmDev_no, "B16@0:8"},
            {"supportsMTL4PlacementSparse", (IMP)xcmDev_no, "B16@0:8"},
            {"newBufferWithLength:options:placementSparsePageSize:", (IMP)xcmDev_newBufferPlacementSparse, "@40@0:8Q16Q24q32"},
            {"supportsTextureSampleCount:", (IMP)xcmDev_supportsSampleCount, "B24@0:8Q16"},
            {"supportsSampleCount:", (IMP)xcmDev_supportsSampleCount, "B24@0:8Q16"},
            {"supportsFeatureSet:", (IMP)xcmDev_supportsFeatureSet, "B24@0:8Q16"},
            {"supportsFamily:", (IMP)xcmDev_supportsFamily, "B24@0:8q16"},
            {"singleFPConfig", (IMP)xcmDev_singleFPConfig, "Q16@0:8"},
            {"doubleFPConfig", (IMP)xcmDev_zeroU, "Q16@0:8"},
            {"halfFPConfig", (IMP)xcmDev_halfFPConfig, "Q16@0:8"},
            {"metalAssertionsEnabled", (IMP)xcmDev_no, "B16@0:8"},
            {"setMetalAssertionsEnabled:", (IMP)xcmDev_noopBool, "v20@0:8B16"},
            {"copyIOSurfaceSharedTextureProperties:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"mapShaderSampleBufferWithBuffer:capacity:size:", (IMP)xcmDev_noMapSample, "B40@0:8^{?=III}16Q24Q32"},
            {"unmapShaderSampleBuffer", (IMP)xcmDev_noop, "v16@0:8"},
            {"newBufferWithDescriptor:", (IMP)xcmDev_newBufferWithDescriptor, "@24@0:8@16"},
            {"newBufferWithIOSurface:", (IMP)xcmDev_nilPtr1, "@24@0:8^{__IOSurface=}16"},
            {"newIndirectCommandBufferWithDescriptor:maxCount:options:", (IMP)xcmDev_nilICB, "@40@0:8@16Q24Q32"},
            {"newIndirectComputeCommandEncoderWithBuffer:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"newIndirectRenderCommandEncoderWithBuffer:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"newRenderPipelineStateWithTileDescriptor:error:", (IMP)xcmDev_newTilePSO, "@32@0:8@16^@24"},
            {"newRenderPipelineStateWithTileDescriptor:completionHandler:", (IMP)xcmDev_newTilePSOAsync, "v32@0:8@16@?24"},
            {"newRenderPipelineStateWithTileDescriptor:options:reflection:error:", (IMP)xcmDev_newTilePSOOpts, "@48@0:8@16Q24^@32^@40"},
            {"newRenderPipelineStateWithTileDescriptor:options:completionHandler:", (IMP)xcmDev_newTilePSOOptsAsync, "v40@0:8@16Q24@?32"},
            {"newResourceGroupFromResources:count:", (IMP)xcmDev_nilResGrp, "@32@0:8r^@16Q24"},
            {"newTextureLayoutWithDescriptor:isHeapOrBufferBacked:", (IMP)xcmDev_nil2, "@28@0:8@16B24"},
            {"newTextureWithBytesNoCopy:length:descriptor:deallocator:", (IMP)xcmDev_nilTexNoCopy, "@48@0:8^v16Q24@32@?40"},
            {"newVisibleFunctionTableWithDescriptor:", (IMP)xcmDev_nil1, "@24@0:8@16"},
            {"reserveResourceIndicesForResourceType:indices:indexCount:", (IMP)xcmDev_noopReserve, "v40@0:8Q16^Q24Q32"},
            {"resourcePatchingTypeForResourceType:", (IMP)xcmDev_zeroU1, "Q24@0:8Q16"},
            {"newCommandQueue", (IMP)xcmDev_newCommandQueue, "@16@0:8"},
            {"newCommandQueueWithMaxCommandBufferCount:", (IMP)xcmDev_newCommandQueueMax, "@24@0:8Q16"},
            {"newCommandQueueWithDescriptor:", (IMP)xcmDev_newCommandQueueWithDescriptor, "@24@0:8@16"},
            {"newBufferWithLength:options:", (IMP)xcmDev_newBufferLen, "@32@0:8Q16Q24"},
            {"newBufferWithBytes:length:options:", (IMP)xcmDev_newBufferBytes, "@40@0:8^v16Q24Q32"},
            {"newBufferWithBytesNoCopy:length:options:deallocator:", (IMP)xcmDev_newBufferNoCopy, "@48@0:8^v16Q24Q32@?40"},
            {"xcmNoCopyStats", (IMP)xcmDev_noCopyStats, "@16@0:8"},
            {"newTextureWithDescriptor:", (IMP)xcmDev_newTexture, "@24@0:8@16"},
            {"newTextureWithDescriptor:iosurface:plane:", (IMP)xcmDev_newTextureIOSurface, "@40@0:8@16^{__IOSurface=}24Q32"},
            {"newTextureWithDescriptor:iosurface:plane:slice:", (IMP)xcmDev_newTextureIOSurfaceSlice, "@48@0:8@16^{__IOSurface=}24Q32Q40"},
            {"newDefaultLibrary", (IMP)xcmDev_newDefaultLibrary, "@16@0:8"},
            {"newDefaultLibraryWithBundle:error:", (IMP)xcmDev_newDefaultLibraryWithBundle, "@32@0:8@16^@24"},
            {"newLibraryWithSource:options:error:", (IMP)xcmDev_newLibraryWithSource, "@40@0:8@16@24^@32"},
            {"newLibraryWithSource:options:completionHandler:", (IMP)xcmDev_newLibraryWithSourceAsync, "v40@0:8@16@24@?32"},
            {"newLibraryWithData:error:", (IMP)xcmDev_newLibraryWithData, "@32@0:8@16^@24"},
            {"newLibraryWithURL:error:", (IMP)xcmDev_newLibraryWithURL, "@32@0:8@16^@24"},
            {"newLibraryWithFile:error:", (IMP)xcmDev_newLibraryWithFile, "@32@0:8@16^@24"},
            {"newLibraryWithStitchedDescriptor:error:", (IMP)xcmDev_newLibraryWithStitched, "@32@0:8@16^@24"},
            {"newLibraryWithStitchedDescriptorSPI:error:", (IMP)xcmDev_newLibraryWithStitched, "@32@0:8@16^@24"},
            {"newLibraryWithDAG:functions:error:", (IMP)xcmDev_newLibraryWithDAG, "@40@0:8@16@24^@32"},
            {"newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:", (IMP)xcmDev_newLibraryWithStitchedArchive, "@40@0:8@16@24^@32"},
            {"newLibraryWithStitchedDescriptor:completionHandler:", (IMP)xcmDev_newLibraryWithStitchedAsync, "v32@0:8@16@?24"},
            {"newComputePipelineStateWithFunction:error:", (IMP)xcmDev_newComputePSO, "@32@0:8@16^@24"},
            {"newComputePipelineStateWithFunction:options:reflection:error:", (IMP)xcmDev_newComputePSOOpts, "@48@0:8@16Q24^@32^@40"},
            {"newComputePipelineStateWithDescriptor:options:reflection:error:", (IMP)xcmDev_newComputePSODesc, "@48@0:8@16Q24^@32^@40"},
            {"newComputePipelineStateWithFunction:completionHandler:", (IMP)xcmDev_newComputePSOAsync, "v32@0:8@16@?24"},
            {"newComputePipelineStateWithDescriptor:error:", (IMP)xcmDev_newComputePSODescErr, "@32@0:8@16^@24"},
            {"newComputePipelineStateWithDescriptor:completionHandler:", (IMP)xcmDev_newComputePSODescAsync, "v32@0:8@16@?24"},
            {"newComputePipelineStateWithDescriptor:options:completionHandler:", (IMP)xcmDev_newComputePSODescOptsAsync, "v40@0:8@16Q24@?32"},
            {"newComputePipelineStateWithFunction:options:completionHandler:", (IMP)xcmDev_newComputePSOOptsAsync, "v40@0:8@16Q24@?32"},
            {"newRenderPipelineStateWithDescriptor:error:", (IMP)xcmDev_newRenderPSO, "@32@0:8@16^@24"},
            {"newRenderPipelineStateWithDescriptor:options:reflection:error:", (IMP)xcmDev_newRenderPSOOpts, "@48@0:8@16Q24^@32^@40"},
            {"newRenderPipelineStateWithDescriptor:completionHandler:", (IMP)xcmDev_newRenderPSOAsync, "v32@0:8@16@?24"},
            {"newRenderPipelineStateWithDescriptor:options:completionHandler:", (IMP)xcmDev_newRenderPSOOptsAsync, "v40@0:8@16Q24@?32"},
            {"newSamplerStateWithDescriptor:", (IMP)xcmDev_newSampler, "@24@0:8@16"},
            {"newDepthStencilStateWithDescriptor:", (IMP)xcmDev_newDepthStencil, "@24@0:8@16"},
            {"newEvent", (IMP)xcmDev_newEvent, "@16@0:8"},
            {"newSharedEvent", (IMP)xcmDev_newSharedEvent, "@16@0:8"},
            {"newSharedEventWithOptions:", (IMP)xcmDev_newSharedEventOpts, "@24@0:8Q16"},
            {"newSharedEventWithHandle:", (IMP)xcmDev_newSharedEventWithHandle, "@24@0:8@16"},
            {"newFence", (IMP)xcmDev_newFence, "@16@0:8"},
            {"newGLDrawable", (IMP)xcmDev_newGLDrawable, "@16@0:8"},
            {"newHeapWithDescriptor:", (IMP)xcmDev_newHeap, "@24@0:8@16"},
            {"newResidencySetWithDescriptor:error:", (IMP)xcmDev_newResidencySet, "@32@0:8@16^@24"},
            {"heapTextureSizeAndAlignWithDescriptor:", (IMP)xcmDev_heapTexSizeAndAlign, "{?=QQ}24@0:8@16"},
            {"heapBufferSizeAndAlignWithLength:options:", (IMP)xcmDev_heapBufSizeAndAlign, "{?=QQ}32@0:8Q16Q24"},
        };
        for (const auto &e : entries)
            class_addMethod(cls, sel_registerName(e.sel), e.imp, e.types);
        Protocol *mtlDevProto = objc_getProtocol("MTLDevice");
        if (mtlDevProto) class_addProtocol(cls, mtlDevProto);
        // MTLAddDevice asserts [newDevice conformsToProtocol:@protocol(MTLDeviceSPI)] (Metal's own device list).
        Protocol *mtlDevSPI = objc_getProtocol("MTLDeviceSPI");
        if (!mtlDevSPI) fprintf(stderr, "XnuCpuMetal: no MTLDeviceSPI protocol in the runtime\n");
        if (mtlDevSPI) class_addProtocol(cls, mtlDevSPI);
        objc_registerClassPair(cls);
    });
    return cls;
}

static void fillBaseLimits(id device) {
    Class base = objc_getClass("_MTLDevice");
    SEL limitsSel = sel_registerName("limits");
    if (!base || !device || ![device isKindOfClass:base] || !class_getInstanceMethod(base, limitsSel)) return;
    uint8_t *limits = ((uint8_t *(*)(id, SEL))objc_msgSend)(device, limitsSel);
    ptrdiff_t at = limits - (uint8_t *)(__bridge void *)device;
    ptrdiff_t instance = (ptrdiff_t)class_getInstanceSize(base);
    if (!limits || at <= 0 || at >= instance) return;
    ptrdiff_t end = instance;
    bool found = false;
    unsigned count = 0;
    Ivar *ivars = class_copyIvarList(base, &count);
    for (unsigned i = 0; i < count; i++) {
        ptrdiff_t off = ivar_getOffset(ivars[i]);
        if (off == at) found = true;
        else if (off > at && off < end) end = off;
    }
    free(ivars);
    if (!found || end - at < 8) return;
    size_t size = (size_t)(end - at);
    struct LimitVal { const char *sel; uint64_t val; };
    const LimitVal kLimits[] = {
        {"maxTextureWidth1D", 16384},
        {"maxTextureWidth2D", 16384},
        {"maxTextureHeight2D", 16384},
        {"maxTextureWidth3D", 2048},
        {"maxTextureHeight3D", 2048},
        {"maxTextureDepth3D", 2048},
        {"maxTextureLayers", 2048},
        {"maxColorAttachments", 8},
        {"maxThreadgroupMemoryLength", 32768},
        {"maxBufferLength", xcmDev_maxBufferLength(device, nullptr)},
        {"maxFramebufferStorageBits", 512},
        {"maxTotalComputeThreadsPerThreadgroup", 1024},
        {"maxComputeSamplers", 16},
        {"maxFragmentSamplers", 16},
        {"maxVertexSamplers", 16},
        {"maxComputeTextures", 128},
        {"maxFragmentTextures", 128},
        {"maxVertexTextures", 128},
        {"maxComputeBuffers", 31},
        {"maxFragmentBuffers", 31},
        {"maxVertexBuffers", 31},
        {"maxVertexAttributes", 31},
        {"maxInterpolants", 32},
        {"maxViewports", 16},
        {"maxCustomSamplePositions", 0},
        {"linearTextureAlignmentBytes", 64},
        {"linearTextureArrayAlignmentBytes", 16},
        {"linearTextureArrayAlignmentSlice", 128},
        {"minConstantBufferAlignmentBytes", 4},
        {"minBufferNoCopyAlignmentBytes", 4096},
        {"maxComputeThreadgroupMemoryAlignmentBytes", 16},
    };
    for (const auto &lv : kLimits) {
        SEL s = sel_registerName(lv.sel);
        Method orig = class_getInstanceMethod(base, s);
        if (!orig || method_getNumberOfArguments(orig) != 2) continue;
        char ret = method_getTypeEncoding(orig)[0];
        if (ret != 'Q' && ret != 'I') continue;
        auto getter = (NSUInteger (*)(id, SEL))method_getImplementation(orig);
        for (size_t off = 0; off + 4 <= size; off += 4) {
            uint32_t saved;
            memcpy(&saved, limits + off, 4);
            uint32_t marker = 0x5a17c000u | (uint32_t)(off & 0xfff);
            memcpy(limits + off, &marker, 4);
            NSUInteger seen = getter(device, s);
            memcpy(limits + off, &saved, 4);
            if ((uint32_t)seen != marker || (seen >> 32) != 0) continue;
            bool wide = false;
            if (off + 8 <= size) {
                uint32_t next, one = 1;
                memcpy(&next, limits + off + 4, 4);
                memcpy(limits + off, &marker, 4);
                memcpy(limits + off + 4, &one, 4);
                wide = (getter(device, s) >> 32) == 1;
                memcpy(limits + off, &saved, 4);
                memcpy(limits + off + 4, &next, 4);
            }
            if (wide) {
                memcpy(limits + off, &lv.val, 8);
            } else {
                uint32_t narrow = lv.val > UINT32_MAX ? UINT32_MAX : (uint32_t)lv.val;
                memcpy(limits + off, &narrow, 4);
            }
            break;
        }
    }
}

static void *xcmLoadDirectDriver(const std::string &dylibPath) {
    if (dylibPath.empty()) return nullptr;
    void *handle = dlopen(dylibPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *err = dlerror();
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: dlopen(%{public}s) failed: %{public}s",
                     dylibPath.c_str(), err ?: "?");
        return nullptr;
    }
    // VK_LUNARG_direct_driver_loading requires ICD loader interface version >= 7
    // (Mesa lavapipe and Venus support v7; older ICDs like MoltenVK 1.4.2 report v5
    // and fall back to manifest-based loading).
    uint32_t ver = 7;
    auto negotiate = (int32_t (*)(uint32_t *))dlsym(handle, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!negotiate || negotiate(&ver) != 0 || ver < 7) {
        return nullptr;
    }
    void *pfn = dlsym(handle, "vk_icdGetInstanceProcAddr");
    if (!pfn) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: dlsym(vk_icdGetInstanceProcAddr) in %{public}s failed",
                     dylibPath.c_str());
        return nullptr;
    }
    return pfn;
}

static std::string xcmResolveIcdLibraryPath(const std::string &icdJsonPath) {
    if (icdJsonPath.empty() || icdJsonPath.find(':') != std::string::npos) return {};
    NSData *data = [NSData dataWithContentsOfFile:@(icdJsonPath.c_str())];
    if (!data) return {};
    id obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![obj isKindOfClass:[NSDictionary class]]) return {};
    id icd = ((NSDictionary *)obj)[@"ICD"];
    if (![icd isKindOfClass:[NSDictionary class]]) return {};
    id libPath = ((NSDictionary *)icd)[@"library_path"];
    if (![libPath isKindOfClass:[NSString class]] || [(NSString *)libPath length] == 0) return {};
    NSString *lp = (NSString *)libPath;
    if ([lp hasPrefix:@"/"]) return lp.fileSystemRepresentation;
    NSString *dir = [@(icdJsonPath.c_str()) stringByDeletingLastPathComponent];
    NSString *full = [[dir stringByAppendingPathComponent:lp] stringByStandardizingPath];
    return full.fileSystemRepresentation;
}

static id xcmMakeDeviceObject(unsigned port);

// What the registry has of the device, when it is of the driver this process would open (gCaps, gCapsKnown).
static bool xcmCapsFromRegistry(unsigned port, const char *backend) {
    if (!port) return false;
    CFTypeRef p = IORegistryEntryCreateCFProperty(port, CFSTR("XnuMetalCaps"), kCFAllocatorDefault, 0);
    if (!p) return false;
    bool ok = false;
    if (CFGetTypeID(p) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)p) == (CFIndex)sizeof(XcmCaps)) {
        XcmCaps c;
        memcpy(&c, CFDataGetBytePtr((CFDataRef)p), sizeof(c));
        c.backend[sizeof(c.backend) - 1] = 0; c.name[sizeof(c.name) - 1] = 0;
        if (c.magic == kXcmCapsMagic && c.version == kXcmCapsVersion && !strcmp(c.backend, backend) &&
            c.nFamilies <= sizeof(c.families) / sizeof(c.families[0])) {
            gCaps = c;
            ok = true;
        }
    }
    CFRelease(p);
    return ok;
}

// The open device's answers to the registry, for the processes that start later. Once a boot, and only WindowServer's
// user or root may (the kext checks): any other process leaves it to them.
static void xcmCapsToRegistry(unsigned port, const char *backend) {
    if (!port || (getuid() != 0 && getuid() != 88)) return;
    CFTypeRef have = IORegistryEntryCreateCFProperty(port, CFSTR("XnuMetalCaps"), kCFAllocatorDefault, 0);
    if (have) { CFRelease(have); return; }
    XcmCaps c = {};
    c.magic = kXcmCapsMagic; c.version = kXcmCapsVersion;
    strlcpy(c.backend, backend, sizeof(c.backend));
    if (xm2v_device_name(gXm2vDeviceOpened, c.name, sizeof(c.name)) <= 0) c.name[0] = 0;
    c.maxBufferLength = xm2v_device_max_buffer_length(gXm2vDeviceOpened);
    c.threads[0] = c.threads[1] = c.threads[2] = 256;
    xm2v_device_max_threads_per_threadgroup(gXm2vDeviceOpened, c.threads);
    for (int64_t f : kXcmCapsFamilies) {
        c.families[c.nFamilies].family = f;
        c.families[c.nFamilies].yes = xm2v_device_supports_family(gXm2vDeviceOpened, f);
        c.nFamilies++;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    if (IOServiceOpen(port, mach_task_self(), 0x584e4452 /* 'XNDR': the bridge's user client */, &conn) != KERN_SUCCESS) return;
    kern_return_t kr = IOConnectCallStructMethod(conn, 3, &c, sizeof(c), nullptr, nullptr);
    IOServiceClose(conn);
    if (kr != KERN_SUCCESS) os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: the device's capabilities were not taken by the kernel (%#x)", kr);
}

extern "C" id xnu_cpu_metal_open_device_direct(const char *loader, void *direct_driver_pfn,
                                               const char *icd_json, const char *cache_dir, unsigned port) {
    if (gSingletonDevice) return gSingletonDevice;
    if (cache_dir && cache_dir[0] && gXcmCacheDir.empty()) gXcmCacheDir = cache_dir;
    gXm2vDeviceOpened = xm2v_device_open_direct(loader, direct_driver_pfn, icd_json, cache_dir);
    if (!gXm2vDeviceOpened) {
        const char *err = xm2v_last_error();
        fprintf(stderr, "XnuCpuMetal: xm2v_device_open failed (cache=%s): %s\n", cache_dir ?: "(null)", err ?: "?");
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: xm2v_device_open failed (prog=%{public}s uid=%u cache=%{public}s): %{public}s",
                     getprogname(), (unsigned)getuid(), cache_dir ?: "(null)", err ?: "?");
        return nil;
    }
    return xcmMakeDeviceObject(port);
}

// The Metal device object. The bridge's device is open, or is being opened and its answers are in gCaps.
static id xcmMakeDeviceObject(unsigned port) {
    if (port) {
        uint64_t rid = 0;
        if (IORegistryEntryGetRegistryEntryID(port, &rid) == KERN_SUCCESS && rid != 0)
            gRegistryID = rid;
    }
    Class cls = createBackendDeviceClass();
    id dev = [[cls alloc] init];
    fillBaseLimits(dev);
    xcm_iogpu::install(dev, port);
    gSingletonDevice = dev;
    return dev;
}

extern "C" id xnu_cpu_metal_open_device(const char *loader, const char *icd_json, const char *cache_dir, unsigned port) {
    return xnu_cpu_metal_open_device_direct(loader, nullptr, icd_json, cache_dir, port);
}

/* ======================== Bundle Principal Class ======================== */

@interface XnuCpuMetalDevice : IOGPUMetalDevice
- (id)initWithAcceleratorPort:(unsigned)port;
- (id)initWithAcceleratorPort:(unsigned)port options:(unsigned long long)options;
@end

@implementation XnuCpuMetalDevice

- (id)initWithAcceleratorPort:(unsigned)port options:(unsigned long long)options {
    (void)options;
    return [self initWithAcceleratorPort:port];
}

- (id)initWithAcceleratorPort:(unsigned)port {
    static NSMutableArray *kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ kept = [NSMutableArray array]; });
    @synchronized(kept) { [kept addObject:self]; }

    // One device a process, whichever thread asks first: a second one waits here and gets the first one's.
    static std::mutex openLock;
    std::lock_guard<std::mutex> opening(openLock);
    if (gSingletonDevice) return gSingletonDevice;

    Dl_info info = {};
    std::string contentsDir;
    if (dladdr((const void *)&xnu_cpu_metal_open_device, &info) && info.dli_fname) {
        std::string execPath(info.dli_fname);
        size_t pos = execPath.rfind("/MacOS/");
        if (pos != std::string::npos) contentsDir = execPath.substr(0, pos);
    }

    std::string loader = contentsDir.empty() ? "libvulkan.1.dylib" : (contentsDir + "/Frameworks/libvulkan.1.dylib");
    std::string lvpIcd = contentsDir.empty() ? "" : (contentsDir + "/Resources/lvp_icd.aarch64.json");
    std::string venusIcd = contentsDir.empty() ? "" : (contentsDir + "/Resources/virtio_icd.aarch64.json");
    std::string lvpDylib = contentsDir.empty() ? "" : (contentsDir + "/Frameworks/libvulkan_lvp.dylib");
    std::string venusDylib = contentsDir.empty() ? "" : (contentsDir + "/Frameworks/libvulkan_virtio.dylib");

    // The overrides name code to load into the process: never honoured where the environment is not the process's own
    // (set-id programs), as dyld ignores DYLD_* there.
    auto xcmEnv = [](const char *name) -> const char * { return issetugid() ? nullptr : getenv(name); };
    const char *envLoader = xcmEnv("XNU_CPU_METAL_LOADER");
    if (envLoader && envLoader[0]) loader = envLoader;
    const char *envDriver = xcmEnv("XNU_CPU_METAL_DRIVER");
    const char *envIcd = xcmEnv("XNU_CPU_METAL_ICD");
    const char *envBackend = xcmEnv("XNU_CPU_METAL_BACKEND");

    bool useVenus = false;
    bool forcedBackend = false;
    bool customDriver = (envDriver && envDriver[0]) || (envIcd && envIcd[0]);
    std::string directDylib;
    std::string icdJson;
    if (envDriver && envDriver[0]) {
        directDylib = envDriver;
    } else if (envIcd && envIcd[0]) {
        icdJson = envIcd;
        // Single-ICD JSON: resolve library_path and load via VK_LUNARG_direct_driver_loading
        // (works in secure mode and avoids scanning icd.d). Multi-ICD colon lists fall back to env.
        directDylib = xcmResolveIcdLibraryPath(icdJson);
    } else {
        if (envBackend && strcasecmp(envBackend, "venus") == 0) {
            useVenus = true;
            forcedBackend = true;
        } else if (envBackend && strcasecmp(envBackend, "lavapipe") == 0) {
            useVenus = false;
            forcedBackend = true;
        } else {
            io_service_t drmSvc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("XnuDrm"));
            if (drmSvc) {
                IOObjectRelease(drmSvc);
                struct stat st = {};
                if (!venusDylib.empty() && stat(venusDylib.c_str(), &st) == 0) useVenus = true;
            }
        }
        directDylib = useVenus ? venusDylib : lvpDylib;
        icdJson = useVenus ? venusIcd : lvpIcd;
    }

    // IOSurfaces read/written by this Metal device must be linear uncompressed rows (WindowServer/QuartzCore).
    // Use in-memory NSRegistrationDomain (never persisted to any app's plist on disk).
    [[NSUserDefaults standardUserDefaults] registerDefaults:@{@"CAEnableIOSurfaceCompression": @NO}];

    char cacheDir[512] = {};
    auto tryCacheDir = [&](const char *path) -> bool {
        if (!path || !path[0]) return false;
        mkdir(path, 0700);
        // Verify actual file-creation permission (matches metal2vulkan ShaderCache write probe;
        // prevents WindowServer uid=88 from failing on root-owned or sandboxed directories).
        char probe[560];
        snprintf(probe, sizeof(probe), "%s/.xcm_probe_%d", path, (int)getpid());
        int fd = open(probe, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (fd >= 0) {
            close(fd);
            unlink(probe);
            strlcpy(cacheDir, path, sizeof(cacheDir));
            return true;
        }
        return false;
    };
    const char *envCache = getenv("XNU_CPU_METAL_CACHE_DIR");
    if (!tryCacheDir(envCache)) {
        char darwinCache[512] = {};
        bool ok = false;
        if (confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache) - 32) > 0) {
            strlcat(darwinCache, "xnu-cpu-metal-m2v", sizeof(darwinCache));
            ok = tryCacheDir(darwinCache);
        }
        if (!ok && confstr(_CS_DARWIN_USER_TEMP_DIR, darwinCache, sizeof(darwinCache) - 32) > 0) {
            strlcat(darwinCache, "xnu-cpu-metal-m2v", sizeof(darwinCache));
            ok = tryCacheDir(darwinCache);
        }
        // Chromium's GPU process (Edge, Electron apps) may write nothing of the above, but may write in here
        if (!ok && confstr(_CS_DARWIN_USER_TEMP_DIR, darwinCache, sizeof(darwinCache) - 40) > 0) {
            strlcat(darwinCache, "TemporaryItems", sizeof(darwinCache));
            mkdir(darwinCache, 0700);
            strlcat(darwinCache, "/xnu-cpu-metal-m2v", sizeof(darwinCache));
            ok = tryCacheDir(darwinCache);
        }
        if (!ok) {
            NSString *tmp = NSTemporaryDirectory();
            if (tmp.length > 0) {
                snprintf(darwinCache, sizeof(darwinCache), "%s/xnu-cpu-metal-%u", tmp.fileSystemRepresentation, (unsigned)getuid());
                ok = tryCacheDir(darwinCache);
            }
        }
        if (!ok) {
            char fallback[128];
            snprintf(fallback, sizeof(fallback), "/var/tmp/xnu-cpu-metal-%u", (unsigned)getuid());
            ok = tryCacheDir(fallback);
        }
        if (!ok) {
            char fallback[128];
            snprintf(fallback, sizeof(fallback), "/tmp/xnu-cpu-metal-%u", (unsigned)getuid());
            tryCacheDir(fallback);
        }
    }
    // None takes a write (a sandboxed process): the shaders are kept in memory alone
    if (!cacheDir[0])
        fprintf(stderr, "XnuCpuMetal: %s[%d]: no directory takes the shader cache: shaders are kept in memory alone\n",
                getprogname(), (int)getpid());
    else
        gXcmCacheDir = cacheDir;

    auto configureLavapipeEnv = [&]() {
        // Configure Mesa lavapipe LLVM JIT disk cache (bounded, overridable by caller).
        if (cacheDir[0]) {
            char mesaCache[544];
            snprintf(mesaCache, sizeof(mesaCache), "%s/mesa", cacheDir);
            mkdir(mesaCache, 0700);
            setenv("MESA_SHADER_CACHE_DIR", mesaCache, 0);
        }
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "256M", 0);

        // Multi-VM safe lavapipe thread default: 0 (inline, no worker threads) on 1-CPU hosts,
        // capped at 2 on multi-core hosts; always overridable via LP_NUM_THREADS.
        if (!getenv("LP_NUM_THREADS")) {
            int ncpu = 1;
            size_t sz = sizeof(ncpu);
            if (sysctlbyname("hw.ncpu", &ncpu, &sz, nullptr, 0) != 0 || ncpu < 1) ncpu = 1;
            int lpThreads = (ncpu <= 1) ? 0 : (ncpu > 2 ? 2 : ncpu);
            char buf[16];
            snprintf(buf, sizeof(buf), "%d", lpThreads);
            setenv("LP_NUM_THREADS", buf, 0);
        }
    };

    // Diagnostics (XNU_CPU_METAL_TRACE, metal2vulkan's METAL2VULKAN_* logs, Mesa's) go to stderr, which launchd gives a
    // daemon as /dev/null: XNU_CPU_METAL_STDERR=<path> appends them to <path>.<pid> instead.
    if (const char *path = xcmEnv("XNU_CPU_METAL_STDERR"); path && path[0]) {
        char file[600];
        int n = snprintf(file, sizeof(file), "%s.%d", path, (int)getpid());
        if (n > 0 && (size_t)n < sizeof(file)) {
            int fd = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (fd >= 0) {
                fflush(stderr);
                if (dup2(fd, STDERR_FILENO) >= 0) setvbuf(stderr, nullptr, _IOLBF, 0);
                if (fd != STDERR_FILENO) close(fd);
            }
        }
    }

    if (!customDriver && !useVenus) configureLavapipeEnv();

    // The driver this process opens by itself (no override names another), where its device is one to open behind the
    // Metal device: what the registry's answers must be of. Venus only: its open waits for the host and loads nothing
    // (below), and lavapipe's makes LLVM's JIT, which asks dyld for the process's images.
    const char *backend = (customDriver || forcedBackend || (envLoader && envLoader[0]) || !useVenus) ? nullptr : "venus";

    void *directPfn = directDylib.empty() ? nullptr : xcmLoadDirectDriver(directDylib);

    // Behind the Metal device nothing is loaded: the caller may be inside an image's initializer under a dlopen, where
    // dyld lets no other thread load an image until the initializer returns, and a thread that loads one behind a
    // caller waiting for the device would wait for the caller. The driver is loaded (above) and the Vulkan loader is
    // loaded here, on the caller's thread; the bridge finds the loader loaded (patches/metal2vulkan/0011).
    if (backend && directPfn && xcmCapsFromRegistry(port, backend) && dlopen(loader.c_str(), RTLD_NOW | RTLD_LOCAL)) {
        gCapsKnown = true;
        gDeviceOpenGroup = dispatch_group_create();
        dispatch_group_enter(gDeviceOpenGroup);
        gDeviceOpening.store(true, std::memory_order_release);
        std::string cache(cacheDir);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            Xm2vDevice *d = xm2v_device_open_direct(loader.c_str(), directPfn, icdJson.c_str(), cache.c_str());
            if (!d) {
                // Metal has this process's device already, with the answers of the device WindowServer opened: no other
                // driver can stand in for it now (lavapipe's limits are not the bridge's), and a device that makes
                // nothing would fail later, somewhere else. The process stops here and says why.
                const char *err = xm2v_last_error();
                fprintf(stderr, "XnuCpuMetal: the %s device did not open behind its Metal device: %s\n", backend, err ?: "?");
                os_log_fault(OS_LOG_DEFAULT, "XnuCpuMetal: the %{public}s device did not open behind its Metal device (prog=%{public}s uid=%u): %{public}s",
                             backend, getprogname(), (unsigned)getuid(), err ?: "?");
                abort();
            }
            gXm2vDeviceOpened = d;
            gDeviceOpening.store(false, std::memory_order_release);
            dispatch_group_leave(gDeviceOpenGroup);
        });
        return xcmMakeDeviceObject(port);
    }

    id dev = nil;
    if (directPfn || !icdJson.empty()) {
        dev = xnu_cpu_metal_open_device_direct(loader.c_str(), directPfn, icdJson.c_str(), cacheDir, port);
        if (dev && backend) xcmCapsToRegistry(port, backend);
    }
    if (!dev && useVenus && !forcedBackend && !customDriver && !lvpDylib.empty()) {
        os_log_error(OS_LOG_DEFAULT, "XnuCpuMetal: Venus backend open failed (%{public}s), falling back to lavapipe",
                     xm2v_last_error() ?: "?");
        configureLavapipeEnv();
        void *lvpPfn = xcmLoadDirectDriver(lvpDylib);
        dev = xnu_cpu_metal_open_device_direct(loader.c_str(), lvpPfn, lvpIcd.c_str(), cacheDir, port);
    }
    return dev;
}

@end

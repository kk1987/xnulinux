// SPDX-License-Identifier: BSD-2-Clause-Patent
// VideoToolbox decoder plug-in forwarding VTDecoderXPCService requests (from Firefox RDD
// and strictly App-Sandboxed apps) to XnuVideo's paravirtualized NVDEC decoders.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <VideoToolbox/VTErrors.h>

typedef CFTypeRef VTVideoDecoderRef;

extern "C" {
extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;
OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codecType,
                                               CFAllocatorRef allocator,
                                               CFDictionaryRef specification,
                                               VTVideoDecoderRef *decoderOut);

__attribute__((visibility("default")))
OSStatus XnuVideoServiceCreateInstance(CMVideoCodecType codecType,
                                       CFAllocatorRef allocator,
                                       VTVideoDecoderRef *decoderOut) {
    const char *suffix = nullptr;
    switch (codecType) {
    case kCMVideoCodecType_H264: suffix = "avc";  break;
    case kCMVideoCodecType_HEVC: suffix = "hevc"; break;
    case kCMVideoCodecType_VP9:  suffix = "vp9";  break;
    case kCMVideoCodecType_AV1:  suffix = "av1";  break;
    default: return kVTCouldNotFindVideoDecoderErr;
    }

    CFStringRef id = CFStringCreateWithFormat(
        allocator, nullptr, CFSTR("paravirtualized:org.xnulinux.video.decoder.%s"), suffix);
    if (!id) return kVTAllocationFailedErr;

    const void *key = kVTVideoDecoderSpecification_DecoderID;
    const void *val = id;
    CFDictionaryRef spec = CFDictionaryCreate(
        allocator, &key, &val, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(id);
    if (!spec) return kVTAllocationFailedErr;

    OSStatus st = VTSelectAndCreateVideoDecoderInstance(codecType, allocator, spec, decoderOut);
    CFRelease(spec);
    return st;
}
}

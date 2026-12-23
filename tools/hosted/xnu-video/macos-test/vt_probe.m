// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS guest VideoToolbox end-to-end verification tool for XnuVideo (NVDEC + NVENC).
// Compile on macOS:
//   clang -O2 -fobjc-arc vt_probe.m -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o vt_probe
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <string.h>

static void printFourCC(uint32_t cc, char out[5]) {
    out[0] = (cc >> 24) & 0xff;
    out[1] = (cc >> 16) & 0xff;
    out[2] = (cc >> 8) & 0xff;
    out[3] = cc & 0xff;
    out[4] = 0;
}

static int testRoundTrip(CMVideoCodecType codec, const char *name) {
    printf("\n=== Round-trip Encode + Decode (%s) ===\n", name);
    const int width = 640, height = 360, nFrames = 10;

    NSMutableArray<id> *samples = [NSMutableArray array];
    __block CMVideoFormatDescriptionRef encodedFmt = NULL;
    __block int encErrors = 0;

    VTCompressionSessionRef enc = NULL;
    OSStatus st = VTCompressionSessionCreate(
        kCFAllocatorDefault, width, height, codec,
        NULL, NULL, NULL, NULL, NULL, &enc);
    if (st != noErr || !enc) {
        printf("  [FAIL] VTCompressionSessionCreate(%s): %d\n", name, (int)st);
        return 1;
    }

    CFBooleanRef hwEnc = NULL;
    OSStatus pSt = VTSessionCopyProperty(enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                         kCFAllocatorDefault, &hwEnc);
    printf("  Encoder UsingHardwareAcceleratedVideoEncoder: %s (status=%d)\n",
           (pSt == noErr && hwEnc && CFBooleanGetValue(hwEnc)) ? "YES" : "NO", (int)pSt);
    if (hwEnc) CFRelease(hwEnc);

    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTCompressionSessionPrepareToEncodeFrames(enc);

    for (int i = 0; i < nFrames; ++i) {
        CVPixelBufferRef pb = NULL;
        NSDictionary *pbAttrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferWidthKey: @(width),
            (id)kCVPixelBufferHeightKey: @(height),
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        };
        st = CVPixelBufferCreate(kCFAllocatorDefault, width, height,
                                 kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                 (__bridge CFDictionaryRef)pbAttrs, &pb);
        if (st != noErr || !pb) { printf("  [FAIL] CVPixelBufferCreate: %d\n", (int)st); return 1; }
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (int r = 0; r < height; ++r)
            for (int c = 0; c < width; ++c)
                y[r * yStride + c] = (uint8_t)((c + r + i * 21) & 0xff);
        uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (int r = 0; r < height / 2; ++r)
            memset(uv + r * uvStride, 128, width);
        CVPixelBufferUnlockBaseAddress(pb, 0);

        CMTime pts = CMTimeMake(i * 1000, 30000);
        CMTime dur = CMTimeMake(1000, 30000);
        st = VTCompressionSessionEncodeFrameWithOutputHandler(
            enc, pb, pts, dur, NULL, NULL,
            ^(OSStatus status, VTEncodeInfoFlags infoFlags, CMSampleBufferRef sampleBuffer) {
                (void)infoFlags;
                if (status != noErr || !sampleBuffer) {
                    encErrors++;
                    return;
                }
                if (!encodedFmt) {
                    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sampleBuffer);
                    if (fd) encodedFmt = (CMVideoFormatDescriptionRef)CFRetain(fd);
                }
                [samples addObject:(__bridge id)sampleBuffer];
            });
        CVPixelBufferRelease(pb);
        if (st != noErr) { printf("  [FAIL] EncodeFrame %d: %d\n", i, (int)st); return 1; }
    }
    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);

    printf("  Encoded %lu/%d samples (errors=%d)\n", (unsigned long)samples.count, nFrames, encErrors);
    if (encErrors || samples.count != (NSUInteger)nFrames || !encodedFmt) {
        if (encodedFmt) CFRelease(encodedFmt);
        return 1;
    }

    // Now hardware-decode those exact encoded samples!
    VTDecompressionSessionRef dec = NULL;
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, encodedFmt, NULL, NULL, NULL, &dec);
    if (st != noErr || !dec) {
        printf("  [FAIL] VTDecompressionSessionCreate(%s): %d\n", name, (int)st);
        CFRelease(encodedFmt);
        return 1;
    }
    CFBooleanRef hwDec = NULL;
    pSt = VTSessionCopyProperty(dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                kCFAllocatorDefault, &hwDec);
    printf("  Decoder UsingHardwareAcceleratedVideoDecoder: %s (status=%d)\n",
           (pSt == noErr && hwDec && CFBooleanGetValue(hwDec)) ? "YES" : "NO", (int)pSt);
    if (hwDec) CFRelease(hwDec);

    __block int decOk = 0, decErr = 0;
    __block uint64_t lumaSum = 0;
    for (id obj in samples) {
        CMSampleBufferRef sb = (__bridge CMSampleBufferRef)obj;
        st = VTDecompressionSessionDecodeFrameWithOutputHandler(
            dec, sb, kVTDecodeFrame_EnableAsynchronousDecompression, NULL,
            ^(OSStatus status, VTDecodeInfoFlags infoFlags, CVImageBufferRef imageBuffer,
              CMTime pts, CMTime dur) {
                (void)infoFlags; (void)pts; (void)dur;
                if (status != noErr || !imageBuffer) { decErr++; return; }
                CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
                const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
                size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
                if (y) {
                    for (int r = 0; r < height; r += 16)
                        for (int c = 0; c < width; c += 16)
                            lumaSum += y[r * yStride + c];
                }
                CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
                decOk++;
            });
        if (st != noErr) { printf("  [FAIL] DecodeFrame: %d\n", (int)st); decErr++; }
    }
    VTDecompressionSessionWaitForAsynchronousFrames(dec);
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);
    CFRelease(encodedFmt);

    printf("  Decoded %d/%d frames (errors=%d, lumaSampleSum=%llu)\n",
           decOk, nFrames, decErr, (unsigned long long)lumaSum);
    return (decErr == 0 && decOk == nFrames && lumaSum > 0) ? 0 : 1;
}

int main(void) {
    @autoreleasepool {
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        printf("=== Hardware Decode Support ===\n");
        const CMVideoCodecType codecs[] = {
            kCMVideoCodecType_H264,
            kCMVideoCodecType_HEVC,
            kCMVideoCodecType_VP9,
            kCMVideoCodecType_AV1,
        };
        for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); ++i) {
            char cc[5]; printFourCC(codecs[i], cc);
            BOOL hw = VTIsHardwareDecodeSupported(codecs[i]);
            printf("  %s: VTIsHardwareDecodeSupported = %s\n", cc, hw ? "YES" : "NO");
        }

        printf("\n=== Registered Video Encoders ===\n");
        CFArrayRef encList = NULL;
        if (VTCopyVideoEncoderList(NULL, &encList) == noErr && encList) {
            for (NSDictionary *d in (__bridge NSArray *)encList) {
                NSString *eid = d[(id)kVTVideoEncoderList_EncoderID];
                NSString *ename = d[(id)kVTVideoEncoderList_DisplayName];
                NSNumber *ct = d[(id)kVTVideoEncoderList_CodecType];
                char cc[5]; printFourCC(ct.unsignedIntValue, cc);
                if ([eid containsString:@"xnulinux"] || [eid containsString:@"paravirtual"]) {
                    printf("  [%s] %s (%s)\n", cc, ename.UTF8String, eid.UTF8String);
                }
            }
            CFRelease(encList);
        }

        int rc = 0;
        rc |= testRoundTrip(kCMVideoCodecType_H264, "H.264");
        rc |= testRoundTrip(kCMVideoCodecType_HEVC, "HEVC");
        printf("\nOverall: %s\n", rc == 0 ? "PASS" : "FAIL");
        return rc;
    }
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// The encoder's properties, end to end: each case is encoded in the guest and written to DIR as a movie, for ffprobe on the host.
//   clang -O2 -fobjc-arc vt_encode_props.m -framework Foundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox \
//     -framework AVFoundation -o vt_encode_props;  ./vt_encode_props DIR
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>

static int run(NSString *dir, NSString *name, CMVideoCodecType codec, OSType format, NSDictionary *props) {
    const int w = 1280, h = 720, frames = 60;
    VTCompressionSessionRef enc = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, w, h, codec, NULL, NULL, NULL, NULL, NULL, &enc);
    if (st) { printf("FAIL  %s: create %d\n", name.UTF8String, (int)st); return 1; }
    int bad = 0;
    for (NSString *key in props) {
        st = VTSessionSetProperty(enc, (__bridge CFStringRef)key, (__bridge CFTypeRef)props[key]);
        CFTypeRef back = NULL;
        OSStatus rd = VTSessionCopyProperty(enc, (__bridge CFStringRef)key, NULL, &back);
        if (st || rd || ![(__bridge id)back isEqual:props[key]]) {
            printf("  %s: set %d, read %d: %s\n", key.UTF8String, (int)st, (int)rd, [(__bridge id)back description].UTF8String ?: "nil"); bad++;
        }
        if (back) CFRelease(back);
    }
    NSMutableArray *out = [NSMutableArray array];
    __block int errors = 0;
    double fps = [props[(id)kVTCompressionPropertyKey_ExpectedFrameRate] doubleValue] ?: 30;
    for (int i = 0; i < frames; i++) {
        CVPixelBufferRef pb = NULL;
        CVPixelBufferCreate(NULL, w, h, format, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &pb);
        CVPixelBufferLockBaseAddress(pb, 0);
        for (int p = 0; p < 2; p++) {
            uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(pb, p);
            size_t n = CVPixelBufferGetBytesPerRowOfPlane(pb, p) * CVPixelBufferGetHeightOfPlane(pb, p);
            if (p) memset(b, 128, n); else arc4random_buf(b, n);
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
        st = VTCompressionSessionEncodeFrameWithOutputHandler(enc, pb, CMTimeMakeWithSeconds(i / fps, 600000), kCMTimeInvalid, NULL, NULL,
            ^(OSStatus s, VTEncodeInfoFlags f, CMSampleBufferRef sb) { @synchronized(out) { if (s || !sb) errors++; else [out addObject:(__bridge id)sb]; } });
        CVPixelBufferRelease(pb);
        if (st) errors++;
    }
    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);
    if (errors || out.count != frames) { printf("FAIL  %s: %lu frames, %d errors\n", name.UTF8String, (unsigned long)out.count, errors); return 1; }
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)out[0]);
    NSMutableDictionary *ext = [(__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fd) mutableCopy];
    [ext removeObjectForKey:@"SampleDescriptionExtensionAtoms"];
    NSURL *url = [NSURL fileURLWithPath:[dir stringByAppendingFormat:@"/%@.mp4", name]];
    [NSFileManager.defaultManager removeItemAtURL:url error:nil];
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeMPEG4 error:nil];
    AVAssetWriterInput *in = [[AVAssetWriterInput alloc] initWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:fd];
    [writer addInput:in]; [writer startWriting]; [writer startSessionAtSourceTime:kCMTimeZero];
    for (id sb in out) { while (!in.readyForMoreMediaData) usleep(1000); [in appendSampleBuffer:(__bridge CMSampleBufferRef)sb]; }
    [in markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (writer.status != AVAssetWriterStatusCompleted) bad++;
    printf("%s  %s: format %s\n", bad ? "FAIL" : "ok  ", name.UTF8String,
           [[ext.description stringByReplacingOccurrencesOfString:@"\n" withString:@""] stringByReplacingOccurrencesOfString:@"    " withString:@" "].UTF8String);
    return bad;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *dir = @(argc > 1 ? argv[1] : ".");
        int bad = 0;
        const OSType v8 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, f8 = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                     v10 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
        NSString *profile = (id)kVTCompressionPropertyKey_ProfileLevel, *rate = (id)kVTCompressionPropertyKey_ExpectedFrameRate;
        bad += run(dir, @"default", kCMVideoCodecType_H264, v8, @{});
        bad += run(dir, @"baseline31", kCMVideoCodecType_H264, v8, @{profile: (id)kVTProfileLevel_H264_Baseline_3_1, rate: @29.97});
        bad += run(dir, @"main-cavlc-601-full", kCMVideoCodecType_H264, f8, @{profile: (id)kVTProfileLevel_H264_Main_AutoLevel,
            (id)kVTCompressionPropertyKey_H264EntropyMode: (id)kVTH264EntropyMode_CAVLC,
            (id)kVTCompressionPropertyKey_ColorPrimaries: (id)kCVImageBufferColorPrimaries_SMPTE_C,
            (id)kVTCompressionPropertyKey_TransferFunction: (id)kCVImageBufferTransferFunction_ITU_R_709_2,
            (id)kVTCompressionPropertyKey_YCbCrMatrix: (id)kCVImageBufferYCbCrMatrix_ITU_R_601_4});
        bad += run(dir, @"level-too-low", kCMVideoCodecType_H264, v8, @{profile: (id)kVTProfileLevel_H264_High_3_0});
        bad += run(dir, @"limited-2mbit", kCMVideoCodecType_H264, v8, @{(id)kVTCompressionPropertyKey_AverageBitRate: @8000000,
            (id)kVTCompressionPropertyKey_DataRateLimits: @[@250000, @1]});
        bad += run(dir, @"hevc10-hdr", kCMVideoCodecType_HEVC, v10, @{profile: (id)kVTProfileLevel_HEVC_Main10_AutoLevel,
            (id)kVTCompressionPropertyKey_ColorPrimaries: (id)kCVImageBufferColorPrimaries_ITU_R_2020,
            (id)kVTCompressionPropertyKey_TransferFunction: (id)kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
            (id)kVTCompressionPropertyKey_YCbCrMatrix: (id)kCVImageBufferYCbCrMatrix_ITU_R_2020});
        VTCompressionSessionRef enc = NULL;
        VTCompressionSessionCreate(NULL, 1280, 720, kCMVideoCodecType_H264, NULL, NULL, NULL, NULL, NULL, &enc);
        CFDictionaryRef sup = NULL;
        VTSessionCopySupportedPropertyDictionary(enc, &sup);
        NSArray *list = ((__bridge NSDictionary *)sup)[profile][(id)kVTPropertySupportedValueListKey];
        printf("%s  %lu properties, %lu profiles to choose from\n", list.count == 35 ? "ok  " : "FAIL",
               (unsigned long)((__bridge NSDictionary *)sup).count, (unsigned long)list.count);
        bad += list.count != 35;
        printf("%d failures\n", bad);
        return bad ? 1 : 0;
    }
}

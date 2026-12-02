/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#import <VideoToolbox/VideoToolbox.h>
#include <os/log.h>
#include <stdatomic.h>

typedef struct {
    atomic_uint frames, errors, pixelFormat, width, height, keyframes;
} VideoResult;

typedef struct {
    VideoResult result;
    void *samples;
    atomic_bool forcedKeyframe;
} EncodeResult;

static void decoded(void *context, void *frame, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration)
{
    (void)frame; (void)pts; (void)duration;
    VideoResult *result = context;
    if (status || !image || (flags & kVTDecodeInfo_FrameDropped)) {
        atomic_fetch_add(&result->errors, 1);
        return;
    }
    atomic_store(&result->pixelFormat, CVPixelBufferGetPixelFormatType(image));
    atomic_store(&result->width, (unsigned)CVPixelBufferGetWidth(image));
    atomic_store(&result->height, (unsigned)CVPixelBufferGetHeight(image));
    atomic_fetch_add(&result->frames, 1);
}

static BOOL usesHardware(VTSessionRef session, CFStringRef key)
{
    CFTypeRef value = NULL;
    OSStatus status = VTSessionCopyProperty(session, key, kCFAllocatorDefault, &value);
    const BOOL hardware = !status && value && CFEqual(value, kCFBooleanTrue);
    if (value) CFRelease(value);
    return hardware;
}

static CMVideoFormatDescriptionRef copyVideoDescription(AVAssetTrack *track, CMSampleBufferRef sample,
                                                        unsigned width, unsigned height, OSStatus *status)
{
    CMFormatDescriptionRef source = CMSampleBufferGetFormatDescription(sample);
    __attribute__((objc_precise_lifetime)) NSArray *trackFormats = nil;
    if (!source || CMFormatDescriptionGetMediaType(source) != kCMMediaType_Video) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        trackFormats = track.formatDescriptions;
#pragma clang diagnostic pop
        source = (__bridge CMFormatDescriptionRef)trackFormats.firstObject;
    }
    const CMVideoCodecType codec = source ? CMFormatDescriptionGetMediaSubType(source) : 0;
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != 'hev1') {
        *status = kVTParameterErr;
        return NULL;
    }
    const CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(source);
    CFDictionaryRef atoms = CMFormatDescriptionGetExtension(source, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    const CFStringRef atom = codec == kCMVideoCodecType_H264 ? CFSTR("avcC") : CFSTR("hvcC");
    if (dimensions.width != (int32_t)width || dimensions.height != (int32_t)height ||
        !atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID()) {
        *status = kVTParameterErr;
        return NULL;
    }
    CFDataRef configuration = CFDictionaryGetValue(atoms, atom);
    if (!configuration || CFGetTypeID(configuration) != CFDataGetTypeID() ||
        CFDataGetLength(configuration) < (codec == kCMVideoCodecType_H264 ? 7 : 23)) {
        *status = kVTParameterErr;
        return NULL;
    }
    // Keep the codec record and colour metadata while creating a conventional video description for VideoToolbox.
    NSMutableDictionary *extensions = [NSMutableDictionary dictionaryWithObject:@{(__bridge NSString *)atom: (__bridge NSData *)configuration}
                                                                       forKey:(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    const CFStringRef metadata[] = {kCMFormatDescriptionExtension_ColorPrimaries, kCMFormatDescriptionExtension_TransferFunction,
                                   kCMFormatDescriptionExtension_YCbCrMatrix, kCMFormatDescriptionExtension_FullRangeVideo};
    for (unsigned i = 0; i < sizeof metadata / sizeof metadata[0]; ++i) {
        CFPropertyListRef value = CMFormatDescriptionGetExtension(source, metadata[i]);
        if (value) extensions[(__bridge NSString *)metadata[i]] = (__bridge id)value;
    }
    CMVideoFormatDescriptionRef description = NULL;
    *status = CMVideoFormatDescriptionCreate(kCFAllocatorDefault, codec, dimensions.width, dimensions.height,
                                             (__bridge CFDictionaryRef)extensions, &description);
    return description;
}

static OSStatus copyCompressedSample(CMSampleBufferRef sample, CMVideoFormatDescriptionRef format,
                                      CMSampleBufferRef *result)
{
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    if (!data || CMSampleBufferGetNumSamples(sample) != 1) return kVTParameterErr;
    CMSampleTimingInfo timing;
    OSStatus status = CMSampleBufferGetSampleTimingInfo(sample, 0, &timing);
    if (status) return status;
    const size_t bytes = CMSampleBufferGetSampleSize(sample, 0);
    status = CMSampleBufferCreateReady(kCFAllocatorDefault, data, format, 1, 1, &timing, 1, &bytes, result);
    if (status) return status;

    CMPropagateAttachments(sample, *result);
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if (attachments && CFArrayGetCount(attachments)) {
        CFArrayRef output = CMSampleBufferGetSampleAttachmentsArray(*result, true);
        NSMutableDictionary *target = (__bridge NSMutableDictionary *)CFArrayGetValueAtIndex(output, 0);
        [target addEntriesFromDictionary:(__bridge NSDictionary *)CFArrayGetValueAtIndex(attachments, 0)];
    }
    return 0;
}

static NSString *decode(NSString *name, unsigned expected, OSType format, unsigned width, unsigned height)
{
    NSURL *url = [NSBundle.mainBundle URLForResource:name withExtension:@"mp4"];
    if (!url) return [NSString stringWithFormat:@"%@ 缺少样片", name];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
#pragma clang diagnostic pop
    if (!track) return [NSString stringWithFormat:@"%@ 读取视频轨失败", name];
    NSError *error = nil;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
    if (!reader) return [NSString stringWithFormat:@"%@ 读取失败 %@", name, error.localizedDescription];
    AVAssetReaderTrackOutput *source = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    if (![reader canAddOutput:source]) return [NSString stringWithFormat:@"%@ 压缩轨不可读", name];
    [reader addOutput:source];
    if (![reader startReading]) return [NSString stringWithFormat:@"%@ 启动读取失败", name];

    CMSampleBufferRef sample = [source copyNextSampleBuffer];
    if (!sample) return [NSString stringWithFormat:@"%@ 空码流", name];
    NSDictionary *decoder = @{(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
    NSDictionary *pixels = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(format),
                             (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VideoResult result = {0};
    VTDecompressionOutputCallbackRecord callback = {decoded, &result};
    VTDecompressionSessionRef session = NULL;
    CMFormatDescriptionRef original = CMSampleBufferGetFormatDescription(sample);
    OSStatus formatStatus = 0;
    CMVideoFormatDescriptionRef normalized = copyVideoDescription(track, sample, width, height, &formatStatus);
    const CFDictionaryRef requireHardware = (__bridge CFDictionaryRef)decoder;
    const CFDictionaryRef destination = (__bridge CFDictionaryRef)pixels;
    OSStatus originalStatus = original ? VTDecompressionSessionCreate(kCFAllocatorDefault, original, requireHardware,
                                                                       destination, &callback, &session) : kVTParameterErr;
    OSStatus status = originalStatus;
    BOOL useNormalized = NO;
    if (status && normalized) {
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
            session = NULL;
        }
        status = VTDecompressionSessionCreate(kCFAllocatorDefault, normalized, requireHardware, destination, &callback, &session);
        useNormalized = !status;
    }
    NSString *stage = status ? @"创建" : @"送帧";
    unsigned sent = 0;
    BOOL hardware = NO;
    const NSTimeInterval began = NSProcessInfo.processInfo.systemUptime;
    while (!status && sample) {
        if (CMSampleBufferGetTotalSampleSize(sample)) {
            CMSampleBufferRef input = sample;
            if (useNormalized) status = copyCompressedSample(sample, normalized, &input);
            if (!status) status = VTDecompressionSessionDecodeFrame(session, input, kVTDecodeFrame_EnableAsynchronousDecompression,
                                                                   NULL, NULL);
            if (input != sample && input) CFRelease(input);
            if (!status) ++sent;
        }
        CFRelease(sample);
        sample = status ? NULL : [source copyNextSampleBuffer];
    }
    if (sample) CFRelease(sample);
    if (session) {
        const OSStatus finish = VTDecompressionSessionFinishDelayedFrames(session);
        const OSStatus wait = VTDecompressionSessionWaitForAsynchronousFrames(session);
        if (!status && (finish || wait)) {
            stage = finish ? @"排空" : @"等待";
            status = finish ? finish : wait;
        }
        hardware = usesHardware(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder);
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    if (normalized) CFRelease(normalized);
    const NSTimeInterval elapsed = NSProcessInfo.processInfo.systemUptime - began;
    if (!status && reader.status != AVAssetReaderStatusCompleted) status = -1;
    const unsigned frames = atomic_load(&result.frames), errors = atomic_load(&result.errors);
    const BOOL valid = !status && hardware && !errors && sent == expected && frames == expected &&
        (expected < 900 || elapsed <= 30) &&
        atomic_load(&result.width) == width && atomic_load(&result.height) == height &&
        atomic_load(&result.pixelFormat) == format;
    return [NSString stringWithFormat:@"%@ %@ hw=%d 帧=%u/%u 送入=%u 掉帧/错误=%u 像素格式=%08x %.1fs 状态=%d 阶段=%@ 原始创建=%d 格式重建=%d",
            name, valid ? @"通过" : @"失败", hardware, frames, expected, sent, errors,
            atomic_load(&result.pixelFormat), elapsed, (int)status, stage,
            (int)originalStatus, (int)formatStatus];
}

static void encoded(void *context, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef output)
{
    (void)frame;
    EncodeResult *encoding = context;
    VideoResult *result = &encoding->result;
    if (status || !output || !CMSampleBufferGetTotalSampleSize(output) || (flags & kVTEncodeInfo_FrameDropped)) {
        atomic_fetch_add(&result->errors, 1);
        return;
    }
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(output, false);
    if (attachments && CFArrayGetCount(attachments)) {
        CFDictionaryRef info = CFArrayGetValueAtIndex(attachments, 0);
        if (!CFDictionaryContainsKey(info, kCMSampleAttachmentKey_NotSync)) {
            atomic_fetch_add(&result->keyframes, 1);
            if (!CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(output), CMTimeMake(47, 30)))
                atomic_store(&encoding->forcedKeyframe, true);
        }
    }
    NSMutableArray *samples = (__bridge NSMutableArray *)encoding->samples;
    @synchronized (samples) {
        [samples addObject:(__bridge id)output];
    }
    atomic_fetch_add(&result->frames, 1);
}

static unsigned softwareReadback(NSArray *samples)
{
    if (!samples.count) return 0;
    NSDictionary *software = @{(__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO};
    VideoResult result = {0};
    VTDecompressionOutputCallbackRecord callback = {decoded, &result};
    CMSampleBufferRef first = (__bridge CMSampleBufferRef)samples.firstObject;
    VTDecompressionSessionRef session = NULL;
    OSStatus status = VTDecompressionSessionCreate(kCFAllocatorDefault, CMSampleBufferGetFormatDescription(first),
        (__bridge CFDictionaryRef)software, NULL, &callback, &session);
    if (status || !session) return 0;
    for (id sample in samples) {
        status = VTDecompressionSessionDecodeFrame(session, (__bridge CMSampleBufferRef)sample,
            kVTDecodeFrame_EnableAsynchronousDecompression, NULL, NULL);
        if (status) break;
    }
    const OSStatus finish = VTDecompressionSessionFinishDelayedFrames(session);
    const OSStatus wait = VTDecompressionSessionWaitForAsynchronousFrames(session);
    const BOOL hardware = usesHardware(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    return !status && !finish && !wait && !hardware && !atomic_load(&result.errors) &&
        atomic_load(&result.width) == 1920 && atomic_load(&result.height) == 1080 ? atomic_load(&result.frames) : 0;
}

static NSString *encode(CMVideoCodecType codec, NSString *name)
{
    NSMutableArray *samples = [NSMutableArray array];
    EncodeResult result = {.samples = (__bridge void *)samples};
    const unsigned expected = 150;
    const int width = 1920, height = 1080;
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
    NSDictionary *source = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                              (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VTCompressionSessionRef session = NULL;
    OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, width, height, codec,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)source, NULL, encoded, &result, &session);
    if (!status) status = VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@30);
    if (!status) status = VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@6000000);
    if (!status) status = VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@30);
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(session);
    const NSTimeInterval began = NSProcessInfo.processInfo.systemUptime;
    for (unsigned i = 0; !status && i < expected; ++i) {
        CVPixelBufferRef frame = NULL;
        status = CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                     (__bridge CFDictionaryRef)source, &frame);
        if (status) break;
        CVPixelBufferLockBaseAddress(frame, 0);
        for (size_t plane = 0; plane < 2; ++plane) {
            uint8_t *bytes = CVPixelBufferGetBaseAddressOfPlane(frame, plane);
            const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(frame, plane);
            for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(frame, plane); ++y)
                memset(bytes + y * stride, plane ? 128 : 16 + ((y / 8 + i * 3) % 220), stride);
        }
        CVPixelBufferUnlockBaseAddress(frame, 0);
        NSDictionary *properties = i == 47 ? @{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES} : nil;
        status = VTCompressionSessionEncodeFrame(session, frame, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                                  (__bridge CFDictionaryRef)properties, NULL, NULL);
        CFRelease(frame);
        // Bound the in-flight queue on the diagnostic device.
        if (!status && (i + 1) % 16 == 0)
            status = VTCompressionSessionCompleteFrames(session, CMTimeMake(i, 30));
    }
    BOOL hardware = NO;
    if (session) {
        const OSStatus finish = VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        if (!status) status = finish;
        hardware = usesHardware(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
    }
    const double elapsed = NSProcessInfo.processInfo.systemUptime - began;
    const unsigned frames = atomic_load(&result.result.frames), errors = atomic_load(&result.result.errors);
    const BOOL forced = atomic_load(&result.forcedKeyframe);
    const unsigned readback = !status ? softwareReadback(samples) : 0;
    return [NSString stringWithFormat:@"%@ %@ hw=%d 帧=%u/%u 软件回读=%u 错误=%u 关键帧=%u 请求命中=%d %.1fs 状态=%d",
            name, !status && hardware && !errors && forced && frames == expected && readback == expected ? @"通过" : @"失败",
            hardware, frames, expected, readback, errors, atomic_load(&result.result.keyframes), forced, elapsed, (int)status];
}

@interface VideoProbe : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property UITextView *results;
@property UIButton *run;
@property NSString *reportPath;
@end

@implementation VideoProbe
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options
{
    (void)application; (void)options;
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.systemBackgroundColor;
    self.run = [UIButton buttonWithType:UIButtonTypeSystem];
    [self.run setTitle:@"开始完整测试" forState:UIControlStateNormal];
    [self.run addTarget:self action:@selector(testVideo) forControlEvents:UIControlEventTouchUpInside];
    self.results = [UITextView new];
    self.results.editable = NO;
    self.results.font = [UIFont monospacedSystemFontOfSize:16 weight:UIFontWeightRegular];
    self.reportPath = [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject
        stringByAppendingPathComponent:@"iris-results.txt"];
    self.results.text = [NSString stringWithContentsOfFile:self.reportPath encoding:NSUTF8StringEncoding error:nil]
        ?: @"Uke VideoToolbox 硬件编解码";
    UIStackView *layout = [[UIStackView alloc] initWithArrangedSubviews:@[self.run, self.results]];
    layout.axis = UILayoutConstraintAxisVertical;
    layout.translatesAutoresizingMaskIntoConstraints = NO;
    [controller.view addSubview:layout];
    UILayoutGuide *safe = controller.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [layout.topAnchor constraintEqualToAnchor:safe.topAnchor constant:20],
        [layout.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:20],
        [layout.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-20],
        [layout.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-20],
    ]];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    return YES;
}

- (void)record:(NSString *)line
{
    os_log_error(OS_LOG_DEFAULT, "UKE VT TEST %{public}s", line.UTF8String);
    dispatch_async(dispatch_get_main_queue(), ^{
        self.results.text = [self.results.text stringByAppendingFormat:@"\n%@\n", line];
        NSError *error = nil;
        if (![self.results.text writeToFile:self.reportPath atomically:YES encoding:NSUTF8StringEncoding error:&error])
            os_log_error(OS_LOG_DEFAULT, "UKE VT TEST report write failed %{public}ld", (long)error.code);
    });
}

- (void)testVideo
{
    self.run.enabled = NO;
    self.results.text = @"测试进行中。请保持应用在前台。";
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        const OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        const OSType p010 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
        [self record:decode(@"h264-1080", 150, nv12, 1920, 1080)];
        [self record:decode(@"hevc-1080", 150, nv12, 1920, 1080)];
        [self record:decode(@"main10-1080", 150, p010, 1920, 1080)];
        [self record:decode(@"h264-4k", 900, nv12, 3840, 2160)];
        [self record:decode(@"hevc-4k", 900, nv12, 3840, 2160)];
        [self record:decode(@"main10-4k", 900, p010, 3840, 2160)];
        [self record:encode(kCMVideoCodecType_H264, @"H.264 硬编 1080p30")];
        [self record:encode(kCMVideoCodecType_HEVC, @"HEVC 硬编 1080p30")];
        [self record:@"完成"];
        dispatch_async(dispatch_get_main_queue(), ^{
            UIApplication.sharedApplication.idleTimerDisabled = NO;
            self.run.enabled = YES;
        });
    });
}
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(VideoProbe.class));
    }
}

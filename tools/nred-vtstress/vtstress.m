// vtstress: VideoToolbox 硬件解码压测器
//
// 目的：把 VCN0Dec 的偶发挂死（新解码会话上线时首笔提交不 retire）变成可复现的压测。
// 做法：用 AVAssetReader 强制走 VideoToolbox 解码，统计帧数与实际速度；
//       支持多进程并发（各自独立解码会话）与「高频建销会话」两种模式。
//
// 构建：./build.sh
// 用法：./vtstress <文件> [--frames N] [--loops N] [--churn N] [--quiet]
//   --frames  N  本次最多解 N 帧（默认 0 = 整段）
//   --loops   N  重复解码整段 N 次（默认 1）
//   --churn   N  每 N 帧丢弃并重建解码会话（默认 0 = 不重建）
//   --quiet      只打印最后一行汇总

#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

static BOOL quiet = NO;

static long decodeOnce(NSURL* url, long limit, long churn) {
    NSError* error = nil;
    AVURLAsset* asset = [AVURLAsset URLAssetWithURL:url options:nil];
    NSArray<AVAssetTrack*>* tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
    if (tracks.count == 0) {
        if (!quiet) { fprintf(stderr, "no video track\n"); }
        return -1;
    }
    AVAssetReader* reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    if (!reader) {
        if (!quiet) { fprintf(stderr, "reader init failed: %s\n", error.localizedDescription.UTF8String); }
        return -1;
    }
    NSDictionary* settings = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    AVAssetReaderTrackOutput* out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0]
                                                                           outputSettings:settings];
    out.alwaysCopiesSampleData = NO;
    if (![reader canAddOutput:out]) { fprintf(stderr, "can't add output\n"); return -1; }
    [reader addOutput:out];

    long frames = 0;
    long sinceChurn = 0;
    [reader startReading];
    while (limit <= 0 || frames < limit) {
        CMSampleBufferRef sb = [out copyNextSampleBuffer];
        if (!sb) { break; }
        frames++;
        sinceChurn++;
        CFRelease(sb);
        if (churn > 0 && sinceChurn >= churn && (limit <= 0 || frames < limit)) {
            // 丢掉整条解码会话，重建新的（模拟新的 VTDecoderXPCService 上线）
            sinceChurn = 0;
            [reader cancelReading];
            reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
            out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0] outputSettings:settings];
            out.alwaysCopiesSampleData = NO;
            [reader addOutput:out];
            [reader startReading];
        }
    }
    [reader cancelReading];
    return frames;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <file> [--frames N] [--loops N] [--churn N] [--quiet]\n", argv[0]);
            return 2;
        }
        NSString* path = [NSString stringWithUTF8String:argv[1]];
        long limit = 0, loops = 1, churn = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--frames") && i + 1 < argc) { limit = atol(argv[++i]); }
            else if (!strcmp(argv[i], "--loops") && i + 1 < argc) { loops = atol(argv[++i]); }
            else if (!strcmp(argv[i], "--churn") && i + 1 < argc) { churn = atol(argv[++i]); }
            else if (!strcmp(argv[i], "--quiet")) { quiet = YES; }
        }
        NSURL* url = [NSURL fileURLWithPath:path];
        NSDate* start = [NSDate date];
        long total = 0;
        for (long l = 0; l < loops; l++) {
            long n = decodeOnce(url, limit, churn);
            if (n < 0) { return 1; }
            total += n;
            if (!quiet) {
                printf("loop %ld: %ld frames\n", l + 1, n);
                fflush(stdout);
            }
        }
        double secs = -[start timeIntervalSinceNow];
        printf("frames=%ld loops=%ld churn=%ld secs=%.2f fps=%.1f pid=%d\n", total, loops, churn, secs,
               secs > 0 ? total / secs : 0.0, (int)getpid());
        fflush(stdout);
    }
    return 0;
}

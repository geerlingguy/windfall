// SPDX-License-Identifier: MIT
// TEMPORARY: when does a VTDecompressionSession hand out the decoder's own picture, and when a copy? On the Pi:
//   clang++ -std=c++20 -O2 probe_mac.cpp -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface \
//       -framework VideoToolbox -o probe && WINDFALL_VIDEO_LOG=1 windfall video ./probe FILE.h264 [pictures]
// FILE: H.264 with start codes and one slice for each picture, without B pictures.
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <VideoToolbox/VideoToolbox.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <time.h>
#include <vector>

static unsigned g_shown;
static void got(void *, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
    if (g_shown++ > 1) return;
    IOSurfaceRef s = image ? CVPixelBufferGetIOSurface(image) : nullptr;
    printf("    picture: status %d, surface %u, %zu bytes per row\n", int(status), s ? IOSurfaceGetID(s) : 0,
           image ? CVPixelBufferGetBytesPerRowOfPlane(image, 0) : 0);
}

int main(int argc, char **argv) {
    FILE *f = argc > 1 ? fopen(argv[1], "rb") : nullptr;
    if (!f) return fprintf(stderr, "usage: %s FILE.h264 [pictures]\n", argv[0]), 2;
    const unsigned most = argc > 2 ? unsigned(atoi(argv[2])) : 40;
    std::vector<uint8_t> all, part(1 << 20);
    for (size_t n; (n = fread(part.data(), 1, part.size(), f)) > 0;) all.insert(all.end(), part.begin(), part.begin() + long(n));
    std::vector<std::vector<uint8_t>> units;
    for (size_t i = 0, from = 0; i + 3 <= all.size(); ++i) {
        const bool start = !all[i] && !all[i + 1] && all[i + 2] == 1, end = i + 3 == all.size();
        if (!start && !end) continue;
        if (from) {
            size_t to = end ? all.size() : i;
            while (!end && to > from && !all[to - 1]) --to;
            units.emplace_back(all.begin() + long(from), all.begin() + long(to));
        }
        from = i + 3;
    }
    std::vector<uint8_t> sps, pps;
    for (const auto &u : units) ((u[0] & 31) == 7 && sps.empty() ? sps : (u[0] & 31) == 8 && pps.empty() ? pps : part) = u;
    const uint8_t *sets[] = {sps.data(), pps.data()};
    const size_t sizes[] = {sps.size(), pps.size()};
    CMVideoFormatDescriptionRef format = nullptr;
    if (CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, 2, sets, sizes, 4, &format)) return fprintf(stderr, "no parameter sets\n"), 1;
    const CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
    CFShow(format);

    enum { FORMAT = 1, SIZE = 2, SURFACE = 4, GL = 8, LIST = 16, METAL = 32, NONE = 64 };
    const struct { const char *name; int with; } tries[] = {
        {"no dictionary", NONE}, {"empty", 0}, {"format", FORMAT}, {"format in a list", FORMAT | LIST}, {"size", SIZE}, {"surface", SURFACE},
        {"format, size", FORMAT | SIZE}, {"format, surface", FORMAT | SURFACE}, {"format, size, surface", FORMAT | SIZE | SURFACE},
        {"as ffmpeg", FORMAT | SIZE | SURFACE | GL}, {"surface, Metal", SURFACE | METAL}};
    for (const auto &t : tries) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const auto number = [](int v) { return CFNumberCreate(nullptr, kCFNumberIntType, &v); };
        if (t.with & FORMAT) {
            CFTypeRef v = number(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
            if (t.with & LIST) v = CFArrayCreate(nullptr, &v, 1, &kCFTypeArrayCallBacks);
            CFDictionarySetValue(d, kCVPixelBufferPixelFormatTypeKey, v);
        }
        if (t.with & SIZE) CFDictionarySetValue(d, kCVPixelBufferWidthKey, number(size.width)), CFDictionarySetValue(d, kCVPixelBufferHeightKey, number(size.height));
        if (t.with & SURFACE)
            CFDictionarySetValue(d, kCVPixelBufferIOSurfacePropertiesKey,
                                 CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
        if (t.with & GL) CFDictionarySetValue(d, CFSTR("IOSurfaceOpenGLTextureCompatibility"), kCFBooleanTrue);
        if (t.with & METAL) CFDictionarySetValue(d, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
        const VTDecompressionOutputCallbackRecord out = {got, nullptr};
        VTDecompressionSessionRef session = nullptr;
        fflush(stdout);
        const OSStatus made = VTDecompressionSessionCreate(nullptr, format, nullptr, t.with & NONE ? nullptr : d, &out, &session);
        if (made) {
            printf("%-24s no session: %d\n", t.name, int(made));
            continue;
        }
        for (CFStringRef key : {kVTDecompressionPropertyKey_PixelBufferPoolIsShared, kVTDecompressionPropertyKey_PixelBufferPool,
                                kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder}) {
            CFTypeRef v = nullptr;
            const OSStatus status = VTSessionCopyProperty(session, key, nullptr, &v);
            printf("    "), fflush(stdout), CFShow(key), printf("    = %d ", int(status)), fflush(stdout);
            if (v) CFShow(v);
            else printf("\n");
        }
        unsigned n = 0, bad = 0;
        g_shown = 0;
        const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (const auto &u : units) {
            if ((u[0] & 31) != 5 && (u[0] & 31) != 1) continue;
            if (n++ >= most) break;
            const size_t bytes = u.size() + 4;
            CMBlockBufferRef block = nullptr;
            CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, bytes, nullptr, nullptr, 0, bytes, kCMBlockBufferAssureMemoryNowFlag, &block);
            const uint8_t length[4] = {uint8_t(u.size() >> 24), uint8_t(u.size() >> 16), uint8_t(u.size() >> 8), uint8_t(u.size())};
            CMBlockBufferReplaceDataBytes(length, block, 0, 4), CMBlockBufferReplaceDataBytes(u.data(), block, 4, u.size());
            CMSampleBufferRef sample = nullptr;
            CMSampleBufferCreateReady(nullptr, block, format, 1, 0, nullptr, 1, &bytes, &sample);
            bad += VTDecompressionSessionDecodeFrame(session, sample, kVTDecodeFrame_EnableAsynchronousDecompression, nullptr, nullptr) != 0;
            CFRelease(sample), CFRelease(block);
        }
        VTDecompressionSessionWaitForAsynchronousFrames(session);
        printf("%-24s %.1f pictures/s, %u refused\n", t.name, std::min(n, most) * 1e9 / double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from), bad);
        VTDecompressionSessionInvalidate(session), CFRelease(session);
    }
}

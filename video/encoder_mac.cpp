// SPDX-License-Identifier: MIT
// Part of WindfallVideo.dylib: the card's video encoder as a VideoToolbox encoder, for the program it is loaded into. It registers
// itself for H.264 and HEVC if `windfall-amdgpu video` runs, rated above macOS's own.
// WINDFALL_VIDEO_LOG=1 in the environment: what the program asks for, on stderr.
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <dispatch/dispatch.h>
#include <memory>
#include <mutex>
#include <thread>

#include "toolbox_mac.hpp"

extern "C" {
#pragma pack(push, 4)
struct EncoderClass {
    CMBaseClassVersion version;
    OSStatus (*startSession)(CMBaseObjectRef, void *session, CMVideoDimensions);
    OSStatus (*encodeFrame)(CMBaseObjectRef, void *frame, CVImageBufferRef, CMTime pts, CMTime duration, CFDictionaryRef, VTEncodeInfoFlags *);
    OSStatus (*completeFrames)(CMBaseObjectRef, CMTime until);
    OSStatus (*copySupportedPropertyDictionary)(CMBaseObjectRef, CFDictionaryRef *);
    void *reserved[8];
};
#pragma pack(pop)
struct EncoderVTable {
    const void *reserved;
    const CMBaseClass *base;
    const EncoderClass *encoder;
};
CMBaseClassID VTVideoEncoderGetClassID(void);
OSStatus VTRegisterVideoEncoderWithInfo(FourCharCode, CFDictionaryRef, void *create);
OSStatus VTEncoderSessionEmitEncodedFrame(void *session, void *frame, OSStatus, VTEncodeInfoFlags, CMSampleBufferRef);
OSStatus VTEncoderSessionSetPixelBufferAttributes(void *session, CFDictionaryRef);
}

namespace {

using namespace windfall;
using video::Aligned, video::logging, video::vram;
static_assert(offsetof(Aligned<EncoderClass>, table.startSession) % 8 == 0);

// macOS 26's newer names for the bit rate and quality, which HandBrake uses; older SDKs lack them
#define kVariableBitRate CFSTR("VariableBitRate")
#define kVbvMaxBitRate CFSTR("VBVMaxBitRate")
#define kVbvDuration CFSTR("VBVBufferDuration")
#define kConstantQuality CFSTR("ConstantQualityFactor")

// CoreVideo's names for ITU-T H.273's numbers
struct Color { int kind; uint32_t code; const CFStringRef *name; };
const Color kColors[] = {{0, 1, &kCVImageBufferColorPrimaries_ITU_R_709_2}, {0, 5, &kCVImageBufferColorPrimaries_EBU_3213},
                         {0, 6, &kCVImageBufferColorPrimaries_SMPTE_C}, {0, 9, &kCVImageBufferColorPrimaries_ITU_R_2020},
                         {0, 11, &kCVImageBufferColorPrimaries_DCI_P3}, {0, 12, &kCVImageBufferColorPrimaries_P3_D65},
                         {1, 1, &kCVImageBufferTransferFunction_ITU_R_709_2}, {1, 7, &kCVImageBufferTransferFunction_SMPTE_240M_1995},
                         {1, 13, &kCVImageBufferTransferFunction_sRGB}, {1, 14, &kCVImageBufferTransferFunction_ITU_R_2020},
                         {2, 1, &kCVImageBufferYCbCrMatrix_ITU_R_709_2}, {2, 6, &kCVImageBufferYCbCrMatrix_ITU_R_601_4},
                         {2, 7, &kCVImageBufferYCbCrMatrix_SMPTE_240M_1995}, {2, 9, &kCVImageBufferYCbCrMatrix_ITU_R_2020}};
uint32_t color_code(int kind, CFTypeRef name) {
    for (const Color &c : kColors)
        if (name && c.kind == kind && CFEqual(name, *c.name)) return c.code;
    return 0;
}
CFStringRef color_name(int kind, uint32_t code) {
    for (const Color &c : kColors)
        if (c.kind == kind && c.code == code) return *c.name;
    return nullptr;
}

constexpr uint32_t kPutThreads = 4; // on the Altra 2 were slower, and 8 too

double number(CFTypeRef v) {
    double d = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(static_cast<CFNumberRef>(v), kCFNumberDoubleType, &d);
    return d;
}
bool truth(CFTypeRef v) { return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue(static_cast<CFBooleanRef>(v)); }
CFNumberRef number(double v) { return CFNumberCreate(nullptr, kCFNumberDoubleType, &v); }

// One VTCompressionSession. The program's thread copies its pictures to the card, a second one has them encoded and hands
// them on, in order.
class Encoder {
public:
    explicit Encoder(bool hevc) : hevc_(hevc) {}
    ~Encoder() { stop(); }

    OSStatus start(void *session, CMVideoDimensions size) {
        session_ = session;
        format_.hevc = hevc_, format_.width = uint32_t(size.width), format_.height = uint32_t(size.height);
        if (!vcn::usable(format_)) {
            LOG("%dx%d is not a size for this encoder", size.width, size.height);
            return kVTCouldNotFindVideoEncoderErr;
        }
        const int formats[] = {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange};
        CFTypeRef n[4];
        const int values[] = {formats[0], formats[1], size.width, size.height};
        for (int i = 0; i < 4; ++i) n[i] = CFNumberCreate(nullptr, kCFNumberIntType, &values[i]);
        CFArrayRef list = CFArrayCreate(nullptr, n, 2, &kCFTypeArrayCallBacks);
        const void *keys[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey};
        const void *is[] = {list, n[2], n[3]};
        CFDictionaryRef wants = CFDictionaryCreate(nullptr, keys, is, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus status = VTEncoderSessionSetPixelBufferAttributes(session, wants);
        CFRelease(wants), CFRelease(list);
        for (CFTypeRef v : n) CFRelease(v);
        LOG("%s %dx%d starts: %d", hevc_ ? "HEVC" : "H.264", size.width, size.height, int(status));
        return status;
    }

    OSStatus encode(void *frame, CVImageBufferRef image, CMTime pts, CMTime duration, CFDictionaryRef options, VTEncodeInfoFlags *flags) {
        Picture p{frame, static_cast<CVImageBufferRef>(const_cast<void *>(CFRetain(image))), pts, duration,
                  options && truth(CFDictionaryGetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame)), 0};
        if (flags) *flags = kVTEncodeInfo_Asynchronous;
        if (!client_ && !failed_) {
            // The rate control wants the frame rate. Without a word about it, the second picture's time tells
            const bool known = rate_ > 0 || (CMTIME_IS_NUMERIC(duration) && CMTimeGetSeconds(duration) > 0);
            if (!known && !waiting_.frame) return waiting_ = p, noErr;
            begin(p);
        }
        if (waiting_.frame) submit(std::exchange(waiting_, {}));
        submit(p);
        return noErr;
    }
    OSStatus complete() {
        if (waiting_.frame) {
            if (!client_ && !failed_) begin(waiting_);
            submit(std::exchange(waiting_, {}));
        }
        std::unique_lock lock(mutex_);
        done_.wait(lock, [&] { return queue_.empty(); });
        return noErr;
    }
    void stop() {
        complete();
        {
            const std::lock_guard lock(mutex_);
            quit_ = true;
        }
        more_.notify_all();
        if (worker_.joinable()) worker_.join();
        client_.reset();
        if (description_) CFRelease(description_), description_ = nullptr;
    }

    OSStatus set(CFStringRef key, CFTypeRef v) {
        if (logging()) {
            CFStringRef text = CFStringCreateWithFormat(nullptr, nullptr, CFSTR("%@ = %@"), key, v ? v : CFSTR("nothing"));
            char line[300] = "";
            CFStringGetCString(text, line, sizeof line, kCFStringEncodingUTF8);
            CFRelease(text);
            LOG("%s", line);
        }
        const auto is = [&](CFStringRef name) { return CFEqual(key, name); };
        if (is(kVTCompressionPropertyKey_AverageBitRate)) average_ = number(v), constant_ = false;
        else if (is(kVariableBitRate)) average_ = number(v), constant_ = false;
        else if (is(kVTCompressionPropertyKey_ConstantBitRate)) average_ = number(v), constant_ = average_ > 0;
        else if (is(kVTCompressionPropertyKey_DataRateLimits)) {
            peak_ = window_ = 0; // bytes, seconds, ...: the first pair
            if (v && CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(static_cast<CFArrayRef>(v)) >= 2) {
                const double bytes = number(CFArrayGetValueAtIndex(static_cast<CFArrayRef>(v), 0));
                const double seconds = number(CFArrayGetValueAtIndex(static_cast<CFArrayRef>(v), 1));
                if (bytes > 0 && seconds > 0) peak_ = bytes * 8 / seconds, window_ = bytes * 8;
            }
        } else if (is(kVbvMaxBitRate)) vbvPeak_ = number(v);
        else if (is(kVbvDuration)) vbvSeconds_ = number(v);
        else if (is(kVTCompressionPropertyKey_Quality) || is(kConstantQuality)) quality_ = number(v);
        else if (is(kVTCompressionPropertyKey_MaxKeyFrameInterval)) interval_ = number(v);
        else if (is(kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) seconds_ = number(v);
        else if (is(kVTCompressionPropertyKey_ExpectedFrameRate)) rate_ = number(v);
        else if (is(kVTCompressionPropertyKey_RealTime)) realTime_ = truth(v);
        else if (is(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) fast_ = truth(v);
        else if (is(kVTCompressionPropertyKey_AllowFrameReordering)) {} // there is none
        else if (is(kVTCompressionPropertyKey_ProfileLevel)) return profile(v);
        else if (is(kVTCompressionPropertyKey_H264EntropyMode) && !hevc_) {
            if (v && CFEqual(v, kVTH264EntropyMode_CAVLC)) format_.profile = 66;
        } else if (is(kVTCompressionPropertyKey_ColorPrimaries)) format_.primaries = color_code(0, v);
        else if (is(kVTCompressionPropertyKey_TransferFunction)) format_.transfer = color_code(1, v);
        else if (is(kVTCompressionPropertyKey_YCbCrMatrix)) format_.matrix = color_code(2, v);
        else return kVTPropertyNotSupportedErr;
        return noErr;
    }
    CFTypeRef copy(CFStringRef key) {
        const auto is = [&](CFStringRef name) { return CFEqual(key, name); };
        const auto flag = [](bool on) { return CFRetain(on ? kCFBooleanTrue : kCFBooleanFalse); };
        if (is(kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) return flag(true);
        if (is(kVTCompressionPropertyKey_AllowFrameReordering)) return flag(false);
        if (is(kVTCompressionPropertyKey_RealTime)) return flag(realTime_);
        if (is(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) return flag(fast_);
        if (is(kVTCompressionPropertyKey_AverageBitRate)) return number(average_);
        if (is(kVariableBitRate)) return number(constant_ ? 0 : average_);
        if (is(kVbvMaxBitRate)) return number(vbvPeak_);
        if (is(kVbvDuration)) return number(vbvSeconds_);
        if (is(kVTCompressionPropertyKey_ConstantBitRate)) return number(constant_ ? average_ : 0);
        if (is(kVTCompressionPropertyKey_Quality) || is(kConstantQuality)) return number(quality_);
        if (is(kVTCompressionPropertyKey_MaxKeyFrameInterval)) return number(interval_);
        if (is(kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) return number(seconds_);
        if (is(kVTCompressionPropertyKey_ExpectedFrameRate)) return number(rate_);
        if (is(kVTCompressionPropertyKey_NumberOfPendingFrames)) {
            const std::lock_guard lock(mutex_);
            return number(double(queue_.size() + (waiting_.frame != nullptr)));
        }
        if (is(kVTCompressionPropertyKey_ProfileLevel))
            return CFRetain(hevc_                    ? kVTProfileLevel_HEVC_Main_AutoLevel
                            : format_.profile == 66  ? kVTProfileLevel_H264_Baseline_AutoLevel
                            : format_.profile == 77  ? kVTProfileLevel_H264_Main_AutoLevel
                                                     : kVTProfileLevel_H264_High_AutoLevel);
        if (is(kVTCompressionPropertyKey_H264EntropyMode) && !hevc_)
            return CFRetain(format_.profile == 66 ? kVTH264EntropyMode_CAVLC : kVTH264EntropyMode_CABAC);
        const uint32_t codes[] = {format_.primaries, format_.transfer, format_.matrix};
        const CFStringRef names[] = {kVTCompressionPropertyKey_ColorPrimaries, kVTCompressionPropertyKey_TransferFunction,
                                     kVTCompressionPropertyKey_YCbCrMatrix};
        for (int i = 0; i < 3; ++i)
            if (CFStringRef name = is(names[i]) ? color_name(i, codes[i]) : nullptr) return CFRetain(name);
        return nullptr;
    }

private:
    struct Picture {
        void *frame = nullptr;
        CVImageBufferRef image = nullptr; // until it is on the card
        CMTime pts{}, duration{};
        bool key = false;
        uint32_t slot = 0;
    };

    OSStatus profile(CFTypeRef v) {
        if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return kVTPropertyNotSupportedErr;
        const auto name = static_cast<CFStringRef>(v);
        if (hevc_) return CFEqual(name, kVTProfileLevel_HEVC_Main_AutoLevel) ? OSStatus(noErr) : OSStatus(kVTPropertyNotSupportedErr);
        const auto has = [&](CFStringRef part) { return CFStringFind(name, part, 0).location != kCFNotFound; };
        if (has(CFSTR("Baseline"))) format_.profile = 66;
        else if (has(CFSTR("_Main_"))) format_.profile = 77;
        else if (has(CFSTR("High"))) format_.profile = 100;
        else return kVTPropertyNotSupportedErr;
        return noErr;
    }

    // Opens the stream, once its first picture and the frame rate are known.
    void begin(const Picture &p) {
        CVImageBufferRef image = waiting_.image ? waiting_.image : p.image; // the first
        double fps = rate_;
        format_.timing = fps > 0;
        if (!(fps > 0) && CMTIME_IS_NUMERIC(p.duration)) fps = 1 / CMTimeGetSeconds(p.duration);
        if (!(fps > 0) && waiting_.image && CMTIME_IS_NUMERIC(p.pts) && CMTIME_IS_NUMERIC(waiting_.pts))
            fps = 1 / CMTimeGetSeconds(CMTimeSubtract(p.pts, waiting_.pts));
        if (!(fps >= 1 && fps <= 1000)) fps = 30;
        format_.fpsNum = uint32_t(lround(fps * 1000)), format_.fpsDen = 1000;
        if (std::fabs(fps - std::round(fps)) < 0.002) format_.fpsNum = uint32_t(lround(fps)), format_.fpsDen = 1;
        else if (std::fabs(fps * 1.001 - std::round(fps * 1.001)) < 0.002) format_.fpsNum = uint32_t(lround(fps * 1.001)) * 1000, format_.fpsDen = 1001;
        format_.fullRange = CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        const CFStringRef names[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey};
        uint32_t *codes[] = {&format_.primaries, &format_.transfer, &format_.matrix};
        for (int i = 0; i < 3; ++i)
            if (CFTypeRef v = *codes[i] ? nullptr : CVBufferCopyAttachment(image, names[i], nullptr)) *codes[i] = color_code(i, v), CFRelease(v);
        const double most = 400e6;
        format_.bitrate = uint32_t(std::clamp(average_, 0.0, most));
        if (!format_.bitrate && !(quality_ > 0)) format_.bitrate = uint32_t(std::clamp(format_.width * format_.height * fps * 0.1, 1e6, most));
        if (!(peak_ > 0) && vbvPeak_ > 0) peak_ = vbvPeak_, window_ = vbvPeak_ * (vbvSeconds_ > 0 ? vbvSeconds_ : 1);
        format_.peak = constant_ ? 0 : uint32_t(std::clamp(peak_ > 0 ? peak_ : format_.bitrate * 1.5, 0.0, most));
        format_.vbvBits = uint32_t(std::clamp(window_, 0.0, 4e9));
        if (!format_.bitrate) format_.peak = format_.vbvBits = 0, format_.qp = uint32_t(lround(40 - 22 * std::clamp(quality_, 0.0, 1.0)));
        format_.preset = fast_ ? 0 : realTime_ ? 1 : 2;
        double interval = interval_;
        if (seconds_ > 0) interval = interval > 0 ? std::min(interval, seconds_ * fps) : seconds_ * fps;
        format_.keyInterval = uint32_t(std::clamp(interval, 0.0, 1e9));

        auto client = std::make_unique<video::Client>(vram().at, vram().bytes);
        failed_ = !client->open(format_) || !describe(client->parameters());
        LOG("%s %ux%u at %.3f fps, %u kbit/s (up to %u), qp %u, a key frame every %u: %s", hevc_ ? "HEVC" : "H.264", format_.width,
            format_.height, fps, format_.bitrate / 1000, format_.peak / 1000, format_.qp, format_.keyInterval, failed_ ? "FAILED" : "ok");
        if (failed_) return;
        client_ = std::move(client);
        worker_ = std::thread([this] { work(); });
    }

    bool describe(const std::vector<uint8_t> &head) {
        const uint8_t *sets[3];
        size_t sizes[3], n = 0;
        for (const auto &[at, bytes] : vcn::nal_units(head.data(), head.size())) sets[n] = &head[at], sizes[n++] = bytes;
        const OSStatus status = hevc_ ? CMVideoFormatDescriptionCreateFromHEVCParameterSets(nullptr, n, sets, sizes, 4, nullptr, &description_)
                                      : CMVideoFormatDescriptionCreateFromH264ParameterSets(nullptr, n, sets, sizes, 4, &description_);
        if (status) LOG("CoreMedia does not take the parameter sets: %d", int(status));
        return !status;
    }

    void submit(Picture p) {
        if (!client_) return fail(p, kVTVideoEncoderMalfunctionErr);
        const OSType type = CVPixelBufferGetPixelFormatType(p.image);
        if ((type != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange && type != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) ||
            CVPixelBufferGetWidth(p.image) < format_.width || CVPixelBufferGetHeight(p.image) < format_.height)
            return fail(p, kVTPixelTransferNotSupportedErr);
        {
            std::unique_lock lock(mutex_);
            done_.wait(lock, [&] { return queue_.size() < video::kSlots; });
        }
        p.slot = next_++ % video::kSlots;
        CVPixelBufferLockBaseAddress(p.image, kCVPixelBufferLock_ReadOnly);
        const auto plane = [&](size_t i) { return static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(p.image, i)); };
        const uint8_t *luma = plane(0), *chroma = plane(1);
        const size_t lumaPitch = CVPixelBufferGetBytesPerRowOfPlane(p.image, 0), chromaPitch = CVPixelBufferGetBytesPerRowOfPlane(p.image, 1);
        const uint32_t parts = format_.width * format_.height > 1920 * 1200 ? kPutThreads : 1; // one core is too slow for 4K
        dispatch_apply(parts, DISPATCH_APPLY_AUTO, ^(size_t i) {
          client_->put(p.slot, luma, lumaPitch, chroma, chromaPitch, uint32_t(i), parts);
        });
        CVPixelBufferUnlockBaseAddress(p.image, kCVPixelBufferLock_ReadOnly);
        CFRelease(p.image), p.image = nullptr;
        {
            const std::lock_guard lock(mutex_);
            queue_.push_back(p);
            client_->request(p.slot, p.key); // now, while an earlier one is encoded; if the service is gone, work() finds out
        }
        more_.notify_all();
    }
    void fail(const Picture &p, OSStatus why) {
        CFRelease(p.image);
        VTEncoderSessionEmitEncodedFrame(session_, p.frame, why, 0, nullptr);
    }

    void work() {
        std::vector<uint8_t> coded;
        for (;;) {
            Picture p;
            {
                std::unique_lock lock(mutex_);
                more_.wait(lock, [&] { return quit_ || !queue_.empty(); });
                if (queue_.empty()) return;
                p = queue_.front();
            }
            bool key = false;
            CMSampleBufferRef sample = nullptr;
            OSStatus status = client_->finish(p.slot, coded, key) ? sample_of(p, coded, key, sample) : OSStatus(kVTVideoEncoderMalfunctionErr);
            if (status) LOG("a picture failed: %d", int(status));
            VTEncoderSessionEmitEncodedFrame(session_, p.frame, status, 0, sample);
            if (sample) CFRelease(sample);
            {
                const std::lock_guard lock(mutex_); // only now: complete() waits for the program to have it
                queue_.pop_front();
            }
            done_.notify_all();
        }
    }
    // With each NAL unit's length in front of it instead of start codes.
    OSStatus sample_of(const Picture &p, const std::vector<uint8_t> &coded, bool key, CMSampleBufferRef &sample) const {
        const auto units = vcn::nal_units(coded.data(), coded.size());
        size_t bytes = 0;
        for (const auto &u : units) bytes += 4 + u.second;
        if (!bytes) return kVTVideoEncoderMalfunctionErr;
        auto *to = static_cast<uint8_t *>(malloc(bytes));
        CMBlockBufferRef block = nullptr;
        OSStatus status = CMBlockBufferCreateWithMemoryBlock(nullptr, to, bytes, kCFAllocatorMalloc, nullptr, 0, bytes, 0, &block);
        if (status) return free(to), status;
        for (const auto &[at, size] : units) {
            for (int i = 0; i < 4; ++i) *to++ = uint8_t(size >> (24 - 8 * i));
            memcpy(to, &coded[at], size), to += size;
        }
        const CMSampleTimingInfo timing{p.duration, p.pts, p.pts};
        status = CMSampleBufferCreateReady(nullptr, block, description_, 1, 1, &timing, 1, &bytes, &sample);
        CFRelease(block);
        if (status) return status;
        CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(sample, true);
        auto *about = static_cast<CFMutableDictionaryRef>(const_cast<void *>(CFArrayGetValueAtIndex(list, 0)));
        CFDictionarySetValue(about, kCMSampleAttachmentKey_NotSync, key ? kCFBooleanFalse : kCFBooleanTrue);
        CFDictionarySetValue(about, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
        return noErr;
    }

    const bool hevc_;
    void *session_ = nullptr;
    vcn::Format format_;
    double average_ = 0, peak_ = 0, window_ = 0, quality_ = 0, interval_ = 0, seconds_ = 0, rate_ = 0, vbvPeak_ = 0, vbvSeconds_ = 0;
    bool constant_ = false, realTime_ = false, fast_ = false, failed_ = false;
    CMVideoFormatDescriptionRef description_ = nullptr;
    std::unique_ptr<video::Client> client_;
    Picture waiting_; // the first, until the second one's time is known
    uint32_t next_ = 0;

    std::mutex mutex_; // the queue and quit_
    std::condition_variable more_, done_;
    std::deque<Picture> queue_; // on the card
    bool quit_ = false;
    std::thread worker_;
};

Encoder *&self(CMBaseObjectRef o) { return video::self<Encoder>(o); }

CFDictionaryRef supported() {
    static const CFDictionaryRef all = [] {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const auto add = [&](CFStringRef type, CFStringRef access, std::initializer_list<CFStringRef> keys) {
            const void *k[] = {kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey}, *v[] = {type, access};
            CFDictionaryRef is = CFDictionaryCreate(nullptr, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            for (CFStringRef key : keys) CFDictionarySetValue(d, key, is);
            CFRelease(is);
        };
        add(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadWrite,
            {kVTCompressionPropertyKey_AverageBitRate, kVTCompressionPropertyKey_ConstantBitRate, kVTCompressionPropertyKey_Quality,
             kVTCompressionPropertyKey_MaxKeyFrameInterval, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
             kVTCompressionPropertyKey_ExpectedFrameRate, kVariableBitRate, kVbvMaxBitRate, kVbvDuration, kConstantQuality});
        add(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadWrite,
            {kVTCompressionPropertyKey_RealTime, kVTCompressionPropertyKey_AllowFrameReordering,
             kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality});
        add(kVTPropertyType_Enumeration, kVTPropertyReadWriteStatus_ReadWrite,
            {kVTCompressionPropertyKey_ProfileLevel, kVTCompressionPropertyKey_H264EntropyMode, kVTCompressionPropertyKey_DataRateLimits,
             kVTCompressionPropertyKey_ColorPrimaries, kVTCompressionPropertyKey_TransferFunction, kVTCompressionPropertyKey_YCbCrMatrix});
        add(kVTPropertyType_Number, kVTPropertyReadWriteStatus_ReadOnly, {kVTCompressionPropertyKey_NumberOfPendingFrames});
        add(kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly, {kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder});
        return d;
    }();
    return all;
}

const Aligned<CMBaseClass> kBase = {{}, {
    1, sizeof(Encoder *), nullptr,
    [](CMBaseObjectRef o) -> OSStatus { return self(o) ? self(o)->stop(), noErr : noErr; },
    [](CMBaseObjectRef o) { delete self(o), self(o) = nullptr; },
    [](CMBaseObjectRef) -> CFStringRef { return CFSTR("Windfall video encoder"); },
    [](CMBaseObjectRef o, CFStringRef key, CFAllocatorRef, void *out) -> OSStatus {
        CFTypeRef v = self(o)->copy(key);
        *static_cast<CFTypeRef *>(out) = v;
        return v ? OSStatus(noErr) : OSStatus(kVTPropertyNotSupportedErr);
    },
    [](CMBaseObjectRef o, CFStringRef key, CFTypeRef v) -> OSStatus { return self(o)->set(key, v); }, nullptr, nullptr}};
const Aligned<EncoderClass> kEncoder = {{}, {
    1, [](CMBaseObjectRef o, void *session, CMVideoDimensions size) -> OSStatus { return self(o)->start(session, size); },
    [](CMBaseObjectRef o, void *frame, CVImageBufferRef image, CMTime pts, CMTime duration, CFDictionaryRef options,
       VTEncodeInfoFlags *flags) -> OSStatus { return self(o)->encode(frame, image, pts, duration, options, flags); },
    [](CMBaseObjectRef o, CMTime) -> OSStatus { return self(o)->complete(); },
    [](CMBaseObjectRef, CFDictionaryRef *out) -> OSStatus {
        *out = static_cast<CFDictionaryRef>(CFRetain(supported()));
        return noErr;
    },
    {}}};
const EncoderVTable kTable = {nullptr, &kBase.table, &kEncoder.table};

OSStatus create(FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *out) {
    const OSStatus status = CMDerivedObjectCreate(allocator, &kTable, VTVideoEncoderGetClassID(), out);
    if (!status) self(*out) = new Encoder(codec == kCMVideoCodecType_HEVC);
    else LOG("CoreMedia does not make the encoder: %d", int(status));
    return status;
}

__attribute__((constructor)) void add_encoders() {
    const int fd = video::connect_to_service();
    if (fd < 0) return LOG("no service for the card runs");
    close(fd);
    const struct { FourCharCode codec; CFStringRef id, name; } all[] = {
        {kCMVideoCodecType_H264, CFSTR("org.windfall.video.h264"), CFSTR("Windfall H.264")},
        {kCMVideoCodecType_HEVC, CFSTR("org.windfall.video.hevc"), CFSTR("Windfall HEVC")}};
    for (const auto &e : all) {
        const int rating = 1100;
        CFNumberRef rate = CFNumberCreate(nullptr, kCFNumberIntType, &rating);
        const void *k[] = {CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated")};
        const void *v[] = {e.id, e.name, rate, kCFBooleanTrue};
        CFDictionaryRef about = CFDictionaryCreate(nullptr, k, v, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus status = VTRegisterVideoEncoderWithInfo(e.codec, about, reinterpret_cast<void *>(create));
        LOG("registered for %s: %d", e.codec == kCMVideoCodecType_HEVC ? "HEVC" : "H.264", int(status));
        CFRelease(about), CFRelease(rate);
    }
}

} // namespace

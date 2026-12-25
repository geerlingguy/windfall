// SPDX-License-Identifier: MIT
// Part of WindfallVideo.dylib: the card's video decoder as a VideoToolbox decoder, for the program it is loaded into. It
// registers itself for H.264 and HEVC if `windfall-amdgpu video` runs. What it refuses is left to macOS's own.
#include <condition_variable>
#include <deque>
#include <dlfcn.h>
#include <IOSurface/IOSurfaceRef.h>
#include <memory>
#include <mutex>
#include <thread>

#include "toolbox_mac.hpp"

extern "C" {
#pragma pack(push, 4)
struct DecoderClass { // VTVideoDecoderClass
    CMBaseClassVersion version;
    OSStatus (*startSession)(CMBaseObjectRef, void *session, CMVideoFormatDescriptionRef);
    OSStatus (*decodeFrame)(CMBaseObjectRef, void *frame, CMSampleBufferRef, VTDecodeFrameFlags, VTDecodeInfoFlags *);
    OSStatus (*copySupportedPropertyDictionary)(CMBaseObjectRef, CFDictionaryRef *);
    void *setProperties, *copySerializableProperties, *canAcceptFormatDescription;
    OSStatus (*finishDelayedFrames)(CMBaseObjectRef);
    void *reserved[3];
};
#pragma pack(pop)
struct DecoderVTable {
    const void *reserved;
    const CMBaseClass *base;
    const DecoderClass *decoder;
};
CMBaseClassID VTVideoDecoderGetClassID(void);
CVPixelBufferPoolRef VTDecoderSessionGetPixelBufferPool(void *session);
OSStatus VTDecoderSessionSetPixelBufferAttributes(void *session, CFDictionaryRef);
OSStatus VTDecoderSessionEmitDecodedFrame(void *session, void *frame, OSStatus, VTDecodeInfoFlags, CVImageBufferRef);
OSStatus VTRegisterVideoDecoder(FourCharCode, void *create);
}

namespace {

using namespace windfall;
using video::Aligned, video::logging, video::vram, video::Stream;
static_assert(offsetof(Aligned<DecoderClass>, table.startSession) % 8 == 0);

// One VTDecompressionSession. The program's thread reads the headers and copies the slices to the card, a second one has
// them decoded, and a third one fetches the pictures and hands them on, all in the stream's order.
class Decoder {
public:
    explicit Decoder(bool hevc) : hevc_(hevc) {
        if (hevc) stream_ = std::make_unique<video::HevcStream>();
        else stream_ = std::make_unique<video::AvcStream>();
    }
    ~Decoder() { stop(); }

    OSStatus start(void *session, CMVideoFormatDescriptionRef description) {
        session_ = session;
        size_t sets = 1;
        for (size_t i = 0; i < sets; ++i) {
            const uint8_t *data = nullptr;
            size_t bytes = 0;
            const OSStatus status =
                hevc_ ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(description, i, &data, &bytes, &sets, &lengthBytes_)
                      : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(description, i, &data, &bytes, &sets, &lengthBytes_);
            if (status) return LOG("no parameter sets: %d", int(status)), status;
            stream_->parameters({data, bytes});
        }
        fullRange_ = CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_FullRangeVideo) == kCFBooleanTrue;
        if (description_) CFRelease(description_);
        description_ = static_cast<CMVideoFormatDescriptionRef>(CFRetain(description));
        vcn::CodedFormat f;
        const bool known = stream_->format(f, crop_);
        LOG("%s %ux%u with %u bits, to decode: %s", hevc_ ? "HEVC" : "H.264", f.width, f.height, f.bits, known ? "ok" : "not for the card");
        return known ? begin(f) : OSStatus(kVTVideoDecoderUnsupportedDataFormatErr);
    }

    OSStatus decode(void *frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) {
        if (CMGetAttachment(sample, kCMSampleBufferAttachmentKey_ResetDecoderBeforeDecoding, nullptr) == kCFBooleanTrue) stream_->reset();
        CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
        data_.resize(block ? CMBlockBufferGetDataLength(block) : 0);
        Item item{frame, 0, noErr, false, !(flags & kVTDecodeFrame_DoNotOutputFrame), {}, nullptr};
        if (data_.empty() || CMBlockBufferCopyDataBytes(block, 0, data_.size(), data_.data())) item.status = kVTVideoDecoderBadDataErr;
        std::vector<video::Unit> units;
        for (size_t at = 0; at + size_t(lengthBytes_) <= data_.size();) {
            size_t bytes = 0;
            for (int i = 0; i < lengthBytes_; ++i) bytes = bytes << 8 | data_[at++];
            bytes = std::min(bytes, data_.size() - at);
            if (bytes) units.push_back({&data_[at], bytes});
            at += bytes;
        }
        vcn::CodedFormat f;
        video::Crop crop;
        auto picture = std::make_unique<vcn::Picture>();
        const Stream::Result r = item.status ? Stream::BAD : stream_->picture(units, *picture, slices_);
        if (r == Stream::SKIPPED) item.dropped = true;
        else if (r == Stream::UNSUPPORTED) item.status = kVTVideoDecoderUnsupportedDataFormatErr;
        else if (r == Stream::BAD) item.status = kVTVideoDecoderBadDataErr;
        else if (stream_->format(f, crop) && (f != format_ || crop.width != crop_.width || crop.height != crop_.height)) {
            finish(); // new parameter sets within the stream
            crop_ = crop, item.status = begin(f);
        }
        if (r == Stream::READY && !item.status) {
            {
                std::unique_lock lock(mutex_);
                done_.wait(lock, [&] { return onCard_ < video::kSlots; });
                ++onCard_;
            }
            item.slot = next_++ % video::kSlots;
            if (client_->put(item.slot, slices_)) item.picture = std::move(picture);
            else item.status = kVTVideoDecoderBadDataErr, item.holds = true;
            item.crop = crop_;
        }
        {
            const std::lock_guard lock(mutex_);
            queue_.push_back(std::move(item));
        }
        more_.notify_all();
        if (flags & kVTDecodeFrame_EnableAsynchronousDecompression) {
            if (info) *info = kVTDecodeInfo_Asynchronous;
        } else {
            finish();
        }
        return noErr;
    }

    OSStatus finish() { // until the program has all pictures
        std::unique_lock lock(mutex_);
        done_.wait(lock, [&] { return queue_.empty() && fetch_.empty(); });
        return noErr;
    }
    void stop() {
        finish();
        {
            const std::lock_guard lock(mutex_);
            quit_ = true;
        }
        more_.notify_all();
        for (std::thread *t : {&decoding_, &fetching_})
            if (t->joinable()) t->join();
        client_.reset();
        if (description_) CFRelease(description_), description_ = nullptr;
    }

private:
    struct Item {
        void *frame;
        uint32_t slot;
        OSStatus status;
        bool dropped, shown;
        video::Crop crop;
        std::unique_ptr<vcn::Picture> picture; // none: nothing to decode
        bool holds = false;                    // a slot, without a picture
    };

    OSStatus begin(const vcn::CodedFormat &f) { // nothing is on its way
        const int type = f.bits > 8 ? (fullRange_ ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
                                    : (fullRange_ ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        const int values[] = {type, int(crop_.width), int(crop_.height)};
        CFTypeRef n[3];
        for (int i = 0; i < 3; ++i) n[i] = CFNumberCreate(nullptr, kCFNumberIntType, &values[i]);
        CFDictionaryRef none = CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *keys[] = {kCVPixelBufferPixelFormatTypeKey, kCVPixelBufferWidthKey, kCVPixelBufferHeightKey, kCVPixelBufferIOSurfacePropertiesKey};
        const void *is[] = {n[0], n[1], n[2], none};
        CFDictionaryRef gives = CFDictionaryCreate(nullptr, keys, is, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        gives = attributes(gives, n);
        const int knobs = getenv("WINDFALL_VIDEO_ATTRIBUTES") ? atoi(getenv("WINDFALL_VIDEO_ATTRIBUTES")) : 0; // TEMPORARY
        if (knobs & 128) {
            using Wanted = CFDictionaryRef (*)(void *);
            const auto wanted = reinterpret_cast<Wanted>(dlsym(RTLD_DEFAULT, "VTDecoderSessionGetDestinationPixelBufferAttributes"));
            CFDictionaryRef w = wanted ? wanted(session_) : nullptr;
            if (w) CFRelease(gives), gives = CFDictionaryCreateCopy(nullptr, w);
        }
        const OSStatus status = VTDecoderSessionSetPixelBufferAttributes(session_, gives);
        if (logging()) {
            using Wanted = CFDictionaryRef (*)(void *);
            const auto wanted = reinterpret_cast<Wanted>(dlsym(RTLD_DEFAULT, "VTDecoderSessionGetDestinationPixelBufferAttributes"));
            LOG("asked where the pictures go: %s", wanted ? "" : "no such function");
            if (wanted) show("the program wants", wanted(session_));
            show("the decoder gives", gives);
            CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(session_);
            show("the pool", pool ? CVPixelBufferPoolGetPixelBufferAttributes(pool) : nullptr);
        }
        CFRelease(gives), CFRelease(none);
        for (CFTypeRef v : n) CFRelease(v);
        if (status) return LOG("the session takes no such pictures: %d", int(status)), status;
        if (client_ && f == format_) return noErr;
        client_.reset(); // gives its memory back first
        auto client = std::make_unique<video::DecoderClient>(vram().at, vram().bytes);
        if (!vram().at || !client->open(f)) return LOG("the card does not take the stream"), OSStatus(kVTVideoDecoderNotAvailableNowErr);
        client_ = std::move(client), format_ = f;
        if (!decoding_.joinable()) decoding_ = std::thread([this] { decode_all(); }), fetching_ = std::thread([this] { fetch_all(); });
        return noErr;
    }

    static void show(const char *what, CFTypeRef v) {
        CFStringRef s = v ? CFCopyDescription(v) : nullptr;
        char text[4096] = "nothing";
        if (s) CFStringGetCString(s, text, sizeof text, kCFStringEncodingUTF8), CFRelease(s);
        LOG("%s: %s", what, text);
    }
    // TEMPORARY, to find out when VideoToolbox stops copying the pictures once more: WINDFALL_VIDEO_ATTRIBUTES
    static CFDictionaryRef attributes(CFDictionaryRef usual, const CFTypeRef *n) {
        const char *want = getenv("WINDFALL_VIDEO_ATTRIBUTES");
        const int which = want ? atoi(want) : 0;
        if (!which) return usual;
        CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(nullptr, 0, usual);
        CFRelease(usual);
        if (which & 1) { // as WebKit's decoders do
            CFArrayRef formats = CFArrayCreate(nullptr, const_cast<const void **>(n), 1, &kCFTypeArrayCallBacks);
            CFDictionarySetValue(d, kCVPixelBufferPixelFormatTypeKey, formats);
            CFRelease(formats);
        }
        if (which & 2) CFDictionaryRemoveValue(d, kCVPixelBufferIOSurfacePropertiesKey);
        if (which & 4) CFDictionaryRemoveValue(d, kCVPixelBufferWidthKey), CFDictionaryRemoveValue(d, kCVPixelBufferHeightKey);
        if (which & 8) CFDictionarySetValue(d, CFSTR("IOSurfaceOpenGLTextureCompatibility"), kCFBooleanTrue);
        if (which & 16) CFDictionarySetValue(d, kCVPixelBufferMetalCompatibilityKey, kCFBooleanTrue);
        return d;
    }

    void decode_all() {
        for (;;) {
            Item *item = nullptr;
            {
                std::unique_lock lock(mutex_);
                more_.wait(lock, [&] { return quit_ || !queue_.empty(); });
                if (queue_.empty()) return;
                item = &queue_.front(); // a deque leaves it in its place
            }
            if (item->picture && !client_->decode(item->slot, *item->picture)) item->status = kVTVideoDecoderMalfunctionErr;
            {
                const std::lock_guard lock(mutex_);
                fetch_.push_back(std::move(*item)), queue_.pop_front();
            }
            more_.notify_all();
        }
    }
    void fetch_all() {
        for (;;) {
            Item *item = nullptr;
            {
                std::unique_lock lock(mutex_);
                more_.wait(lock, [&] { return (quit_ && queue_.empty()) || !fetch_.empty(); });
                if (fetch_.empty()) return;
                item = &fetch_.front();
            }
            CVPixelBufferRef image = nullptr;
            if (item->picture && !item->status && item->shown) item->status = fetch(*item, image);
            if (item->status) LOG("a picture failed: %d", int(item->status));
            const bool held = item->picture || item->holds;
            VTDecoderSessionEmitDecodedFrame(session_, item->frame, item->status, (item->dropped ? VTDecodeInfoFlags(kVTDecodeInfo_FrameDropped) : 0) | (getenv("WINDFALL_VIDEO_ATTRIBUTES") && atoi(getenv("WINDFALL_VIDEO_ATTRIBUTES")) & 512 ? 4u : 0u), image);
            if (image) CVPixelBufferRelease(image);
            {
                const std::lock_guard lock(mutex_); // only now: finish() waits for the program to have it
                fetch_.pop_front(), onCard_ -= held;
            }
            done_.notify_all();
        }
    }
    OSStatus fetch(const Item &item, CVPixelBufferRef &image) const {
        CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(session_);
        const int knobs = getenv("WINDFALL_VIDEO_ATTRIBUTES") ? atoi(getenv("WINDFALL_VIDEO_ATTRIBUTES")) : 0; // TEMPORARY
        if (knobs & 256) {
            const auto wanted = reinterpret_cast<CFDictionaryRef (*)(void *)>(dlsym(RTLD_DEFAULT, "VTDecoderSessionGetDestinationPixelBufferAttributes"));
            pool = nullptr;
            CVPixelBufferCreate(nullptr, crop_.width, crop_.height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, wanted ? wanted(session_) : nullptr, &image);
        }
        const OSStatus status = image ? OSStatus(noErr) : pool ? CVPixelBufferPoolCreatePixelBuffer(nullptr, pool, &image) : OSStatus(kVTAllocationFailedErr);
        if (status) return status;
        if (logging() && !shown_++) show("the first picture's buffer", CVPixelBufferCopyCreationAttributes(image));
        CVPixelBufferLockBaseAddress(image, 0);
        const auto plane = [&](size_t i) { return static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, i)); };
        client_->get(item.slot, item.crop, plane(0), CVPixelBufferGetBytesPerRowOfPlane(image, 0), plane(1), CVPixelBufferGetBytesPerRowOfPlane(image, 1));
        CVPixelBufferUnlockBaseAddress(image, 0);
        if (logging() && shown_ < 3) ++shown_, LOG("decoded into surface %u", IOSurfaceGetID(CVPixelBufferGetIOSurface(image)));
        if (knobs & 32) return noErr;
        if (knobs & 64) { // everything that the format says
            CFDictionaryRef all = CMFormatDescriptionGetExtensions(description_);
            if (all) CVBufferSetAttachments(image, all, kCVAttachmentMode_ShouldPropagate);
            return noErr;
        }
        const struct { CFStringRef from, to; } about[] = {
            {kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey},
            {kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey},
            {kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey},
            {kCMFormatDescriptionExtension_ChromaLocationTopField, kCVImageBufferChromaLocationTopFieldKey},
            {kCMFormatDescriptionExtension_PixelAspectRatio, kCVImageBufferPixelAspectRatioKey}};
        for (const auto &a : about)
            if (CFTypeRef v = CMFormatDescriptionGetExtension(description_, a.from)) CVBufferSetAttachment(image, a.to, v, kCVAttachmentMode_ShouldPropagate);
        return noErr;
    }

    const bool hevc_;
    std::unique_ptr<Stream> stream_;
    void *session_ = nullptr;
    CMVideoFormatDescriptionRef description_ = nullptr;
    int lengthBytes_ = 4; // in front of each NAL unit
    bool fullRange_ = false;
    vcn::CodedFormat format_;
    video::Crop crop_;
    std::vector<uint8_t> data_, slices_;
    std::unique_ptr<video::DecoderClient> client_;
    uint32_t next_ = 0;
    mutable unsigned shown_ = 0; // TEMPORARY

    std::mutex mutex_; // what follows, but for the threads
    std::condition_variable more_, done_;
    std::deque<Item> queue_, fetch_; // to decode, and decoded
    uint32_t onCard_ = 0;            // slots in use
    bool quit_ = false;
    std::thread decoding_, fetching_;
};

Decoder *&self(CMBaseObjectRef o) { return video::self<Decoder>(o); }

const Aligned<CMBaseClass> kBase = {{}, {
    1, sizeof(Decoder *), nullptr,
    [](CMBaseObjectRef o) -> OSStatus { return self(o) ? self(o)->stop(), noErr : noErr; },
    [](CMBaseObjectRef o) { delete self(o), self(o) = nullptr; },
    [](CMBaseObjectRef) -> CFStringRef { return CFSTR("Windfall video decoder"); },
    [](CMBaseObjectRef, CFStringRef key, CFAllocatorRef, void *out) -> OSStatus {
        LOG("asked for %s", CFStringGetCStringPtr(key, kCFStringEncodingUTF8));
        if (!CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) return kVTPropertyNotSupportedErr;
        *static_cast<CFTypeRef *>(out) = CFRetain(kCFBooleanTrue);
        return noErr;
    },
    [](CMBaseObjectRef, CFStringRef key, CFTypeRef) -> OSStatus {
        LOG("told %s", CFStringGetCStringPtr(key, kCFStringEncodingUTF8));
        return CFEqual(key, kVTDecompressionPropertyKey_RealTime) ? OSStatus(noErr) : OSStatus(kVTPropertyNotSupportedErr);
    }, nullptr, nullptr}};
const Aligned<DecoderClass> kDecoder = {{}, {
    1, [](CMBaseObjectRef o, void *session, CMVideoFormatDescriptionRef d) -> OSStatus { return self(o)->start(session, d); },
    [](CMBaseObjectRef o, void *frame, CMSampleBufferRef sample, VTDecodeFrameFlags flags, VTDecodeInfoFlags *info) -> OSStatus {
        return self(o)->decode(frame, sample, flags, info);
    },
    nullptr, nullptr, nullptr, nullptr, [](CMBaseObjectRef o) -> OSStatus { return self(o)->finish(); }, {}}};
const DecoderVTable kTable = {nullptr, &kBase.table, &kDecoder.table};

OSStatus create(FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *out) {
    const OSStatus status = CMDerivedObjectCreate(allocator, &kTable, VTVideoDecoderGetClassID(), out);
    if (!status) self(*out) = new Decoder(codec == kCMVideoCodecType_HEVC);
    else LOG("CoreMedia does not make the decoder: %d", int(status));
    return status;
}

__attribute__((constructor)) void add_decoders() {
    const int fd = video::connect_to(video::kSocket);
    if (fd < 0) return;
    close(fd);
    // As for encoders, where there is one: it takes a rating and says that this is hardware
    using WithInfo = OSStatus (*)(FourCharCode, CFDictionaryRef, void *);
    const auto withInfo = reinterpret_cast<WithInfo>(dlsym(RTLD_DEFAULT, "VTRegisterVideoDecoderWithInfo"));
    for (const FourCharCode codec : {kCMVideoCodecType_H264, kCMVideoCodecType_HEVC}) {
        const bool hevc = codec == kCMVideoCodecType_HEVC;
        const int rating = 1100;
        CFNumberRef rate = CFNumberCreate(nullptr, kCFNumberIntType, &rating);
        const void *k[] = {CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"), CFSTR("VTRating"), CFSTR("VTIsHardwareAccelerated")};
        const void *v[] = {hevc ? CFSTR("org.windfall.video.decoder.hevc") : CFSTR("org.windfall.video.decoder.h264"),
                           hevc ? CFSTR("Windfall HEVC decoder") : CFSTR("Windfall H.264 decoder"), rate, kCFBooleanTrue};
        CFDictionaryRef about = CFDictionaryCreate(nullptr, k, v, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const OSStatus status = withInfo ? withInfo(codec, about, reinterpret_cast<void *>(create))
                                         : VTRegisterVideoDecoder(codec, reinterpret_cast<void *>(create));
        LOG("registered to decode %s%s: %d", hevc ? "HEVC" : "H.264", withInfo ? "" : " (without a rating)", int(status));
        CFRelease(about), CFRelease(rate);
    }
}

} // namespace

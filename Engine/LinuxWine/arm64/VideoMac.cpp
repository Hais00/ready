// SPDX-License-Identifier: GPL-3.0-only
// The Mac's own decoder, for what the card's driver does not decode. It
// answers one frame at a time, the way VA-API asks: a frame that is not shown
// comes out through a show_existing_frame of a slot that it fills.
#include "Video.hpp"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>

namespace ready_video {
namespace {
constexpr CMVideoCodecType codecVP9 = 'vp09', codecAV1 = 'av01';

template <class T> struct Owned {
    T value{};
    Owned() = default;
    Owned(T v) : value(v) {}
    ~Owned() { if (value) CFRelease(value); }
    Owned(const Owned &) = delete;
    Owned &operator=(const Owned &) = delete;
    operator T() const { return value; }
};
CFMutableDictionaryRef dictionary()
{
    return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

struct MacDecoder final : Decoder {
    Copies &copies;
    const bool av1;
    VTDecompressionSessionRef session{};
    CMVideoFormatDescriptionRef format{};
    int64_t number = 0;
    // Set by the callback, before the synchronous call returns.
    std::shared_ptr<Picture> target;
    uint32_t width = 0, height = 0;
    bool filled = false, convert = false;

    MacDecoder(Copies &c, unsigned profile) : copies(c), av1(profile == READY_VIDEO_AV1) {}
    ~MacDecoder() override { close(); }
    const char *name() const override { return "mac"; }

    void close()
    {
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
        if (format) CFRelease(format);
        session = nullptr;
        format = nullptr;
    }

    static void output(void *context, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime)
    {
        auto &self = *static_cast<MacDecoder *>(context);
        if (status) fprintf(stderr, "Ready A64 video mac picture status=%d\n", int(status));
        else if (image && self.target) self.filled = self.store(image);
    }

    bool store(CVImageBufferRef image)
    {
        if (CVPixelBufferGetWidth(image) < width || CVPixelBufferGetHeight(image) < height || CVPixelBufferGetPlaneCount(image) != 2)
            return false;
        uint8_t *staging = copies.staging(*target);
        if (!staging || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return false;
        for (size_t plane = 0; plane < 2; ++plane) {
            const auto *source = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
            const size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
            const size_t rows = plane ? (height + 1) / 2 : height, bytes = plane ? (width + 1) / 2 * 2 : width;
            auto *to = staging + target->planes[plane].offset;
            for (size_t row = 0; row < rows; ++row) memcpy(to + row * target->planes[plane].rowPitch, source + row * pitch, bytes);
        }
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        return copies.upload(target, convert);
    }

    bool open(const Frame &frame, CFStringRef atom, const std::vector<uint8_t> &configuration)
    {
        close();
        Owned<CFDataRef> data(CFDataCreate(nullptr, configuration.data(), CFIndex(configuration.size())));
        Owned<CFMutableDictionaryRef> atoms(dictionary()), extensions(dictionary()), attributes(dictionary()), surface(dictionary()),
            specification(dictionary());
        CFDictionarySetValue(atoms, atom, data);
        CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
        if (CMVideoFormatDescriptionCreate(nullptr, av1 ? codecAV1 : codecVP9, int32_t(frame.width), int32_t(frame.height), extensions, &format))
            return false;
        // The range of the stream, so that no value is converted.
        const int32_t pixels = frame.fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        Owned<CFNumberRef> pixelFormat(CFNumberCreate(nullptr, kCFNumberSInt32Type, &pixels));
        CFDictionarySetValue(attributes, kCVPixelBufferPixelFormatTypeKey, pixelFormat);
        CFDictionarySetValue(attributes, kCVPixelBufferIOSurfacePropertiesKey, surface);
        // Leave software decoding to the caller.
        CFDictionarySetValue(specification, kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder, kCFBooleanTrue);
        const VTDecompressionOutputCallbackRecord callback{output, this};
        const auto status = VTDecompressionSessionCreate(nullptr, format, specification, attributes, &callback, &session);
        if (status) fprintf(stderr, "Ready A64 video mac session status=%d\n", int(status));
        return !status;
    }

    bool send(const Frame &frame, std::vector<uint8_t> &sample, bool visible, std::shared_ptr<Picture> picture)
    {
        Owned<CMBlockBufferRef> block;
        Owned<CMSampleBufferRef> buffer;
        const size_t bytes = sample.size();
        const CMSampleTimingInfo timing{CMTimeMake(1, 60), CMTimeMake(number++, 60), kCMTimeInvalid};
        if (CMBlockBufferCreateWithMemoryBlock(nullptr, sample.data(), bytes, kCFAllocatorNull, nullptr, 0, bytes, 0, &block.value) ||
            CMSampleBufferCreateReady(nullptr, block, format, 1, 1, &timing, 1, &bytes, &buffer.value)) return false;
        target = std::move(picture);
        width = frame.width;
        height = frame.height;
        filled = false;
        const auto status = VTDecompressionSessionDecodeFrame(session, buffer, 0, nullptr, nullptr);
        target.reset();
        if (status) fprintf(stderr, "Ready A64 video mac frame status=%d\n", int(status));
        return !status && (filled || !visible);
    }

    bool decode(const VP9Frame &frame, std::shared_ptr<Picture> picture, bool matrix) override
    {
        convert = matrix;
        // Profile 0, level 6.2, 8 bit 4:2:0, colours unspecified.
        if (!session && !(frame.key && open(frame, CFSTR("vpcC"), {1, 0, 0, 0, 0, 62, uint8_t(8 << 4 | 1 << 1 | frame.fullRange),
                                                                   2, 2, 2, 0, 0}))) return false;
        std::vector<uint8_t> sample(frame.data.begin(), frame.data.end());
        if (!frame.shown && frame.refresh) {
            // A superframe: the frame, one byte that shows a slot it fills, the index.
            const uint8_t show = uint8_t(0x88 | std::countr_zero(frame.refresh)), marker = 0xc0 | 3 << 3 | 1;
            sample.push_back(show);
            sample.push_back(marker);
            for (const size_t size : {frame.data.size(), size_t(1)})
                for (unsigned i = 0; i < 4; ++i) sample.push_back(uint8_t(size >> (8 * i)));
            sample.push_back(marker);
        }
        return send(frame, sample, frame.shown || frame.refresh, std::move(picture));
    }

    bool decode(const AV1Frame &frame, const AV1Stream &stream, std::shared_ptr<Picture> picture, bool matrix) override
    {
        convert = matrix;
        const auto &sequence = stream.sequence();
        if (!session) {
            const auto fixed = stream.configuration();
            std::vector<uint8_t> configuration(fixed.begin(), fixed.end());
            configuration.insert(configuration.end(), frame.sequence.begin(), frame.sequence.end());
            if (!frame.key || !open(frame, CFSTR("av1C"), configuration)) return false;
        }
        // Showing a hidden key frame would also reset the references.
        if (!frame.shown && frame.key) return false;
        std::vector<uint8_t> sample;
        if (frame.key) sample.assign(frame.sequence.begin(), frame.sequence.end());
        sample.insert(sample.end(), frame.data.begin(), frame.data.end());
        const bool showable = !frame.shown && frame.showable;
        if (showable && frame.refresh) {
            uint64_t bits = 1u << 3 | unsigned(std::countr_zero(frame.refresh)); // show_existing_frame, slot
            unsigned count = 4;
            if (sequence.flags.frame_id_numbers_present_flag) {
                const unsigned id = sequence.additional_frame_id_length_minus_1 + sequence.delta_frame_id_length_minus_2 + 3u;
                bits = bits << id | frame.info.current_frame_id;
                count += id;
            }
            if (stream.timed()) return false; // nobody knows the time of this one
            bits = bits << 1 | 1; // trailing bits
            ++count;
            const unsigned padding = (8 - count % 8) % 8, bytes = (count + padding) / 8;
            bits <<= padding;
            sample.push_back(3 << 3 | 2); // OBU_FRAME_HEADER with a size
            sample.push_back(uint8_t(bytes));
            for (unsigned i = bytes; i--; ) sample.push_back(uint8_t(bits >> (8 * i)));
        }
        return send(frame, sample, frame.shown || showable, std::move(picture));
    }
};
}

std::vector<Offer> macOffers()
{
    std::vector<Offer> offers;
    if (__builtin_available(macOS 11.0, *)) {
        VTRegisterSupplementalVideoDecoderIfAvailable(codecVP9);
        // VideoToolbox gives no size limit. Propagate refusal to the caller.
        if (VTIsHardwareDecodeSupported(codecVP9)) offers.push_back({READY_VIDEO_VP9, 8192, 4320});
        if (VTIsHardwareDecodeSupported(codecAV1)) offers.push_back({READY_VIDEO_AV1, 8192, 4320});
    }
    return offers;
}

std::unique_ptr<Decoder> openMac(Copies &copies, unsigned profile)
{
    const auto offers = macOffers();
    if (std::none_of(offers.begin(), offers.end(), [&](const Offer &o) { return o.profile == profile; })) return nullptr;
    return std::make_unique<MacDecoder>(copies, profile);
}
}

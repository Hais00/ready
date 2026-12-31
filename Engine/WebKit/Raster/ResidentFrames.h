// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "ReadyResidentDecoder.h"
#include "WebVideoProtocol.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <map>
#include <span>

// Only the request thread mutates this table. The completion thread
// keeps its own leases, which may outlive both token and decoder.
class ResidentFrames {
public:
    using Token = std::array<uint64_t, 2>;
    static constexpr uint32_t slots = 8; // Raster.comp
    static constexpr uint32_t maxPacket = sizeof(uint64_t) + sizeof(web_video::Request) + web_video::maxBytes;
    static_assert(sizeof(Token) == 16);
    explicit ResidentFrames(Gpu &gpu) : gpu(gpu)
    {
        VkPhysicalDeviceProperties props{};
        gpu.GetPhysicalDeviceProperties(gpu.device.physical, &props);
        const auto &limits = props.limits;
        supported = !gpu.decoders.empty() && limits.maxPerStageDescriptorStorageBuffers >= slots + 2
            && limits.maxDescriptorSetStorageBuffers >= slots + 2 && limits.maxPerStageResources >= slots + 2;
    }
    bool available() const { return supported; }

    std::shared_ptr<const ReadyResidentFrame> find(const Token &token) const
    {
        const auto i = frames.find(token);
        return i == frames.end() ? nullptr : i->second;
    }

    std::vector<uint8_t> perform(uint32_t action, std::span<const uint8_t> payload)
    {
        if (!supported) return {};
        if (action == 1) return decode(payload);
        if (action == 4 && payload.size() == sizeof(uint64_t)) {
            uint64_t stream;
            std::memcpy(&stream, payload.data(), sizeof(stream));
            if (decoders.erase(stream)) return {1};
            return {};
        }
        if (payload.size() != sizeof(Token)) return {};
        Token token;
        std::memcpy(&token, payload.data(), sizeof(token));
        const auto it = frames.find(token);
        if (it == frames.end()) return {};
        if (action == 2) {
            // The one explicit request that materializes a video picture
            // in host memory. Normal composition never invokes readback.
            std::vector<uint8_t> result(it->second->byteCount);
            if (it->second->readback(result.data(), result.size())) return result;
        } else if (action == 3) {
            if (it->second.use_count() > 1)
                retiring.emplace_back(it->second, it->second->byteCount);
            else retained -= it->second->byteCount;
            frames.erase(it);
            return {1};
        }
        return {};
    }

private:
    struct Stream {
        web_video::Request first;
        std::unique_ptr<ReadyResidentDecoder> decoder;
    };
    Gpu &gpu;
    std::map<uint64_t, Stream> decoders;
    std::map<Token, std::shared_ptr<ReadyResidentFrame>> frames;
    std::vector<std::pair<std::weak_ptr<ReadyResidentFrame>, size_t>> retiring;
    size_t retained = 0;
    bool supported = false;

    std::vector<uint8_t> decode(std::span<const uint8_t> payload)
    {
        uint64_t id;
        web_video::Request request;
        if (payload.size() < sizeof(id) + sizeof(request)) return {};
        std::memcpy(&id, payload.data(), sizeof(id));
        std::memcpy(&request, payload.data() + sizeof(id), sizeof(request));
        auto data = payload.subspan(sizeof(id) + sizeof(request));
        if (!id || !request.valid() || request.op == web_video::encodeH264 || data.size() != request.size) return {};
        const auto expected = request.decodedBytes();
        auto stream = decoders.find(id);
        const bool changed = stream != decoders.end() && !stream->second.first.sameStream(request);
        if (changed) {
            decoders.erase(stream);
            stream = decoders.end();
        }
        // An early release removes access to the token immediately, but
        // does not free its budget while a shader can still read it.
        std::erase_if(retiring, [&](const auto &lease) {
            if (!lease.first.expired()) return false;
            retained -= lease.second;
            return true;
        });
        if (frames.size() >= 32 || expected > (512u << 20) - retained) {
            decoders.erase(id); // a skipped reference invalidates predictive decoding
            return {};
        }
        try {
            if (stream == decoders.end()) {
                if (decoders.size() >= 4) return {};
                stream = decoders.emplace(id, Stream{request, std::make_unique<ReadyResidentDecoder>(gpu)}).first;
            }
            auto frame = stream->second.decoder->submit(request.op, request.width, request.height, data.data(), data.size());
            const bool high = web_video::p010(request.op);
            const bool direct = frame && gpu.samplePlanes && frame->luma && frame->chroma && !frame->buffer;
            const bool stored = frame && frame->buffer && !frame->luma && !frame->chroma;
            if ((!direct && !stored) || !frame->ready || !frame->value || frame->byteCount != expected || frame->p010 != high ||
                frame->width != request.width || frame->height != request.height ||
                frame->pitch != request.width * (high ? 2 : 1) || frame->chromaOffset != frame->pitch * request.height) {
                decoders.erase(stream);
                return {};
            }
            Token token;
            do arc4random_buf(token.data(), sizeof(token)); while (!token[0] || !token[1] || frames.contains(token));
            std::vector<uint8_t> reply(sizeof(token));
            std::memcpy(reply.data(), token.data(), sizeof(token));
            frames.emplace(token, std::move(frame));
            retained += expected;
            return reply;
        } catch (const std::exception &) {
            decoders.erase(id);
            return {};
        }
    }
};

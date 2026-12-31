// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "RecorderDevice.h"
#include <cstddef>
#include <cstdint>
#include <memory>

// Wait on the timeline before sampling either the two 2D views in
// SHADER_READ_ONLY_OPTIMAL or the storage buffer. complete() checks the
// decode status before presentation. The packed layout below also describes
// readback of directly sampled planes. Y starts at byte zero, pitch is in
// bytes. Buffer allocation rounds up to four bytes, byteCount does not.
// Keep this frame alive through GPU completion. It may outlive its stream,
// but all frames and decoders must be released before destroying the Gpu.
struct ReadyResidentFrame {
    VkSemaphore ready{};
    uint64_t value{};
    VkImageView luma{}, chroma{};
    VkBuffer buffer{};
    size_t byteCount{};
    uint32_t width{}, height{}, pitch{}, chromaOffset{};
    bool p010{};
    bool complete() const;
    bool readback(uint8_t *out, size_t capacity) const;

private:
    struct Storage;
    std::shared_ptr<Storage> keep;
    friend class ReadyResidentDecoder;
};

// One instance per stream. Serialize decoder submissions and destruction.
// Completion and frame release may run concurrently on a presentation thread. Refusal returns null
// without decoding on another device. A new stream starts with a key frame.
class ReadyResidentDecoder {
public:
    explicit ReadyResidentDecoder(Gpu &);
    ~ReadyResidentDecoder();
    ReadyResidentDecoder(const ReadyResidentDecoder &) = delete;
    ReadyResidentDecoder &operator=(const ReadyResidentDecoder &) = delete;
    std::shared_ptr<ReadyResidentFrame> submit(uint32_t op, uint32_t width, uint32_t height,
                                               const uint8_t *data, size_t size);

private:
    struct Stream;
    std::unique_ptr<Stream> state;
};

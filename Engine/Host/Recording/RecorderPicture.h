// SPDX-License-Identifier: GPL-3.0-only
// From the picture on the monitor to the planes that the encoder reads.
#pragma once
#include "RecorderEncoder.h"
#include <map>

class RecorderPictures {
public:
    // `copies`: the lent image is copied first, on the queue that only copies where there is
    // one, and goes back before the conversion starts. Otherwise the conversion reads the
    // lent image itself, until that turns out to take too long.
    RecorderPictures(Gpu &gpu, RecorderEncoder &encoder, bool copies);
    ~RecorderPictures();
    RecorderPictures(const RecorderPictures &) = delete;

    // Everything that can wait, before the picture is held.
    void ready();
    // `shown` into `slot`. Calls `release` as soon as the card has finished with the lent
    // image. False when that says that the picture was taken back: the slot is still free.
    bool take(const ReadyScanoutShown &shown, unsigned slot, const std::function<bool()> &release);
    void forget(); // every lent image: their owner is gone
    VkSemaphore written = VK_NULL_HANDLE; // reaches `value` when the last picture taken is complete
    uint64_t value = 0;
    uint64_t held = 0; // ns, how long the last one was in use

private:
    struct Lent { ReadyScanoutImage scanout{}; VkImageView view = VK_NULL_HANDLE; uint64_t used = 0; };
    static constexpr unsigned copies = 2;
    Gpu &gpu;
    RecorderEncoder &encoder;
    bool copying;
    unsigned late = 0; // pictures in a row that were taken back during the conversion
    const Lane &taps; // the queue that copies
    std::map<uint32_t, Lent> lent;
    Image copied[copies];
    uint64_t copiedUntil[copies]{};
    VkExtent2D copiedSize{};
    unsigned turn = 0;
    Buffer planes[RecorderEncoder::slots];
    VkCommandBuffer converting[RecorderEncoder::slots]{}, tapping[copies]{};
    VkDescriptorSet sets[RecorderEncoder::slots]{};
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkDescriptorPool setPool = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkSemaphore tapped = VK_NULL_HANDLE;
    uint64_t tapCount = 0;

    Lent *borrow(uint32_t image);
    void drop(Lent &one);
    void convert(VkCommandBuffer commands, unsigned slot, VkImageView from, uint32_t width, uint32_t height);
};

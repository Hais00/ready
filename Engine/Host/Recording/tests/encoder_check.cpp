// SPDX-License-Identifier: GPL-3.0-only
// One encoder of the recorder without a monitor: opens it, encodes a few pictures from
// buffers of a compute queue, and writes the parameter sets and pictures to FILE. When the
// encoder copies from a buffer, this program writes the samples, also to FILE.nv12.
//
//   encoder_check [NAME=VALUE…] LOADER CLIENT vulkan|va h264|hevc WIDTH HEIGHT PICTURES FILE
//
// The assignments are for the environment, which Ready's Linux loader does not hand on.
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char **argv)
{
    try {
        for (; argc > 1 && std::strchr(argv[1], '='); --argc, ++argv) putenv(argv[1]);
        if (argc != 9) fail("arguments");
        Gpu gpu(argv[1], argv[2]);
        RecorderRequest request;
        request.codec = !std::strcmp(argv[4], "hevc") ? READY_RECORDING_HEVC : READY_RECORDING_H264;
        request.width = uint32_t(std::atoi(argv[5]));
        request.height = uint32_t(std::atoi(argv[6]));
        request.refresh = 60;
        std::string why;
        auto encoder = (std::strcmp(argv[3], "va") ? openVulkanEncoder : openVaEncoder)(gpu, request, why);
        if (!encoder) { std::printf("ENCODER none=\"%s\"\n", why.c_str()); return 3; }
        const auto &p = encoder->planes;
        std::printf("ENCODER name=\"%s\" codec=%u size=%ux%u coded=%ux%u pitch=%u rows=%u bitrate=%u parameters=%zu\n", encoder->name.c_str(),
                    encoder->codec, p.width, p.height, p.codedWidth, p.codedHeight, p.pitch, p.rows, encoder->bitrate, encoder->parameters.size());
        std::vector<uint8_t> out = encoder->parameters;
        const auto place = p.place == Gpu::onCard ? Gpu::forWriting : p.place;
        Buffer pictures[RecorderEncoder::slots];
        for (auto &b : pictures) b = gpu.buffer(p.bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, place);
        encoder->attach(pictures);
        const VkSemaphore written = gpu.timeline();
        VkCommandBuffer commands[RecorderEncoder::slots];
        for (auto &c : commands) c = gpu.commands(gpu.compute);
        const int count = std::atoi(argv[7]);
        FILE *samples = std::fopen((std::string(argv[8]) + ".nv12").c_str(), "wb");
        if (!samples) fail("write the samples");
        for (int i = 0; i < count; ++i) {
            const unsigned slot = unsigned(i) % RecorderEncoder::slots;
            for (uint32_t y = 0; pictures[slot].map && y < p.codedHeight * 3 / 2; ++y) {
                uint8_t *const row = pictures[slot].map + size_t(p.pitch) * (y < p.codedHeight ? y : p.rows + y - p.codedHeight);
                for (uint32_t x = 0; x < p.codedWidth; ++x) row[x] = uint8_t(16 + (x * 5 + y * 3 + uint32_t(i) * 11 + (y < p.codedHeight ? 0 : x % 2 * 70)) % 200);
                if (y < p.height || (y >= p.codedHeight && y < p.codedHeight + p.height / 2)) std::fwrite(row, 1, p.width, samples);
            }
            gpu.begin(commands[slot]);
            encoder->prepare(commands[slot], slot);
            good(gpu.EndCommandBuffer(commands[slot]), "commands");
            gpu.submit(gpu.compute, commands[slot], written, uint64_t(i + 1));
            const size_t had = out.size();
            encoder->encode(slot, written, uint64_t(i + 1), i % 5 == 0, out);
            std::printf("ENCODER picture=%d key=%d bytes=%zu\n", i, i % 5 == 0, out.size() - had);
        }
        FILE *file = std::fopen(argv[8], "wb");
        if (!file || std::fwrite(out.data(), 1, out.size(), file) != out.size() || std::fclose(file)) fail("write the stream");
        std::fclose(samples);
        encoder.reset();
        for (auto &b : pictures) gpu.destroy(b);
        gpu.DestroySemaphore(gpu.device.device, written, nullptr);
        std::printf("ENCODER passed\n");
        return 0;
    } catch (const std::exception &error) {
        std::printf("ENCODER failed=\"%s\"\n", error.what());
        return 1;
    }
}

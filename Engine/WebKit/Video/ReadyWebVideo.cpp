// SPDX-License-Identifier: GPL-3.0-only
// One process joined as a client of the card already showing the library.
// No scanout is opened here. Only the host exchanges frames with this helper.
#include "WebVideoProtocol.h"
#include "ReadyRecordingStream.h"
#include "RecorderEncoder.h"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

void ready_web_close_decoder();
int ready_web_decode(uint32_t operation, const char *loader, const char *client, uint32_t width, uint32_t height,
                         const uint8_t *input, size_t length, uint8_t *output, size_t capacity);

namespace web_video {
namespace {
bool readExact(void *data, size_t count, bool allowEnd = false)
{
    size_t received = 0;
    while (received < count) {
        const ssize_t n = read(STDIN_FILENO, static_cast<uint8_t *>(data) + received, count - received);
        if (n < 0 && errno == EINTR) continue;
        if (!n && !received && allowEnd) return false;
        if (n <= 0) fail("short input");
        received += size_t(n);
    }
    return true;
}

bool sendExact(int fd, const void *data, size_t count)
{
    size_t sent = 0;
    while (sent < count) {
        const ssize_t n = write(fd, static_cast<const uint8_t *>(data) + sent, count - sent);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        sent += size_t(n);
    }
    return true;
}

class Encoder {
    Gpu gpu;
    std::unique_ptr<RecorderEncoder> encoder;
    Buffer pictures[RecorderEncoder::slots]{}, staging{};
    PFN_vkCmdCopyBuffer copy = nullptr;
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkSemaphore written = VK_NULL_HANDLE;
    uint64_t frame = 0;
    unsigned group = 0;

public:
    Encoder(const char *loader, const char *client, const Request &r) : gpu(loader, client)
    {
        const RecorderRequest request{READY_RECORDING_H264, r.width, r.height, r.bitrate};
        for (auto open : {openVulkanEncoder, openVaEncoder}) {
            std::string why;
            encoder = open(gpu, request, why);
            // The recorder can negotiate HEVC or a smaller picture. Web
            // codec sessions must keep the requested codec and dimensions.
            if (encoder && encoder->codec == READY_RECORDING_H264 && encoder->planes.width == r.width &&
                encoder->planes.height == r.height && !encoder->parameters.empty()) break;
            encoder.reset();
        }
        if (!encoder) fail("no matching H.264 encoder");
        const auto &p = encoder->planes;
        if (p.pitch < p.codedWidth || (p.pitch & 1) || p.codedWidth < p.width ||
            p.codedHeight < p.height || p.rows < p.codedHeight || p.bytes() > 2 * maxBytes)
            fail("unsupported picture layout");

        // Vulkan Video copies the mapped buffer into its input image.
        // VA-API imports card-local buffers as dma-bufs, so upload first.
        staging = gpu.buffer(p.bytes(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, Gpu::forWriting);
        if (p.place == Gpu::asFile) {
            copy = reinterpret_cast<PFN_vkCmdCopyBuffer>(gpu.GetDeviceProcAddr(gpu.device.device, "vkCmdCopyBuffer"));
            if (!copy) fail("missing upload command");
            for (auto &picture : pictures)
                picture = gpu.buffer(p.bytes(), VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                VK_BUFFER_USAGE_TRANSFER_SRC_BIT, p.place);
        } else {
            // encode() is synchronous. Only one host mapping is needed.
            for (auto &picture : pictures) picture = staging;
        }
        encoder->attach(pictures);
        written = gpu.timeline();
        commands = gpu.commands(gpu.compute);
    }

    ~Encoder()
    {
        gpu.DeviceWaitIdle(gpu.device.device);
        encoder.reset();
        if (copy) for (auto &picture : pictures) gpu.destroy(picture);
        gpu.destroy(staging);
        gpu.DestroySemaphore(gpu.device.device, written, nullptr);
    }

    void encode(const Request &r, const uint8_t *input, std::vector<uint8_t> &out)
    {
        const auto &p = encoder->planes;
        uploadNV12(r, input, staging.map, p.pitch, p.rows, p.codedHeight);
        const unsigned slot = unsigned(frame % RecorderEncoder::slots);
        gpu.begin(commands);
        if (copy) {
            const VkBufferCopy region{0, 0, p.bytes()};
            copy(commands, staging.buffer, pictures[slot].buffer, 1, &region);
            gpu.barrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
        }
        encoder->prepare(commands, slot);
        good(gpu.EndCommandBuffer(commands), "prepare NV12 upload");
        gpu.submit(gpu.compute, commands, written, ++frame);
        const bool key = !group || group >= 120 || (r.flags & keyFrame);
        if (key) { group = 0; out = encoder->parameters; }
        const size_t header = out.size();
        encoder->encode(slot, written, frame, key, out);
        if (out.size() <= header) fail("empty access unit");
        ++group;
    }
};

struct MappedOutput {
    uint8_t *base = nullptr;
    size_t size = 0;
    unsigned slot = 0;
    ~MappedOutput() { if (base) munmap(base, 2 * size); }

    uint8_t *next(const char *name, size_t bytes)
    {
        if (!base) {
            if (!bytes || bytes > maxOutputBytes || std::strlen(name) != 28 || std::strncmp(name, "/rdv", 4) ||
                std::strspn(name + 4, "0123456789abcdefABCDEF") != 24) fail("invalid output mapping");
            int fd = shm_open(name, O_RDWR);
            if (fd < 0) fail("open output mapping");
            struct stat st{};
            void *p = MAP_FAILED;
            if (!fstat(fd, &st) && st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_size >= off_t(2 * bytes) &&
                st.st_size < off_t(2 * bytes) + getpagesize())
                p = mmap(nullptr, 2 * bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            if (p == MAP_FAILED) fail("map decoder output");
            base = static_cast<uint8_t *>(p);
            size = bytes;
        }
        if (size != bytes) fail("decoder output resize");
        auto *p = base + slot * size;
        slot ^= 1;
        return p;
    }
};

int run(const char *loader, const char *client, int replies, const char *mapping)
{
    struct CloseDecoder { ~CloseDecoder() { ready_web_close_decoder(); } } closeDecoder;
    MappedOutput frames;
    Request stream{}, r{};
    std::unique_ptr<Encoder> encoder;
    std::vector<uint8_t> input, output;
    while (readExact(&r, sizeof(r), true)) {
        if (!r.valid() || (stream.op && !r.sameStream(stream))) fail("invalid frame or session change");
        stream = r;
        input.resize(r.size);
        readExact(input.data(), input.size());
        if (r.op == encodeH264) {
            if (mapping) fail("encoder cannot map output");
            output.clear();
            if (!encoder) encoder = std::make_unique<Encoder>(loader, client, r);
            encoder->encode(r, input.data(), output);
        } else {
            if (!mapping) output.resize(r.decodedBytes());
            auto *target = mapping ? frames.next(mapping, r.decodedBytes()) : output.data();
            if (ready_web_decode(r.op, loader, client, r.width, r.height, input.data(), input.size(), target, r.decodedBytes()))
                fail("video decode unavailable");
        }
        const auto bytes = mapping ? r.decodedBytes() : output.size();
        if (!bytes || bytes > (r.op == encodeH264 ? maxBytes : maxOutputBytes)) fail("bad output size");
        const auto size = uint32_t(bytes);
        if (!sendExact(replies, &size, sizeof(size)) || (!mapping && !sendExact(replies, output.data(), output.size()))) return 1;
    }
    return 0;
}
}
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) return 2;
    std::signal(SIGPIPE, SIG_IGN);
    // Driver diagnostics must not be interpreted as binary replies.
    const int replies = dup(STDOUT_FILENO);
    if (replies < 0 || dup2(STDERR_FILENO, STDOUT_FILENO) < 0) return 1;
    try {
        return web_video::run(argv[1], argv[2], replies, argc == 4 ? argv[3] : nullptr);
    } catch (const std::exception &error) {
        const uint32_t failure = 0;
        web_video::sendExact(replies, &failure, sizeof(failure));
        std::fprintf(stderr, "READY_WEB_VIDEO %s\n", error.what());
        return 1;
    }
}

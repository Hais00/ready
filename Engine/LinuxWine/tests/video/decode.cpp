// SPDX-License-Identifier: GPL-3.0-only
// Plays an IVF file through the broker's video service (arm64/Video.cpp) as the
// browser's VA-API library does, and checks every picture that comes out.
//
//   decode DRIVER FILE.ivf drawn|PICTURES.nv12 convert|keep [allow]
//   decode pair FILE.ivf PICTURES.nv12 PAIRS
//
// drawn: the picture that card_icd.cpp draws from each frame. PICTURES: the
// shown pictures, from a software decoder. convert: they were BT.709 and must
// come out as the same colours in BT.601. allow: pixels may differ by that much.
// pair writes the file with which card_icd.cpp answers with those pictures.
#include "../../arm64/Video.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <string>

using namespace ready_video;
namespace {
std::vector<uint8_t> load(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
uint32_t le(const uint8_t *at, unsigned bytes) { uint32_t value = 0; for (unsigned i = 0; i < bytes; ++i) value |= uint32_t(at[i]) << 8 * i; return value; }

uint64_t digest(Bytes data)
{
    while (!data.empty() && !data.back()) data = data.first(data.size() - 1);
    uint64_t hash = 0xcbf29ce484222325;
    for (const auto byte : data) hash = (hash ^ byte) * 0x100000001b3;
    return hash;
}
// As in card_icd.cpp.
std::vector<uint8_t> drawn(uint64_t hash, uint32_t width, uint32_t height)
{
    std::vector<uint8_t> pixels(size_t(width) * height * 3 / 2);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) pixels[y * width + x] = uint8_t(16 + (hash + x / 8 * 13 + y / 8 * 29) % 219);
    for (uint32_t y = 0; y < height / 2; ++y)
        for (uint32_t x = 0; x < width; ++x) pixels[(height + y) * width + x] = uint8_t(16 + ((hash >> (x & 1 ? 24 : 40)) + x / 8 * 7 + y / 4 * 11) % 224);
    return pixels;
}

struct Color { double y, b, r; };
// Through RGB, one pixel at a time, from the definitions of the two standards.
Color rec601(Color in)
{
    const double y = (in.y - 16) / 219, b = (in.b - 128) / 224, r = (in.r - 128) / 224;
    const double red = y + 1.5748 * r, blue = y + 1.8556 * b, green = (y - .2126 * red - .0722 * blue) / .7152;
    const double luma = .299 * red + .587 * green + .114 * blue;
    return {16 + 219 * luma, 128 + 224 * (blue - luma) / 1.772, 128 + 224 * (red - luma) / 1.402};
}
std::vector<uint8_t> converted(const std::vector<uint8_t> &in, uint32_t width, uint32_t height)
{
    auto out = in;
    const auto *chroma = in.data() + size_t(width) * height;
    const uint32_t columns = width / 2, rows = height / 2;
    const auto at = [&](uint32_t x, uint32_t y, unsigned c) { return double(chroma[std::min(y, rows - 1) * width + std::min(x, columns - 1) * 2 + c]); };
    const auto between = [&](uint32_t x, uint32_t y, unsigned c) { // even positions have a sample of their own
        const auto row = [&](uint32_t line) { return x & 1 ? (at(x / 2, line, c) + at(x / 2 + 1, line, c)) / 2 : at(x / 2, line, c); };
        return y & 1 ? (row(y / 2) + row(y / 2 + 1)) / 2 : row(y / 2);
    };
    const auto byte = [](double value) { return uint8_t(std::lround(std::clamp(value, 0., 255.))); };
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) out[y * width + x] = byte(rec601({double(in[y * width + x]), between(x, y, 0), between(x, y, 1)}).y);
    for (uint32_t y = 0; y < rows; ++y)
        for (uint32_t x = 0; x < columns; ++x) {
            const auto color = rec601({128, at(x, y, 0), at(x, y, 1)});
            out[size_t(width) * height + y * width + x * 2] = byte(color.b);
            out[size_t(width) * height + y * width + x * 2 + 1] = byte(color.r);
        }
    return out;
}

struct Piece { Bytes data; size_t tile; int repeat; }; // of a picture that the stream keeps, or -1
std::vector<Piece> nine(Bytes packet)
{
    std::vector<Bytes> frames{packet};
    const uint8_t last = packet.back();
    if ((last & 0xe0) == 0xc0) {
        const unsigned count = (last & 7) + 1, bytes = (last >> 3 & 3) + 1;
        const size_t index = 2 + count * bytes;
        if (packet.size() > index && packet[packet.size() - index] == last) {
            frames.clear();
            const auto *sizes = packet.data() + packet.size() - index + 1;
            for (size_t i = 0, from = 0; i < count; ++i) {
                const auto size = le(sizes + i * bytes, bytes);
                if (size) frames.push_back(packet.subspan(from, size));
                from += size;
            }
        }
    }
    std::vector<Piece> pieces;
    for (const auto frame : frames) pieces.push_back({frame, 0, frame[0] >> 3 & 1 ? frame[0] & 7 : -1}); // profiles 0 to 2
    return pieces;
}
std::vector<Piece> one(Bytes unit)
{
    std::vector<Piece> pieces;
    for (size_t at = 0; at < unit.size();) {
        const unsigned type = unit[at] >> 3 & 15;
        size_t body = at + 1 + (unit[at] >> 2 & 1), size = 0;
        for (unsigned i = 0;; ++i) { size |= size_t(unit[body] & 127) << 7 * i; if (!(unit[body++] & 128)) break; }
        if (type == 3 && unit[body] & 128) pieces.push_back({unit, 0, unit[body] >> 4 & 7});
        if (type == 6 || (type == 3 && !(unit[body] & 128))) pieces.push_back({unit, 0, -1});
        if (type == 6 || type == 4) pieces.back().tile = body + size - 1;
        at = body + size;
    }
    return pieces;
}
void fail(const char *what) { std::printf("FAIL %s\n", what); std::exit(1); }
#define NEED(...) do { if (!(__VA_ARGS__)) fail(#__VA_ARGS__); } while (0)
}

namespace {
template<typename Each> // packet by packet, frame by frame
void walk(const std::vector<uint8_t> &file, bool av1, Each each)
{
    for (size_t offset = 32; offset + 12 <= file.size();) {
        const auto size = le(file.data() + offset, 4);
        const Bytes packet(file.data() + offset + 12, size);
        offset += 12 + size;
        for (const auto &piece : av1 ? one(packet) : nine(packet)) if (!each(piece)) return;
    }
}
bool isAV1(const std::vector<uint8_t> &file) { NEED(file.size() > 32); return !std::memcmp(file.data() + 8, "AV01", 4); }

// The hash of each frame that is shown and its picture, one after the other.
int pair(const std::vector<uint8_t> &file, const std::vector<uint8_t> &pictures, const char *path)
{
    const bool av1 = isAV1(file);
    const uint32_t size[]{le(file.data() + 12, 2) + 1 & ~1u, le(file.data() + 14, 2) + 1 & ~1u};
    const auto bytes = size_t(size[0]) * size[1] * 3 / 2;
    std::ofstream out(path, std::ios::binary);
    VP9Stream nines;
    AV1Stream ones;
    std::array<uint64_t, 8> kept{};
    size_t at = 0;
    const auto add = [&](uint64_t hash) {
        NEED(at + bytes <= pictures.size());
        out.write(reinterpret_cast<const char *>(&hash), 8).write(reinterpret_cast<const char *>(size), 8)
           .write(reinterpret_cast<const char *>(pictures.data() + at), std::streamsize(bytes));
        at += bytes;
    };
    walk(file, av1, [&](const Piece &piece) {
        if (piece.repeat >= 0) return add(kept[size_t(piece.repeat)]), true;
        VP9Frame a;
        AV1Frame b;
        NEED(av1 ? ones.parse(piece.data, piece.tile, b) : nines.parse(piece.data, a));
        const Frame &frame = av1 ? static_cast<const Frame &>(b) : a;
        const auto hash = digest(frame.data);
        if (frame.shown) add(hash);
        for (unsigned i = 0; i < 8; ++i) if (frame.refresh >> i & 1) kept[i] = hash;
        return true;
    });
    std::printf("PAIRED %zu of %zu\n", at / bytes, pictures.size() / bytes);
    return at == pictures.size() ? 0 : 1;
}
}

int main(int argc, char **argv)
{
    NEED(argc >= 5);
    if (!std::strcmp(argv[1], "pair")) return pair(load(argv[2]), load(argv[3]), argv[4]);
    const auto file = load(argv[2]);
    const bool av1 = isAV1(file), draw = !std::strcmp(argv[3], "drawn"), convert = !std::strcmp(argv[4], "convert");
    const int allow = argc > 5 ? atoi(argv[5]) : 0;
    const uint32_t across = le(file.data() + 12, 2), down = le(file.data() + 14, 2);
    const uint32_t width = across + 1 & ~1u, height = down + 1 & ~1u; // even dimensions for NV12
    const auto pictures = draw ? std::vector<uint8_t>() : load(argv[3]);

    void *driver = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    NEED(driver);
    const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(driver, "vk_icdGetInstanceProcAddr"));
    if (const auto negotiate = reinterpret_cast<VkResult (*)(uint32_t *)>(dlsym(driver, "vk_icdNegotiateLoaderICDInterfaceVersion"))) {
        uint32_t version = 5;
        negotiate(&version);
    }
#define GET(name) reinterpret_cast<PFN_vk##name>(get(instance, "vk" #name))
    VkInstance instance{};
    VkApplicationInfo application{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo start{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    start.pApplicationInfo = &application;
    NEED(!GET(CreateInstance)(&start, nullptr, &instance));
    VkPhysicalDevice physical;
    uint32_t count = 1;
    NEED(GET(EnumeratePhysicalDevices)(instance, &count, &physical) >= 0 && count);

    ReadyLinuxTransfer gpu{};
    std::mutex queue;
    ReadyLinuxFeatures features;
    auto device = std::make_unique<Device>();
    device->instance = instance, device->get = get, device->physical = physical, device->gpu = &gpu, device->queue = &queue;
    const bool video = device->find(features);
    const float priority = 1;
    VkDeviceQueueCreateInfo queues[2]{{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}, {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO}};
    queues[0].queueCount = queues[1].queueCount = 1;
    queues[0].pQueuePriorities = queues[1].pQueuePriorities = &priority;
    queues[1].queueFamilyIndex = device->family;
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.queueCreateInfoCount = video ? 2 : 1;
    info.pQueueCreateInfos = queues;
    info.enabledExtensionCount = uint32_t(device->extensions.size());
    info.ppEnabledExtensionNames = device->extensions.data();
    NEED(!features.prepare(physical, GET(EnumerateDeviceExtensionProperties), GET(GetPhysicalDeviceFeatures2), info));
    NEED(!GET(CreateDevice)(physical, &info, nullptr, &gpu.device));
    gpu.resolve = GET(GetDeviceProcAddr);
    GET(GetPhysicalDeviceMemoryProperties)(physical, &gpu.memory);
#define DEVICE(name) reinterpret_cast<PFN_vk##name>(gpu.resolve(gpu.device, "vk" #name))
    DEVICE(GetDeviceQueue)(gpu.device, 0, 0, &gpu.queue);
    if (video) DEVICE(GetDeviceQueue)(gpu.device, device->family, 0, &device->video);

    unsigned shown = 0, bad = 0, decoded = 0;
    int worst = 0;
    {
        Service service(std::move(device));
        const ReadyLinuxMemory memory{[](uint64_t from, void *to, size_t size) { std::memcpy(to, reinterpret_cast<const void *>(from), size); return 0; },
                                      nullptr, nullptr};
        const auto call = [&](uint32_t operation, std::initializer_list<uint64_t> args, ReadyLinuxMessage &message) {
            message = {sizeof message, READY_LINUX_VULKAN, -1, operation};
            std::copy(args.begin(), args.end(), message.args);
            service.collect();
            return service.dispatch(1, message, memory);
        };
        ReadyLinuxMessage message;
        NEED(!call(READY_VIDEO_PROFILES, {}, message));
        bool offered = false;
        for (uint64_t i = 0; i < message.args[0]; ++i) {
            const auto offer = message.args[1 + i];
            std::printf("OFFER %llu %llux%llu\n", offer & 0xffff, offer >> 16 & 0xffff, offer >> 32 & 0xffff);
            offered |= (offer & 0xffff) == (av1 ? READY_VIDEO_AV1 : READY_VIDEO_VP9);
        }
        if (!offered) { std::puts("NOT OFFERED"); return 3; }
        NEED(!call(READY_VIDEO_OPEN, {av1 ? uint64_t(READY_VIDEO_AV1) : READY_VIDEO_VP9}, message));
        const auto stream = message.args[0];
        // A picture stays until its slot is free.
        struct Made { uint64_t id; ReadyLinuxVulkan::Import import; uint64_t pitch, chroma, start; uint8_t *map; };
        std::vector<Made> made;
        for (unsigned i = 0; i < 12; ++i) {
            NEED(!call(READY_VIDEO_ALLOCATE, {width, height}, message));
            Made one{message.args[0], service.find(message.args[0]), message.args[2], message.args[3], message.args[4], nullptr};
            NEED(one.import.memory && !DEVICE(MapMemory)(gpu.device, one.import.memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&one.map)));
            std::memset(one.map, 7, one.import.bytes);
            made.push_back(one);
        }
        VP9Stream nines;
        AV1Stream ones;
        std::array<uint64_t, 8> kept{};
        std::array<int, 8> places; // which of `made` the stream keeps
        places.fill(-1);
        unsigned next = 0;
        size_t at = 0; // in PICTURES
        const auto compare = [&](const Made &picture, const std::vector<uint8_t> &wanted, uint32_t w, uint32_t h) {
            const auto stride = w + 1 & ~1u, lines = h + 1 & ~1u;
            const auto want = convert ? converted(wanted, stride, lines) : wanted;
            {
                std::lock_guard guard(queue);
                DEVICE(QueueWaitIdle)(gpu.queue);
            }
            // At the edge of a frame smaller than its picture the filter
            // of the chroma reads what lies beyond, as a sampler does.
            if (w + 1 < width) w -= 2;
            if (h + 1 < height) h -= 2;
            int most = 0;
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) most = std::max(most, std::abs(picture.map[y * picture.pitch + x] - want[y * stride + x]));
            for (uint32_t y = 0; y < (h + 1) / 2; ++y)
                for (uint32_t x = 0; x < (w + 1) / 2 * 2; ++x)
                    most = std::max(most, std::abs(picture.map[picture.start + y * picture.chroma + x] - want[size_t(stride) * lines + y * stride + x]));
            worst = std::max(worst, most);
            if (most > allow && ++bad < 4) std::printf("picture %u differs by %d\n", decoded, most);
        };
        const auto given = [&](const Made &picture) {
            const auto bytes = size_t(width) * height * 3 / 2;
            NEED(at + bytes <= pictures.size());
            compare(picture, {pictures.begin() + at, pictures.begin() + at + bytes}, across, down);
            at += bytes;
        };
        walk(file, av1, [&](const Piece &piece) {
            if (piece.repeat >= 0) { // show a retained picture
                ++shown;
                if (!draw) given(made[size_t(places[size_t(piece.repeat)])]);
                return true;
            }
            VP9Frame a;
            AV1Frame b;
            NEED(av1 ? ones.parse(piece.data, piece.tile, b) : nines.parse(piece.data, a));
            const Frame &frame = av1 ? static_cast<const Frame &>(b) : a;
            do next = (next + 1) % made.size(); while (std::find(places.begin(), places.end(), int(next)) != places.end());
            const auto result = call(READY_VIDEO_DECODE, {stream, made[next].id, reinterpret_cast<uintptr_t>(piece.data.data()), piece.data.size(), piece.tile}, message);
            if (result) { std::printf("ERROR %d at %u\n", result, decoded); return false; }
            const auto hash = digest(frame.data);
            if (draw) {
                std::printf("WANTED %llx", (unsigned long long)hash);
                const auto names = av1 ? std::span<const uint8_t>(b.references) : std::span<const uint8_t>(a.references);
                for (const auto name : names) std::printf(" %llx", frame.intra ? 0ull : (unsigned long long)kept[name]);
                std::printf("\n");
                compare(made[next], drawn(hash, frame.width + 1 & ~1u, frame.height + 1 & ~1u), frame.width, frame.height);
            } else if (frame.shown) {
                NEED(frame.width == across && frame.height == down);
                given(made[next]);
            }
            for (unsigned i = 0; i < 8; ++i) if (frame.refresh >> i & 1) kept[i] = hash, places[i] = int(next);
            shown += frame.shown;
            ++decoded;
            return true;
        });
        for (const auto &one : made) DEVICE(UnmapMemory)(gpu.device, one.import.memory);
        NEED(!call(READY_VIDEO_CLOSE, {stream}, message));
        for (const auto &one : made) NEED(!call(READY_VIDEO_FREE, {one.id}, message));
    }
    DEVICE(DestroyDevice)(gpu.device, nullptr);
    std::printf("RESULT decoded=%u shown=%u different=%u worst=%d\n", decoded, shown, bad, worst);
    return bad ? 1 : 0;
}

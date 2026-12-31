// SPDX-License-Identifier: GPL-3.0-only
// One driver instance, device, queue and v2 decoder per exec. A single
// validated image is handed off via the shared Linux DRM test after the
// rendering interval. No surface owner or compositor is involved.
#include "shared_checks.h"
#include "local_software_icd.hpp"
#include "../bridge/ReadyLocalVulkan.h"
#include "../vulkan/ReadyLinuxVulkan.hpp"
#include "../vulkan/ReadyVkCommands.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#ifdef READY_LOCAL_ELF_ICD
extern "C" {
#include "DriverClient.h"
void linux_elf_vulkan_icd_release(void);
#ifdef READY_LKL_CONTROL_LAB
int rk_elf_stage(unsigned wait, unsigned announce);
#endif
}
#endif

extern "C" int ready_triangle(unsigned role, unsigned frames, unsigned draws);

#ifdef READY_LIBRARY_WINE_TEST
int ready_test_library_pages();
#endif

namespace {
constexpr unsigned sample = 120, side = 64;
using Image = std::array<uint32_t, side * side>;
static_assert(sizeof(Image) == RK_IMAGE);

// A second, area-based check in the reader, independent of the test
// program's row mask. Check every pixel, including outside the triangle.
bool verify(const Image &image, unsigned color)
{
    const int dx = (sample - 1 + color * 7) % 13 - 6;
    int x[3] = {16 + 2*dx, 112 + 2*dx, 64 + 2*dx};
    int y[3] = {16, 16, 112};
    for (unsigned j = 0; j < side * side; ++j) {
        const int px = 2 * (j % side) + 1, py = 2 * (j / side) + 1;
        bool inside = true;
        for (int i = 0; i < 3; ++i) {
            int k = (i + 1) % 3;
            inside &= (x[k] - x[i]) * (py - y[i]) > (y[k] - y[i]) * (px - x[i]);
        }
        const uint32_t paint = 0xff00ff00u | (color ? 0x00ff0000u : 0);
        if (image[j] != (inside ? paint : 0xff000000u)) return false;
    }
    return true;
}

struct App {
    RKClient client{};
    LocalSoftwareICD icd;
    std::unique_ptr<ReadyLinuxVulkan> decoder;
    std::once_flag initialized;
    int error = -1;
    unsigned color = 0, frames = 0, draws = 0;
    bool exchanged = false, verified = false;
    std::atomic<uint64_t> queueCalls{};
    uint64_t start = 0, end = 0, tailStart = 0, serial = 0, duringFrames = 0;
    unsigned beforeExit = 0, tailDone = 0;
    const char *path = nullptr;

    int open()
    {
        int status = icd.open(path);
        if (status) return status;
        status = icd.testCopy(0x52445931u + color);
        if (status) return status;
        auto &gpu = icd.gpu;
        ReadyLinuxTransfer local{gpu.device, gpu.resolve, gpu.queue, gpu.family, gpu.memory};
        decoder = std::make_unique<ReadyLinuxVulkan>(icd.instance, icd.get, icd.physical, local,
            [this](ReadyLinuxVulkan::QueueWork work) {
                queueCalls.fetch_add(1, std::memory_order_relaxed);
                return work();
            });
        return 0;
    }

    int pass(const ReadyLinuxMessage &m, const ReadyLinuxMemory &memory)
    {
        const auto *a = m.args;
        if (!decoder || !start || exchanged || m.value || !a[0] || a[0] > UINT64_MAX - sizeof(Image) ||
            a[1] != side || a[2] != side || a[3] != side * 4 || a[4] != sample)
            return VK_ERROR_VALIDATION_FAILED_EXT;
        for (unsigned i = 5; i < 32; ++i) if (a[i]) return VK_ERROR_VALIDATION_FAILED_EXT;
        end = rk_now();
        const auto state = decoder->statistics();
#ifdef READY_LKL_CONTROL_LAB
        /* No image crosses processes here. Both checks are local. */
        Image own{};
        duringFrames = client.sequence - serial;
        if (state.submits != sample || state.draws != sample * draws || state.failures ||
            memory.read(a[0], own.data(), sizeof(own)) || !verify(own, color)) return VK_ERROR_DEVICE_LOST;
        exchanged = verified = true;
        serial = client.sequence;
        std::printf("CLIENT_FRAMES role=%u phase=%u frames=%u pixels=%u began=%llu ended=%llu requests=%llu\n",
                    client.join.hello.role, client.join.hello.role == 2 ? 2 : 0, sample, sample * side * side,
                    start, end, duringFrames);
        return VK_SUCCESS;
#endif
        if (state.submits != sample || state.draws != sample * draws || state.failures ||
            client.sequence != serial || cmd(&client, RK_TEST_READY, 0)) return VK_ERROR_DEVICE_LOST;
        Image image{};
        if (memory.read(a[0], image.data(), sizeof(image)) || !verify(image, color))
            return VK_ERROR_MEMORY_MAP_FAILED;
        if (rk_exchange_image(&client, image.data())) return VK_ERROR_DEVICE_LOST;
        if (client.join.hello.role != RK_PRODUCER) {
            std::memcpy(image.data(), client.stage, sizeof(image));
            verified = verify(image, client.join.hello.role == RK_READER ? 0 : color);
            if (!verified) return VK_ERROR_DEVICE_LOST;
        }
        if (client.join.hello.role == RK_READER) {
            beforeExit = state.submits;
            tailStart = rk_now();
        }
        exchanged = true;
        serial = client.sequence;
        return VK_SUCCESS;
    }

    static int32_t dispatch(void *opaque, ReadyLinuxMessage *m, const ReadyLinuxMemory *memory)
    {
        if (!opaque || !m || !memory || !memory->read || !memory->write || !memory->string ||
            m->size != sizeof(*m) || m->reserved) return VK_ERROR_VALIDATION_FAILED_EXT;
        auto &self = *static_cast<App *>(opaque);
        if (getpid() != self.client.pid) return VK_ERROR_DEVICE_LOST;
        if (m->operation == READY_LOCAL_FRAME) return self.pass(*m, *memory);
        if (m->operation != READY_LINUX_VULKAN) return VK_ERROR_EXTENSION_NOT_PRESENT;
        // Initialize after Wine helper forks. No VkDevice is inherited by
        // another participant. This fixture has a single recording thread.
        std::call_once(self.initialized, [&] { self.error = self.open(); });
        if (self.error) return VK_ERROR_DEVICE_LOST;
        if (!self.start && m->value == RVK_BeginCommandBuffer) {
#ifdef READY_LKL_CONTROL_LAB
            const unsigned role = self.client.join.hello.role;
            if (role ? rk_elf_stage(0, role == 2 ? 3 : 1) : rk_elf_stage(1, 0)) return VK_ERROR_DEVICE_LOST;
#else
            if (cmd(&self.client, RK_TEST_START, 0)) return VK_ERROR_DEVICE_LOST;
#endif
            self.serial = self.client.sequence;
            self.start = rk_now();
        }
#ifdef READY_LOCAL_WINE_ARM
        const unsigned op = m->value;
        const auto result = self.decoder->dispatch(*m, *memory);
        if (result != VK_SUCCESS) return result;
#ifdef READY_LKL_CONTROL_LAB
        /* Role 1 goes on after the other process left, then beside its
         * successor. The wait is between two frames, never inside one. */
        const unsigned done = self.decoder->statistics().submits;
        if (op == RVK_UnmapMemory && self.client.join.hello.role == 1 && done && done % sample == 0 && done != self.tailDone) {
            const unsigned phase = done / sample;
            if (phase > 1) std::printf("CLIENT_FRAMES role=1 phase=%u frames=%u pixels=%u began=%llu ended=%llu requests=%llu\n",
                                       phase - 1, sample, sample * side * side, self.tailStart, rk_now(),
                                       self.client.sequence - self.serial);
            self.tailDone = done;
            if (phase < 3 && rk_elf_stage(phase + 1, 0)) return VK_ERROR_DEVICE_LOST;
            self.serial = self.client.sequence;
            self.tailStart = rk_now();
        }
#endif
        /* Wine's ARM64 Vulkan loader uses only standard entry points.
         * The fixture's first 120 completed readbacks define the same
         * transfer as the diagnostic Win64 Linux thunk. */
        if (op == RVK_MapMemory && !self.exchanged && self.decoder->statistics().submits == sample &&
            m->args[3] == sizeof(Image)) {
            ReadyLinuxMessage report{};
            report.args[0] = m->args[5];
            report.args[1] = report.args[2] = side;
            report.args[3] = side * 4;
            report.args[4] = sample;
            return self.pass(report, *memory);
        }
        if (op == RVK_DestroyInstance && self.exchanged &&
            self.decoder->statistics().submits == self.frames) {
            int rc = self.finish(true, true);
#ifdef READY_LIBRARY_WINE_TEST
            // After rendering and before closing the admitted replacement,
            // check mixed page sizes on the actual provisioning profile.
            if (!rc && self.client.join.hello.role == RK_REPLACEMENT) {
                rc = ready_test_library_pages();
                if (rc) std::fprintf(stderr, "RK_LIBRARY_PAGE_ERROR status=%d\n", rc);
            }
#endif
            rk_leave(&self.client);
            return rc ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
        }
        return result;
#else
        return self.decoder->dispatch(*m, *memory);
#endif
    }

    int finish(bool success, bool wine)
    {
#ifdef READY_LKL_CONTROL_LAB
        serial = client.sequence;
#endif
        if (!success || !decoder || error || !exchanged || end <= start || client.sequence != serial) {
            fprintf(stderr, "RK_VK_ERROR init=%d transferred=%d\n", error, exchanged);
            return 1;
        }
        auto s = decoder->statistics();
#ifdef READY_LKL_CONTROL_LAB
        unsigned after = 0;
#else
        unsigned after = tailStart ? s.submits - beforeExit : 0;
        RK_TRUE(after == (client.join.hello.role == RK_READER ? sample : 0));
#endif
        RK_TRUE(s.draws == frames * draws && s.submits == frames && !s.outstanding && !s.failures);
        decoder.reset();
        icd.close();
        RK_TRUE(!icd.gpu.device && !icd.instance);
#ifdef READY_LOCAL_ELF_ICD
        linux_elf_vulkan_icd_release();
        RK_OK(rk_elf_end());
#endif
        RK_OK(cmd(&client, RK_BYE, 0));
        printf("RK_VULKAN role=%u wine=%d api=%u type=%u host_memory=%u opaque_fd=%u semaphore_fd=%d "
               "fill_copy_bytes=16384 frames=%u draws=%u submits=%u queue_calls=%llu "
               "validated_pixels=%u first_120_ns=%llu after_exit=%u transferred=%u residual=%u failures=%u\n",
               client.join.hello.role, wine, icd.props.apiVersion, icd.props.deviceType, icd.externalFeatures,
               icd.externalFD, icd.semaphoreFD, frames, s.draws, s.submits, queueCalls.load(),
               frames * side * side, end - start, after, verified ? RK_IMAGE : 0, s.outstanding, s.failures);
        return 0;
    }
};

#ifndef READY_LOCAL_WINE_ARM
static RKClient *binding;
static void detached_helper()
{
    if (!binding) return;
    if (binding->socket >= 0) close(binding->socket);
    if (binding->stage) munmap(binding->stage, RK_STAGE);
    binding->socket = -1;
    binding->stage = nullptr;
    binding->closed = true;
}

int linux_wine(App &host, const ReadyLocalEndpoint &ep, const char *module)
{
    auto *handle = dlopen(module, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!handle) return 80;
    auto run = reinterpret_cast<ReadyLocalGuestRun>(dlsym(handle, "ready_local_guest_v1"));
    if (!run) return 81;
    const char *base = getenv("READY_LAB_HOME"), *runtime = getenv("READY_LAB_WINE"),
               *fixtures = getenv("READY_LAB_TEST"), *vk = getenv("READY_LAB_VK");
    if (!base || !runtime || !fixtures || !vk) return 82;
    std::string home = std::string(base) + "/" + std::to_string(host.client.join.hello.role);
    std::string mounts = "/home=" + home + ";/opt/wine=" + runtime + ":ro;/test=" + fixtures +
                         ":ro;/opt/ready-vulkan=" + vk + ":ro";
    setenv("FEXDARWIN_BIND", mounts.c_str(), 1);
    setenv("FEXDARWIN_SUPERVISOR_PID", std::to_string(getppid()).c_str(), 1);
    setenv("HOME", home.c_str(), 1);
    setenv("TMPDIR", (home + "/").c_str(), 1);
    binding = &host.client;
    if (pthread_atfork(nullptr, nullptr, detached_helper)) return 83;
    std::vector<std::string> storage{"ready-local", "--env", "HOME=/home", "--env", "WINEPREFIX=/home/prefix",
        "--env", "WINE_HOST_PAGE_SIZE=16384", "--env", "WINEDEBUG=-all,err+vulkan",
        "--env", "LD_LIBRARY_PATH=/opt/ready-vulkan", "--env", "WINEDLLOVERRIDES=mscoree,mshtml=d;winemenubuilder.exe=d",
        "/opt/wine/bin/wine", "Z:\\test\\local-triangle.exe", std::to_string(host.color),
        std::to_string(host.frames), std::to_string(host.draws)};
    std::vector<char *> args;
    for (auto &s : storage) args.push_back(s.data());
    args.push_back(nullptr);
    int status = run(int(storage.size()), args.data(), &ep);
    binding = nullptr;
    return status;
}
#endif
} // namespace

#ifdef READY_LOCAL_WINE_ARM
/* Only the private lab Wine directory contains this loader. Its only
 * client is the authenticated, signed Wine host spawned for this test. */
__attribute__((constructor)) static void arm_client()
{
    const char *path = getenv("READY_LAB_CPU_DRIVER");
    const char *expected = getenv("READY_LAB_PARENT");
    if (!path || !expected || strtol(expected, nullptr, 10) != getppid()) return;
    static App app;
    app.path = path;
    int rc = rk_join(&app.client);
#ifndef READY_LKL_CONTROL_LAB
    if (!rc) rc = rk_checks(&app.client);
#endif
    if (rc) { fprintf(stderr, "RK_ARM_ADMIT result=%d\n", rc); return; }
#ifdef READY_LOCAL_ELF_ICD
    rk_elf_start(&app.client);
#endif
    app.color = app.client.join.hello.role == RK_READER;
    app.frames = app.color ? 2 * sample : sample;
#ifdef READY_LKL_CONTROL_LAB
    app.color = app.client.join.hello.role != 0;
    app.frames = app.client.join.hello.role == 1 ? 3 * sample : sample;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    app.draws = 1;
    static ReadyLocalEndpoint ep{READY_LOCAL_ABI, sizeof(ep), &app, App::dispatch};
    rc = ready_local_darwin_bind_v1(&ep);
    fprintf(stderr, "RK_ARM_ADMIT result=%d page=%d role=%u\n", rc, getpagesize(), app.client.join.hello.role);
}
#else
int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) return 64;
    App app;
    app.path = argv[1];
    char *end = nullptr;
    const auto draws = strtoul(argv[2], &end, 10);
    if (!draws || draws > 4096 || *end) return 65;
    app.draws = (unsigned)draws;
    RK_OK(rk_join(&app.client));
    RK_OK(rk_checks(&app.client));
#ifdef READY_LOCAL_ELF_ICD
    rk_elf_start(&app.client);
#endif
    app.color = app.client.join.hello.role == RK_READER;
    app.frames = app.color ? 2 * sample : sample;
    ReadyLocalEndpoint ep{READY_LOCAL_ABI, sizeof(ep), &app, App::dispatch};
    int result;
    if (argc == 4) result = linux_wine(app, ep, argv[3]);
    else {
        RK_OK(ready_local_darwin_bind_v1(&ep));
        result = ready_triangle(app.color, app.frames, app.draws);
    }
    if (result != 39) fprintf(stderr, "RK_GUEST_FAILURE status=%d\n", result);
    int status = app.finish(result == 39, argc == 4);
    rk_leave(&app.client);
    return status;
}
#endif

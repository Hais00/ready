// SPDX-License-Identifier: GPL-3.0-only
// One-shot isolated client, based on ReadyLinuxGuest.inc. This is not
// installed as the signed v2 resident runtime. All launchers use exec.
#include "ReadyLocalVulkan.h"
#include "ReadyResidentThunk.h"
#include "ReadyLocalFrameThunk.h"
#include <FEXCore/Core/Thunks.h>
#include <FEXCore/IR/IR.h>
#include <atomic>
#include <cstring>
#include <signal.h>
#include <unistd.h>

static int run_guest(int argc, char **argv);
static std::atomic<pid_t> localOwner{0};
static std::atomic<int> guestStatus{-1};
static ReadyLocalEndpoint localEndpoint{};

extern "C" bool ready_guest_complete(int code)
{
    if (getpid() != localOwner.load()) return false;
    guestStatus.store(code);
    guestStatus.notify_one();
    return true;
}

class ReadyLocalThunks final : public FEXCore::ThunkHandler {
    static void enter(void *address, uint32_t permitted)
    {
        static_assert(sizeof(ReadyLinuxMessage) == 288);
        const uint64_t guest = reinterpret_cast<uintptr_t>(address);
        ReadyLinuxMessage input{};
        if (!guest || guest > UINT64_MAX - sizeof(input) || lkd_user_read(guest, &input, sizeof(input))) return;
        ReadyLinuxMessage output{};
        output.size = sizeof(output);
        output.operation = input.operation;
        output.value = input.value;
        output.status = -EINVAL;
        if (input.size == sizeof(input) && input.operation == permitted && !input.reserved) {
            output.status = -4; // VK_ERROR_DEVICE_LOST in an unadmitted fork
            if (getpid() == localOwner.load()) {
                constexpr ReadyLinuxMemory memory{lkd_user_read, lkd_user_write, lkd_user_strn};
                std::memcpy(output.args, input.args, sizeof(input.args));
                output.status = localEndpoint.dispatch(localEndpoint.context, &output, &memory);
            }
        }
        (void)lkd_user_write(guest, &output, sizeof(output));
    }
    static void vulkan(void *address) { enter(address, READY_LINUX_VULKAN); }
    static void frame(void *address) { enter(address, READY_LOCAL_FRAME); }
    static void unknown(void *) {}
    FEXCore::ThunkedFunction *LookupThunk(const FEXCore::IR::SHA256Sum &sum) override
    {
        constexpr unsigned char vk[] = {READY_RESIDENT_HASH};
        constexpr unsigned char output[] = {READY_LOCAL_FRAME_HASH};
        static_assert(sizeof(sum) == sizeof(vk) && sizeof(sum) == sizeof(output));
        if (!std::memcmp(&sum, vk, sizeof(vk))) return vulkan;
        if (!std::memcmp(&sum, output, sizeof(output))) return frame;
        return unknown;
    }
};
static ReadyLocalThunks readyThunks;

extern "C" int ready_local_guest_v1(int argc, char **argv, const ReadyLocalEndpoint *endpoint)
{
    pid_t unused = 0;
    if (!endpoint || endpoint->version != READY_LOCAL_ABI || endpoint->size != sizeof(*endpoint) ||
        !endpoint->context || !endpoint->dispatch || !localOwner.compare_exchange_strong(unused, getpid())) return 69;
    localEndpoint = *endpoint;
    constexpr int signals[] = {SIGBUS, SIGILL, SIGSEGV, SIGFPE, SIGTRAP, SIGUSR2, SIGPIPE};
    struct sigaction saved[sizeof(signals) / sizeof(int)]{};
    unsigned index = 0;
    for (int sig : signals)
        if (sigaction(sig, nullptr, &saved[index++])) return 70;
    int status = run_guest(argc, argv);
    index = 0;
    for (int sig : signals)
        if (sigaction(sig, &saved[index++], nullptr)) status = 70;
    return status;
}

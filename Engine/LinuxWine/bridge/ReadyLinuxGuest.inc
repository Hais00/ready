// SPDX-License-Identifier: GPL-3.0-only
// Included once into the pinned LKD runner translation unit.
#include "ReadyLinuxGuest.h"
#include "ReadyThunk.h"
#include <FEXCore/Core/Thunks.h>
#include <FEXCore/IR/IR.h>
#include <signal.h>
#include <atomic>
#include <cstring>

static int run_guest(int argc, char **argv);
static std::atomic<pid_t> owner{0};
static std::atomic<int> guestStatus{-1};
static ReadyLinuxVersionQuery queryVersion;

extern "C" bool ready_guest_complete(int code) {
    // Forked Wine processes must still terminate normally.
    if (getpid() != owner.load()) return false;
    guestStatus.store(code);
    guestStatus.notify_one();
    return true;
}

class ReadyThunks final : public FEXCore::ThunkHandler {
    static void query(void *address) {
        ReadyLinuxVersionResult result{-3, 0};
        if (getpid() == owner.load()) result.status = queryVersion(&result.version);
        if (lkd_user_write(reinterpret_cast<uintptr_t>(address), &result, sizeof(result)))
            fputs("Invalid guest result address\n", stderr);
    }

    static void unknown(void *) { fputs("Unknown guest thunk\n", stderr); }

    FEXCore::ThunkedFunction *LookupThunk(const FEXCore::IR::SHA256Sum &sum) override {
        constexpr unsigned char expected[] = {READY_VERSION_HASH};
        static_assert(sizeof(sum) == sizeof(expected));
        return std::memcmp(&sum, expected, sizeof(expected)) == 0 ? query : unknown;
    }
};
static ReadyThunks readyThunks;

extern "C" int ready_linux_guest_v1(int argc, char **argv, ReadyLinuxVersionQuery query) {
    pid_t idle = 0;
    if (!query || !owner.compare_exchange_strong(idle, getpid())) return 69;
    queryVersion = query;
    constexpr int signals[] = {SIGBUS, SIGILL, SIGSEGV, SIGFPE, SIGTRAP, SIGUSR2, SIGPIPE};
    struct sigaction saved[sizeof(signals) / sizeof(int)]{};
    unsigned i = 0;
    for (int sig : signals)
        if (sigaction(sig, nullptr, &saved[i++])) return 70;
    int status = run_guest(argc, argv);
    i = 0;
    for (int sig : signals)
        if (sigaction(sig, &saved[i++], nullptr)) status = 70;
    return status;
}

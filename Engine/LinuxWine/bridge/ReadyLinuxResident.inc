// SPDX-License-Identifier: GPL-3.0-only
// Compiled into the private 4 KiB copy of the pinned host. Keep it loaded
// for the owner's lifetime. LKD owns one reserved address range per process.
#include "ReadyLinuxResident.h"
#include "ReadyResidentThunk.h"
#include "ReadyStallLog.h"
#include <FEXCore/Core/Thunks.h>
#include <FEXCore/IR/IR.h>
#include <atomic>
#include <csignal>
#include <sys/stat.h>
#include <sys/ucontext.h>

namespace {
std::atomic_flag readyBusy = ATOMIC_FLAG_INIT;
pid_t readyOwner;
const ReadyLinuxLaunch *readyLaunch;
std::string readyRoot, readyWine;
bool readyConfigured;
bool readyWaitingServer;
// Inherited only by the forked descendants of a single invocation. A
// child cannot call a copied Qt controller or poll a copied store lease.
// In particular, a joined Wine client never controls the provider.
using ReadyStopWord = std::atomic<uint32_t>;
static_assert(ReadyStopWord::is_always_lock_free);
ReadyStopWord *readyStopWord;
struct ReadyGuestLifetime {
    bool start() {
        void *page = mmap(nullptr, sizeof(ReadyStopWord), PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANON, -1, 0);
        if (page == MAP_FAILED) return false;
        readyStopWord = new (page) ReadyStopWord(0);
        return true;
    }
    ~ReadyGuestLifetime() {
        if (!readyStopWord) return;
        munmap(readyStopWord, sizeof(ReadyStopWord));
        readyStopWord = nullptr;
    }
};
uint64_t readyBase;
uint64_t readyWindow;
bool readyDisplayWindow;
constexpr int readySignals[] = {SIGBUS, SIGILL, SIGSEGV, SIGFPE, SIGTRAP, SIGUSR2, SIGPIPE};
struct sigaction readySaved[NSIG]{};
}

bool ReadyIsOwner() { return getpid() == readyOwner; }
pid_t ReadyOwnerPID() { return readyOwner; }
static const ReadyLinuxSessionPaths *readySession()
{
    return readyLaunch && readyLaunch->size == sizeof(ReadyLinuxLaunch) ? readyLaunch->session : nullptr;
}
static unsigned readyFamilyMode()
{
    const auto *session = readySession();
    return session && session->size >= offsetof(ReadyLinuxSessionPaths, childVulkan) ? session->familyMode : 0;
}

static bool readyPerProcess()
{
    const auto *session = readySession();
    return session && session->size >= offsetof(ReadyLinuxSessionPaths, childVulkan) && session->perProcess;
}

#include "ReadyLinuxChild.inc"

// The host program of a descendant is replaced with the guest's, as on Linux.
bool ReadyCanStartAgain()
{
    const auto *session = readySession();
    return !ReadyIsOwner() && session && session->size == sizeof(*session) && session->perProcess && session->again;
}
void ReadyStartAgain() { readySession()->again(readyLaunch->context); }

static int readyRelayStop()
{
    if (!readyStopWord) return 0;
    if (readyStopWord->load()) return 1;
    // With `again` the host's own word is in memory that every descendant sees.
    if (!ReadyIsOwner() && !ReadyCanStartAgain()) return 0;
    const auto *session = readySession();
    if (!session || !session->cancelled || !session->cancelled(readyLaunch->context)) return 0;
    readyStopWord->store(1);
    return 1;
}

bool ReadyCancelRequested()
{
    return readyRelayStop() && (!ReadyIsOwner() || !readyWaitingServer);
}
// Do not forward arbitrary guest SIGILLs. The caller checks the trap
// syndrome first. Confirm the exact instruction, and only accept a handled
// fault if the saved host handler advanced PC by one AArch64 instruction.
bool ReadyHandleNativeCtr(int sig, siginfo_t *info, void *context)
{
    const auto &prior = readySaved[SIGILL];
    if (sig != SIGILL || !context || !(prior.sa_flags & SA_SIGINFO) ||
        prior.sa_handler == SIG_DFL || prior.sa_handler == SIG_IGN || !prior.sa_sigaction) return false;
    auto &state = static_cast<ucontext_t *>(context)->uc_mcontext->__ss;
    const auto pc = state.__pc;
    if (!pc || (pc & 3) || (*reinterpret_cast<const uint32_t *>(pc) & ~31u) != 0xd53b0020u) return false;
    prior.sa_sigaction(sig, info, context);
    return state.__pc == pc + 4;
}

void ReadyForwardSignal(int sig, siginfo_t *info, void *ucontext)
{
    const auto &prior = readySaved[sig];
    if (prior.sa_handler == SIG_IGN) return;
    if (prior.sa_handler == SIG_DFL) {
        sigaction(sig, &prior, nullptr);
        pthread_kill(pthread_self(), sig);
    } else if (prior.sa_flags & SA_SIGINFO) {
        prior.sa_sigaction(sig, info, ucontext);
    } else {
        prior.sa_handler(sig);
    }
}

namespace {
class ReadyResidentThunks final : public FEXCore::ThunkHandler {
    static void dispatch(void *address) {
        static_assert(sizeof(ReadyLinuxMessage) == 288);
        const auto guest = reinterpret_cast<uintptr_t>(address);
        ReadyLinuxMessage input{};
        if (lkd_user_read(guest, &input, sizeof(input))) return;
        ReadyLinuxMessage result{};
        result.size = sizeof(result);
        result.operation = input.operation;
        result.status = -EINVAL;
        const bool direct = ReadyIsOwner() || readyPerProcess();
        if (!direct && readyLaunch && input.size == sizeof(input) && !input.reserved &&
            input.operation == READY_LINUX_VULKAN && readyGraphicsChannel >= 0) {
            if (!readyChildCommand(input, result)) {
                result = {};
                result.size = sizeof(result);
                result.operation = READY_LINUX_VULKAN;
                result.status = -4; // VK_ERROR_DEVICE_LOST
            }
        } else if (direct && readyLaunch && input.size == sizeof(input) && !input.reserved) {
            result.value = input.value;
            if (input.operation == READY_LINUX_DEVICE || input.operation == READY_LINUX_TRANSFER) {
                result.status = readyLaunch->dispatch(readyLaunch->context, &result);
            } else if ((input.operation == READY_LINUX_VULKAN || input.operation == READY_LINUX_CUDA) &&
                       readyLaunch->size >= offsetof(ReadyLinuxLaunch, session) && readyLaunch->vulkan) {
                // CUDA takes the same way: the host tells the two apart by the operation.
                constexpr ReadyLinuxMemory access{lkd_user_read, lkd_user_write, lkd_user_strn};
                std::memcpy(result.args, input.args, sizeof(result.args));
                ReadyStallLog::Vulkan timed(input.operation == READY_LINUX_VULKAN ? input.value : 0);
                timed.status = result.status = readyLaunch->vulkan(readyLaunch->context, &result, &access);
            }
        }
        (void)lkd_user_write(guest, &result, sizeof(result));
    }
    static void unknown(void *) {}
    FEXCore::ThunkedFunction *LookupThunk(const FEXCore::IR::SHA256Sum &sum) override {
        constexpr unsigned char expected[] = {READY_RESIDENT_HASH};
        static_assert(sizeof(expected) == sizeof(sum));
        return std::memcmp(&sum, expected, sizeof(expected)) ? unknown : dispatch;
    }
};
ReadyResidentThunks readyThunks;

bool readyDirectory(const char *path)
{
    struct stat s{};
    return path && path[0] == '/' && path[1] && !stat(path, &s) && S_ISDIR(s.st_mode);
}
}

int ReadyFinishWorkers();
void ReadyStopHelpers();
extern "C" int ready_lkd_idle();
extern "C" int ready_lkd_alias(uint64_t, uint64_t, void *, int);
// Host-only: a forked process without a driver of its own must continue through the checked copy path.
extern "C" __attribute__((visibility("default")))
int ready_linux_alias_v1(uint64_t guest, uint64_t size, void *source, int attach)
{
    return (ReadyIsOwner() || readyPerProcess()) && ready_lkd_alias(guest, size, source, attach);
}
extern "C" int ready_lkd_end_process();
extern "C" void ready_lkd_report_live(const char *why);
extern "C" int ready_lkd_drain_children(int (*cancelled)());
extern "C" int ready_lkd_reserve(uint64_t, uint64_t);
extern "C" int ready_lkd_release(uint64_t, uint64_t);
extern "C" void ready_lkd_abort_load(lkd_task *);

// The pinned Wine uses the high Linux user range for its native syscall
// mappings. See dlls/ntdll/unix/signal_x86_64.c and LKD's default_mmap_base.
// Reserving after a graphics allocator has split this space can leave a
// valid-looking window in which Wine dies with SIGSYS before reaching main.
static int readyReserveWindow(bool display = false)
{
    if (readyWindow) return 0;
    constexpr uint64_t top = 0x7fff'fe00'0000ULL;
    constexpr uint64_t minimum = 0x7002'0000'0000ULL;
    // Leave room above the guest for Darwin Wine's top-down placements.
    // Its services and high mappings can survive the title that started them.
    constexpr uint64_t displaySize = 0x7100'0000'0000ULL;
    constexpr uint64_t alignment = 1ULL << 30;
    uint64_t base = 1ULL << 40;
    uint64_t largest = 0;
    while (base <= top - minimum) {
        mach_vm_address_t next = base;
        mach_vm_size_t size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        auto kr = mach_vm_region(mach_task_self(), &next, &size, VM_REGION_BASIC_INFO_64,
                                 reinterpret_cast<vm_region_info_t>(&info), &count, &object);
        if (object) mach_port_deallocate(mach_task_self(), object);
        if (kr == KERN_INVALID_ADDRESS) next = top;
        else if (kr != KERN_SUCCESS) return -EIO;
        const uint64_t end = std::min<uint64_t>(next, top);
        if (end > base) largest = std::max(largest, end - base);
        if (end >= base + minimum) {
            const auto bytes = display ? std::min(end - base, displaySize) : end - base;
            if (const int error = ready_lkd_reserve(base, bytes)) {
                std::fprintf(stderr, "READY_LINUX_LAYOUT reserve_failed=%d bytes=%#llx\n", error, (unsigned long long)bytes);
                return error;
            }
            readyBase = lkd_guest_base;
            readyWindow = bytes;
            std::fprintf(stderr, "READY_LINUX_LAYOUT page=%d base=%#llx bytes=%#llx\n",
                         getpagesize(), (unsigned long long)readyBase, (unsigned long long)readyWindow);
            return 0;
        }
        if (!size || next >= top || size > top - next) break;
        base = (next + size + alignment - 1) & ~(alignment - 1);
    }
    std::fprintf(stderr, "READY_LINUX_LAYOUT no_range largest=%#llx required=%#llx\n",
                 (unsigned long long)largest, (unsigned long long)minimum);
    return -ENOMEM;
}

extern "C" __attribute__((visibility("default"))) int ready_linux_guest_reserve_v2()
{
    if (getpagesize() != 4096) return -ENOTSUP;
    if (readyBusy.test_and_set()) return -EBUSY;
    const int status = readyReserveWindow();
    readyBusy.clear();
    return status;
}

static bool readyWindowIntact()
{
    mach_vm_address_t address = readyBase;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info{};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    const auto kr = mach_vm_region(mach_task_self(), &address, &size, VM_REGION_BASIC_INFO_64,
                                   reinterpret_cast<vm_region_info_t>(&info), &count, &object);
    if (object) mach_port_deallocate(mach_task_self(), object);
    return kr == KERN_SUCCESS && address <= readyBase && address + size >= readyBase + readyWindow &&
           info.protection == VM_PROT_NONE && info.max_protection == VM_PROT_NONE;
}

// A retained window must be completely empty, like a released one. No
// mapped pages, guest tasks or unreaped family members may survive.
static int readyRetireWindow(bool hold)
{
    int status = 0;
    if (readyWindow) {
        if ((readyOwner && !ReadyIsOwner()) || !ready_lkd_idle() || !readyWindowIntact() ||
            (readyConfigured && ready_lkd_end_process())) status = -EBUSY;
        else if (hold) FEXCore::GuestBase = 0;
        else if (!(status = ready_lkd_release(readyBase, readyWindow))) {
            FEXCore::GuestBase = 0;
            readyBase = readyWindow = 0;
        }
    }
    return status;
}

extern "C" __attribute__((visibility("default"))) int ready_linux_guest_release_v2()
{
    if (readyBusy.test_and_set()) return -EBUSY;
    const int status = readyRetireWindow(readyDisplayWindow);
    readyBusy.clear();
    return status;
}

extern "C" __attribute__((visibility("default"))) int ready_linux_display_window_v1(uint32_t hold)
{
    if (getpagesize() != 4096) return -ENOTSUP;
    if (hold > 1) return -EINVAL;
    if (readyBusy.test_and_set()) return -EBUSY;
    int status = 0;
    if (hold) {
        if (readyDisplayWindow) status = -EBUSY;
        else if (!(status = readyReserveWindow(true)) && !(status = readyRetireWindow(true)))
            readyDisplayWindow = true;
    } else if (!readyDisplayWindow) status = -EINVAL;
    else if (!(status = readyRetireWindow(false))) readyDisplayWindow = false;
    readyBusy.clear();
    return status;
}

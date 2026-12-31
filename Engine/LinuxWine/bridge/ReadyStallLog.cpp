// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyStallLog.h"
#include "HitchLog.h"
#include "Host.h"
#include "ReadyVkCommands.h"
#include <FEXCore/Utils/GuestBase.h>
extern "C" {
#include <lkd/lkd.h>
#include <lkd/syscall_nr.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" {
int fexdarwin_lkd_vma_describe_nowait(lkd_task *, uint64_t, uint64_t *, uint64_t *, uint32_t *, uint64_t *, char *, unsigned long);
void fexdarwin_lkd_task_comm(lkd_task *, char *, unsigned long);
int32_t ready_lkd_woken_by(lkd_task *, uint64_t *);
extern int ready_lkd_note_wakes;
int ready_lkd_describe_fd(lkd_task *, int, char *, unsigned long);
int ready_lkd_describe_wait(lkd_task *, uint32_t, uint64_t, char *, unsigned long);
}

namespace ReadyStallLog {
bool Active;
namespace {
using std::memory_order_relaxed;

struct Page { // in memory that every process of the session sees
    std::atomic<int32_t> presenter;
    std::atomic<uint32_t> stop;      // odd from when a picture is late to the next one
    std::atomic<uint64_t> picture;   // when the presenter's last call to show one ended
    std::atomic<uint64_t> began;     // the last picture before the stop
    std::atomic<uint64_t> late;      // from then on the calls that end are noted
    std::atomic<uint64_t> worth;     // a stop as long as this is written
};
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);
Page *page;
char prefix[1024];
int output = -1;
size_t room;
std::atomic<uint64_t> pictures, gapBegan, gapEnded;

double tickMs;
uint64_t ticks(double ms) { return uint64_t(ms / tickMs); }
double ms(uint64_t from, uint64_t to) { return (double(to) - double(from)) * tickMs; }
uint64_t shortCall, slowCall, slowWork, slowVulkan, slowGame, gone;

// What counts as a stop, for a game that shows a picture every `picture`. One of 260 pictures a second stops at 17 ms,
// which is a picture that a monitor of 60 Hz misses. One of 60 stops at 42 ms.
void pace(uint64_t picture)
{
    page->late.store(std::max(ticks(6), picture * 8 / 5), memory_order_relaxed);
    page->worth.store(std::max(ticks(17), picture * 5 / 2), memory_order_relaxed);
}

// The last calls that took long. A writer takes the oldest place. The sequence is odd while it writes.
struct Event {
    std::atomic<uint32_t> sequence;
    bool vulkan;
    uint32_t number;
    int32_t tid, waker;
    int64_t result;
    uint64_t began, ended, asked, args[4]; // asked: when the waker did
    char name[16], text[160];
};
constexpr unsigned eventCount = 1024;
Event events[eventCount];
std::atomic<uint32_t> nextEvent;

Event &openEvent(GuestThread *thread, uint32_t &at)
{
    Event &event = events[nextEvent.fetch_add(1, memory_order_relaxed) % eventCount];
    at = event.sequence.fetch_add(1, std::memory_order_acquire);
    event.tid = thread->Tid;
    fexdarwin_lkd_task_comm(thread->Task, event.name, sizeof(event.name));
    event.waker = 0;
    event.asked = 0;
    event.text[0] = 0;
    return event;
}
// Two writers in one place, after a whole turn of the ring, leave it odd or skip a number: the reader drops it.
void closeEvent(Event &event, uint32_t at) { event.sequence.store((at | 1) + 1, std::memory_order_release); }

bool stalling(uint64_t now)
{
    const uint64_t last = page->picture.load(memory_order_relaxed);
    return last && now > last && now - last > page->late.load(memory_order_relaxed) && now - last < gone;
}

enum class Takes { Path, PathAt, Descriptor, Memory, Futex, Control, Other };
Takes takes(uint64_t number)
{
    switch (number) {
    case LKD_NR_open: case LKD_NR_stat: case LKD_NR_lstat: case LKD_NR_access: case LKD_NR_readlink: case LKD_NR_unlink:
    case LKD_NR_rename: case LKD_NR_mkdir: case LKD_NR_rmdir: case LKD_NR_statfs: case LKD_NR_truncate: case LKD_NR_chmod:
    case LKD_NR_getxattr: case LKD_NR_lgetxattr: return Takes::Path;
    case LKD_NR_openat: case LKD_NR_newfstatat: case LKD_NR_statx: case LKD_NR_unlinkat: case LKD_NR_renameat:
    case LKD_NR_renameat2: case LKD_NR_mkdirat: case LKD_NR_readlinkat: case LKD_NR_faccessat: return Takes::PathAt;
    case LKD_NR_read: case LKD_NR_write: case LKD_NR_pread64: case LKD_NR_pwrite64: case LKD_NR_readv: case LKD_NR_writev:
    case LKD_NR_close: case LKD_NR_fsync: case LKD_NR_fdatasync: case LKD_NR_ftruncate: case LKD_NR_fallocate: case LKD_NR_fstat:
    case LKD_NR_lseek: case LKD_NR_getdents64: case LKD_NR_flock: case LKD_NR_sendmsg: case LKD_NR_recvmsg: case LKD_NR_sendto:
    case LKD_NR_recvfrom: case LKD_NR_connect: return Takes::Descriptor;
    case LKD_NR_mmap: case LKD_NR_munmap: case LKD_NR_mprotect: case LKD_NR_madvise: case LKD_NR_mremap: case LKD_NR_msync:
    case LKD_NR_brk: return Takes::Memory;
    case LKD_NR_futex: return Takes::Futex;
    case LKD_NR_ioctl: return Takes::Control;
    default: return Takes::Other;
    }
}

void note(GuestThread *thread, const lkd_sysreq &call, int64_t result, uint64_t began, uint64_t now, bool stopped)
{
    char text[160] = "";
    const auto kind = takes(call.nr);
    if (kind == Takes::Path || kind == Takes::PathAt) {
        if (lkd_user_strn(call.a[kind == Takes::PathAt], text, sizeof(text)) < 0) text[0] = 0;
    } else if (kind == Takes::Descriptor || kind == Takes::Control) {
        if (kind == Takes::Control) (void)ready_lkd_describe_wait(thread->Task, uint32_t(call.a[1]), call.a[2], text, sizeof(text));
        if (!text[0] && call.nr != LKD_NR_close) (void)ready_lkd_describe_fd(thread->Task, int(call.a[0]), text, sizeof(text));
        // Between two pictures in time a thread may well wait for a pipe or a socket.
        if (!stopped && text[0] != '/') return;
    }
    uint32_t at;
    Event &event = openEvent(thread, at);
    event.vulkan = false;
    event.number = uint32_t(call.nr);
    event.result = result;
    event.began = began;
    event.ended = now;
    std::copy_n(call.a, 4, event.args);
    event.waker = ready_lkd_woken_by(thread->Task, &event.asked);
    if (event.asked < began) event.waker = 0, event.asked = 0; // of a wait before this call, too short to be here itself
    std::memcpy(event.text, text, sizeof(text));
    closeEvent(event, at);
}

/* ---- the watcher -------------------------------------------------------------------------------- */

constexpr unsigned hostFrames = 14, stackWords = 768;
struct Seen {
    int32_t tid = 0;
    char name[64] = "";
    thread_t port = MACH_PORT_NULL;
    bool guest = false, compiling = false, idle = false;
    uint64_t number = 0, args[6]{}, since = 0, gpuSince = 0, rip = 0, gs = 0;
    uint32_t gpu = 0;
    int state = 0;
    uint64_t cpu = 0;               // microseconds
    uint64_t fault = 0;             // the address whose page it waits for
    double used = -1;               // milliseconds since the look before
    uint64_t host[hostFrames]{};
    unsigned hosts = 0;
    uint64_t windows = 0;           // where Windows code asked Wine, and its stack from there
    std::vector<uint64_t> stack;
};
struct Look {
    uint64_t at = 0;
    unsigned idle = 0;
    std::vector<Seen> threads;
};

struct Work { // totals of this process
    uint64_t at = 0;
    HitchLog::Sums engine{};
    task_events_info_data_t task{};
};
struct Process { pid_t pid; std::string name; uint64_t cpu, before; uint64_t at, beforeAt; };

bool readHost(uint64_t address, void *out, size_t bytes)
{
    mach_vm_size_t got = 0;
    return mach_vm_read_overwrite(mach_task_self(), address, bytes, mach_vm_address_t(out), &got) == KERN_SUCCESS && got == bytes;
}
bool readGuest(uint64_t address, void *out, size_t bytes)
{
    return address >= 0x10000 && address < (1ull << 47) && readHost(uint64_t(FEXCore::G2H(address)), out, bytes);
}

// A thread in the kernel that no system call has brought there waits for a page, often one that comes from a disk.
void readFault(Seen &seen)
{
    arm_exception_state64_t state{};
    mach_msg_type_number_t count = ARM_EXCEPTION_STATE64_COUNT;
    if (thread_get_state(seen.port, ARM_EXCEPTION_STATE64, thread_state_t(&state), &count) != KERN_SUCCESS) return;
    const uint32_t kind = state.__esr >> 26;
    if (kind == 0x20 || kind == 0x24) seen.fault = state.__far; // an instruction, or data, of a program
}

void walkHost(Seen &seen)
{
    constexpr uint64_t noSignature = 0x0000'7fff'ffff'ffffull;
    arm_thread_state64_t state{};
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    // XNU stops a running thread for as long as this takes. One that waits does not notice.
    if (thread_get_state(seen.port, ARM_THREAD_STATE64, thread_state_t(&state), &count) != KERN_SUCCESS) return;
    seen.host[seen.hosts++] = arm_thread_state64_get_pc(state) & noSignature;
    for (uint64_t frame = arm_thread_state64_get_fp(state); seen.hosts < hostFrames;) {
        uint64_t pair[2];
        if (!frame || (frame & 7) || !readHost(frame, pair, sizeof(pair)) || !(pair[1] & noSignature)) break;
        seen.host[seen.hosts++] = pair[1] & noSignature;
        if (pair[0] <= frame) break;
        frame = pair[0];
    }
}

void walkWindows(Seen &seen)
{
    // The TEB and Wine's record of the call from Windows code (struct syscall_frame, dlls/ntdll/unix/signal_x86_64.c).
    uint64_t self = 0, record = 0, stack = 0;
    if (!seen.gs || !readGuest(seen.gs + 0x30, &self, sizeof(self)) || self != seen.gs ||
        !readGuest(seen.gs + 0x378, &record, sizeof(record)) || !readGuest(record + 0x70, &seen.windows, sizeof(seen.windows)) ||
        !readGuest(record + 0x88, &stack, sizeof(stack)) || (stack & 7)) { seen.windows = 0; return; }
    seen.stack.resize(stackWords);
    for (size_t words = stackWords; words >= 32; words /= 2)
        if (readGuest(stack, seen.stack.data(), words * sizeof(uint64_t))) { seen.stack.resize(words); return; }
    seen.stack.clear();
}

class Watcher {
    std::vector<Look> looks;
    std::unordered_map<thread_t, uint64_t> cpu; // of the look before
    uint64_t cpuAt = 0;
    static constexpr unsigned past = 24;
    Work works[past];
    unsigned worked = 0;
    std::vector<Process> processes;
    uint64_t listed = 0, sampled = 0;
    std::string text;
    struct Map { uint64_t start, end, offset; uint32_t access; std::string name; };
    std::vector<Map> maps;

    void say(const char *format, ...) __attribute__((format(printf, 2, 3))) {
        char line[1024];
        va_list list;
        va_start(list, format);
        const int n = vsnprintf(line, sizeof(line), format, list);
        va_end(list);
        if (n > 0) text.append(line, std::min(size_t(n), sizeof(line) - 1));
    }
    void flush() {
        if (text.size() > room) {
            text = "full\n";
            room = 0;
        } else room -= text.size();
        for (size_t at = 0; at < text.size();) {
            const auto n = ::write(output, text.data() + at, text.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { room = 0; break; }
            at += size_t(n);
        }
        text.clear();
    }

    void look(uint64_t began) {
        Look now;
        now.at = Ticks();
        std::unordered_map<thread_t, Seen> guests;
        {
            // As in HitchLog: a thread in the list is alive for as long as the lock is held.
            std::lock_guard<std::mutex> guard(G->ThreadsLock);
            guests.reserve(G->Threads.size());
            for (GuestThread *thread : G->Threads) {
                if (!thread->PThread || !thread->State) continue;
                Seen seen;
                seen.guest = true;
                seen.tid = thread->Tid;
                fexdarwin_lkd_task_comm(thread->Task, seen.name, 16);
                seen.port = pthread_mach_thread_np(thread->PThread);
                seen.since = thread->SysSince.load(memory_order_relaxed);
                seen.number = thread->OrigRax;
                std::copy_n(thread->SysArgs, 6, seen.args);
                seen.gpuSince = thread->GpuSince.load(memory_order_relaxed);
                seen.gpu = thread->GpuCall.load(memory_order_relaxed);
                seen.compiling = thread->Compiling;
                seen.rip = thread->State->CurrentFrame->State.rip;
                seen.gs = thread->State->CurrentFrame->State.gs_cached;
                const auto port = seen.port;
                guests.emplace(port, std::move(seen));
            }
        }
        thread_act_array_t list = nullptr;
        mach_msg_type_number_t count = 0;
        if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return;
        const auto self = pthread_mach_thread_np(pthread_self());
        std::unordered_map<thread_t, uint64_t> used;
        used.reserve(count);
        for (mach_msg_type_number_t i = 0; i < count; ++i) {
            const thread_t port = list[i];
            thread_extended_info_data_t info{};
            mach_msg_type_number_t size = THREAD_EXTENDED_INFO_COUNT;
            if (port != self && thread_info(port, THREAD_EXTENDED_INFO, thread_info_t(&info), &size) == KERN_SUCCESS) {
                Seen seen;
                if (const auto guest = guests.find(port); guest != guests.end()) seen = std::move(guest->second);
                else strlcpy(seen.name, info.pth_name, sizeof(seen.name));
                seen.port = port;
                seen.state = info.pth_run_state;
                seen.cpu = (info.pth_user_time + info.pth_system_time) / 1000;
                used[port] = seen.cpu;
                if (const auto before = cpu.find(port); cpuAt && before != cpu.end() && seen.cpu >= before->second)
                    seen.used = double(seen.cpu - before->second) / 1000;
                const bool waits = seen.state == TH_STATE_WAITING;
                if (seen.guest) {
                    // Asleep since long before the last picture: not what holds the next one up.
                    seen.idle = waits && seen.since && ms(seen.since, began) > 100 && !seen.gpuSince && seen.used < 0.1;
                } else seen.idle = waits && seen.used < 0.2 && std::strncmp(seen.name, "Ready ", 6);
                if (seen.idle) ++now.idle;
                else {
                    walkHost(seen);
                    if (seen.state != TH_STATE_RUNNING) readFault(seen);
                    if (seen.guest && seen.since) walkWindows(seen);
                }
                now.threads.push_back(std::move(seen));
            }
            mach_port_deallocate(mach_task_self(), port);
        }
        vm_deallocate(mach_task_self(), vm_address_t(list), count * sizeof(*list));
        cpu = std::move(used);
        cpuAt = now.at;
        looks.push_back(std::move(now));
    }

    // Where a guest address belongs. Never waits for the table of the maps, which a thread of the game may hold.
    const Map *map(uint64_t address) {
        for (const auto &known : maps) if (address >= known.start && address < known.end) return known.name == "?" ? nullptr : &known;
        Map found{address & ~4095ull, (address & ~4095ull) + 4096, 0, 0, "?"};
        std::lock_guard<std::mutex> guard(G->ThreadsLock);
        for (GuestThread *thread : G->Threads) {
            if (!thread->Task) continue;
            char name[512] = "";
            if (!fexdarwin_lkd_vma_describe_nowait(thread->Task, address, &found.start, &found.end, &found.access, &found.offset, name, sizeof(name))) {
                const char *slash = std::strrchr(name, '/');
                found.name = slash ? slash + 1 : name;
            }
            break;
        }
        maps.push_back(std::move(found));
        return maps.back().name == "?" ? nullptr : &maps.back();
    }
    void where(uint64_t address) {
        const auto *found = map(address);
        if (found && !found->name.empty()) say(" %s+%#llx", found->name.c_str(), (unsigned long long)(address - found->start + found->offset));
        else say(" %#llx", (unsigned long long)address);
    }
    void sayWindows(const Seen &seen) {
        if (!seen.windows) return;
        say("    windows");
        where(seen.windows);
        unsigned said = 0;
        for (const uint64_t word : seen.stack) {
            if (word < 0x10000 || word >= (1ull << 47)) continue;
            const auto *found = map(word);
            if (!found || !(found->access & 4)) continue;
            uint8_t code[7]; // a return address has a call before it
            if (!readGuest(word - sizeof(code), code, sizeof(code))) continue;
            const auto indirect = [&](unsigned back) { return code[7 - back] == 0xff && (code[8 - back] & 0x38) == 0x10; };
            if (code[2] != 0xe8 && !indirect(2) && !indirect(3) && !indirect(4) && !indirect(6) && !indirect(7)) continue;
            where(word);
            if (++said == 12) break;
        }
        say("\n");
    }
    void sayFault(const Seen &seen) {
        if (!seen.fault) return;
        say("    fault");
        char name[PROC_PIDPATHINFO_MAXSIZE] = "";
        const uint64_t guest = FEXCore::H2G(reinterpret_cast<void *>(seen.fault));
        if (guest < (1ull << 47) && map(guest)) where(guest);
        else if (proc_regionfilename(getpid(), seen.fault, name, sizeof(name)) > 0) say(" %.90s", std::strrchr(name, '/') ? std::strrchr(name, '/') + 1 : name);
        else say(" %#llx", (unsigned long long)seen.fault);
        say("\n");
    }
    void sayHost(const Seen &seen) {
        if (!seen.hosts) return;
        say("    host");
        for (unsigned i = 0; i < seen.hosts; ++i) {
            Dl_info info{};
            const uint64_t address = seen.host[i];
            if (!dladdr(reinterpret_cast<void *>(address - (i != 0)), &info) || !info.dli_fname) { say(" %#llx", (unsigned long long)address); continue; }
            const char *slash = std::strrchr(info.dli_fname, '/');
            if (info.dli_sname) say(" %.90s+%#llx", info.dli_sname, (unsigned long long)(address - uint64_t(info.dli_saddr)));
            else say(" %s+%#llx", slash ? slash + 1 : info.dli_fname, (unsigned long long)(address - uint64_t(info.dli_fbase)));
        }
        say("\n");
    }
    static const char *vulkanName(uint32_t command) {
#define NAME(name) "vk" #name,
        static const char *const names[] = {READY_VK_COMMANDS(NAME)};
#undef NAME
        return command && command <= std::size(names) ? names[command - 1] : "vk?"; // 0 is no command
    }

    void sayLook(const Look &seen, unsigned number, uint64_t began, const Look *before) {
        say(" look %u at=%.1f idle=%u\n", number, ms(began, seen.at), seen.idle);
        for (const auto &thread : seen.threads) {
            if (thread.idle) continue;
            const Seen *same = nullptr; // still in the very wait that the look before has described
            if (before && thread.since) for (const auto &old : before->threads)
                if (old.port == thread.port && old.since == thread.since && old.gpuSince == thread.gpuSince && !old.idle) same = &old;
            say("  thread %d \"%s\" %s", thread.tid, thread.name, thread.state == TH_STATE_RUNNING ? "running" :
                thread.state == TH_STATE_UNINTERRUPTIBLE ? "disk" : thread.state == TH_STATE_WAITING ? "waiting" : "stopped");
            if (thread.used >= 0) say(" cpu=%.1f", thread.used);
            if (thread.compiling) say(" translating");
            if (thread.gpuSince) say(" %s since=%.1f", vulkanName(thread.gpu), ms(began, thread.gpuSince));
            if (thread.since) {
                const char *name = thread.number < LKD_NR_TABLE_SIZE ? lkd_syscall_name(thread.number) : nullptr;
                say(" %s(%#llx,%#llx,%#llx,%#llx) since=%.1f", name ? name : "?", (unsigned long long)thread.args[0], (unsigned long long)thread.args[1],
                    (unsigned long long)thread.args[2], (unsigned long long)thread.args[3], ms(began, thread.since));
            }
            say(same ? " same\n" : "\n");
            sayFault(thread);
            if (same) continue;
            if (thread.guest && !thread.windows) { say("    guest"); where(thread.rip); say("\n"); }
            sayWindows(thread);
            sayHost(thread);
        }
    }
    const char *nameOf(int32_t tid) const {
        for (auto look = looks.rbegin(); look != looks.rend(); ++look)
            for (const auto &thread : look->threads) if (tid && thread.tid == tid) return thread.name;
        return "";
    }
    void sayEvents(uint64_t from, uint64_t began) {
        struct Copy { uint64_t ended; std::string line; };
        std::vector<Copy> lines;
        for (const auto &event : events) {
            const uint32_t sequence = event.sequence.load(std::memory_order_acquire);
            if (!sequence || (sequence & 1) || event.ended < from) continue;
            char line[512];
            const char *name = event.vulkan ? vulkanName(event.number) : event.number < LKD_NR_TABLE_SIZE ? lkd_syscall_name(event.number) : nullptr;
            int n = snprintf(line, sizeof(line), " done at=%.1f took=%.1f thread %d \"%.15s\" %s", ms(began, event.ended), ms(event.began, event.ended),
                             event.tid, event.name, name ? name : "?");
            if (!event.vulkan) n += snprintf(line + n, sizeof(line) - n, "(%#llx,%#llx,%#llx,%#llx)", (unsigned long long)event.args[0],
                (unsigned long long)event.args[1], (unsigned long long)event.args[2], (unsigned long long)event.args[3]);
            n += snprintf(line + n, sizeof(line) - n, " result=%lld", (long long)event.result);
            const int32_t waker = event.waker;
            const uint64_t asked = event.asked;
            if (event.text[0]) n += snprintf(line + n, sizeof(line) - n, " [%.159s]", event.text);
            const uint64_t ended = event.ended;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (event.sequence.load(memory_order_relaxed) != sequence) continue;
            lines.push_back({ended, line});
            if (!waker) continue;
            // The delay is the time from the request to wake to the end of the call.
            snprintf(line, sizeof(line), " woken-by=%d \"%s\" delay=%.2f", waker, nameOf(waker), ms(asked, ended));
            lines.back().line += line;
        }
        std::sort(lines.begin(), lines.end(), [](const Copy &a, const Copy &b) { return a.ended < b.ended; });
        for (const auto &one : lines) { text += one.line; text += '\n'; }
    }

    void measure() {
        Work &now = works[worked++ % past];
        now.at = Ticks();
        now.engine = HitchLog::Read();
        mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_EVENTS_INFO, task_info_t(&now.task), &count) != KERN_SUCCESS) now.task = {};
    }
    void sayWork(uint64_t began) {
        measure();
        const Work &now = works[(worked - 1) % past];
        const Work *before = nullptr;
        for (unsigned i = 2; i <= past && i <= worked; ++i) {
            before = &works[(worked - i) % past];
            if (before->at <= began) break;
        }
        if (!before) return;
        const auto &a = before->engine, &b = now.engine;
        say(" work window=%.1f translate=%.1f blocks=%llu code-writes=%llu code-writes-ms=%.1f dropped-code=%llu dropped-code-ms=%.1f faults=%d page-ins=%d\n",
            ms(before->at, now.at), (b.JitNs - a.JitNs) / 1e6, (unsigned long long)(b.JitCount - a.JitCount), (unsigned long long)(b.SmcCount - a.SmcCount),
            (b.SmcNs - a.SmcNs) / 1e6, (unsigned long long)(b.InvalCount - a.InvalCount), (b.InvalNs - a.InvalNs) / 1e6,
            now.task.faults - before->task.faults, now.task.pageins - before->task.pageins);
    }

    // Ready's other programs: the one that owns the card, Wine's server, the window.
    void listProcesses(uint64_t now) {
        listed = now;
        processes.clear();
        char own[PROC_PIDPATHINFO_MAXSIZE] = "", path[PROC_PIDPATHINFO_MAXSIZE];
        if (proc_pidpath(getpid(), own, sizeof(own)) <= 0) return;
        char *inside = std::strstr(own, "/Contents/");
        const size_t length = inside ? size_t(inside - own) + 10 : 0;
        if (!length) return;
        std::vector<pid_t> all(4096);
        const int count = proc_listallpids(all.data(), int(all.size() * sizeof(pid_t)));
        for (int i = 0; i < count && i < int(all.size()); ++i) {
            if (all[i] == getpid() || proc_pidpath(all[i], path, sizeof(path)) <= 0 || std::strncmp(path, own, length)) continue;
            processes.push_back({all[i], std::strrchr(path, '/') + 1, 0, 0, 0, 0});
        }
    }
    void sampleProcesses(uint64_t now) {
        sampled = now;
        for (auto &process : processes) {
            rusage_info_v2 usage{};
            process.before = process.cpu;
            process.beforeAt = process.at;
            process.at = 0;
            if (proc_pid_rusage(process.pid, RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t *>(&usage))) continue;
            process.cpu = usage.ri_user_time + usage.ri_system_time; // Mach units
            process.at = now;
        }
    }
    void sayProcesses() {
        const auto from = processes;
        const uint64_t now = Ticks();
        sampleProcesses(now);
        for (size_t i = 0; i < processes.size(); ++i) {
            const auto &old = from[i], &process = processes[i];
            const uint64_t at = old.beforeAt ? old.beforeAt : old.at, cpuBefore = old.beforeAt ? old.before : old.cpu;
            if (!at || !process.at || process.cpu < cpuBefore) continue;
            const double used = double(process.cpu - cpuBefore) * tickMs;
            if (used >= 0.05) say(" process %d %s cpu=%.1f window=%.1f\n", process.pid, process.name.c_str(), used, ms(at, now));
        }
    }

    // Looks at every thread until `over`, more and more seldom.
    template<typename Over> bool watch(uint64_t began, Over over) {
        looks.clear();
        cpu.clear();
        cpuAt = 0;
        maps.clear();
        for (unsigned i = 0; !over(); ++i) {
            if (ms(began, Ticks()) > 5000) return false;
            if (i < 60) look(began);
            const uint64_t next = Ticks() + ticks(i < 6 ? 4 : i < 10 ? 8 : i < 18 ? 20 : i < 30 ? 50 : 200);
            while (Ticks() < next && !over()) usleep(1000);
        }
        return true;
    }
    void sayStop(uint64_t began) {
        for (size_t i = 0; i < looks.size(); ++i) sayLook(looks[i], unsigned(i + 1), began, i ? &looks[i - 1] : nullptr);
        sayEvents(began, began);
        looks.clear();
    }

    void lead() {
        const pid_t self = getpid();
        uint64_t counts[8]{}, times[8]{}, countAt = 0, stopEnded = 0;
        unsigned counted = 0, row = 0;
        // Nothing is a stop before the speed of the game is known.
        const auto speed = [&] {
            if (counted < 8) return uint64_t(0);
            uint64_t each[7];
            for (unsigned i = 0; i < 7; ++i) {
                const unsigned from = (counted + i) % 8, to = (counted + i + 1) % 8;
                each[i] = (times[to] - times[from]) / std::max<uint64_t>(counts[to] - counts[from], 1);
            }
            std::nth_element(each, each + 3, each + 7); // stops often come in a row, and one of them is not the speed
            return each[3];
        };
        while (room && page->presenter.load(memory_order_relaxed) == self) {
            const uint64_t last = page->picture.load(memory_order_relaxed), due = last + page->worth.load(memory_order_relaxed) * 7 / 10;
            const uint64_t now = Ticks();
            if (now < due) {
                measure();
                if (now - countAt > ticks(100)) {
                    counts[counted % 8] = pictures.load(memory_order_relaxed);
                    times[counted++ % 8] = countAt = now;
                    if (const uint64_t picture = speed()) pace(picture);
                }
                if (now - listed > ticks(5000)) listProcesses(now);
                if (now - sampled > ticks(50)) sampleProcesses(now);
                usleep(useconds_t(std::clamp(ms(Ticks(), due) * 1000, 300.0, 5000.0)));
                continue;
            }
            // A menu that draws nothing, a loading screen and a game that is this slow all the time do not stop.
            const uint64_t shown = pictures.load(memory_order_relaxed);
            const uint64_t recent = counted >= 8 ? shown - counts[counted % 8] : 0;
            const auto next = [&] { return pictures.load(memory_order_relaxed) != shown; };
            if (recent < 8 || speed() > slowGame) {
                while (!next() && Ticks() - last < gone * 4) usleep(5000);
                if (!next()) sleep(1);
                continue;
            }
            // One that has just become slow does not either: of a series of short stops, the first four are enough.
            const unsigned before = row;
            row = shown - stopEnded < 5 ? row + 1 : 1;
            if (row > 4) {
                while (!next() && Ticks() - last < ticks(40)) usleep(1000);
                if (next()) { stopEnded = shown + 1; continue; }
            }
            page->began.store(last);
            // Odd already when the process that showed pictures before has ended in a stop.
            const uint32_t odd = page->stop.load() | 1, number = odd / 2 + 1;
            page->stop.store(odd);
            os_sync_wake_by_address_all(&page->stop, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
            const bool ended = watch(last, next);
            uint32_t left = odd; // another process may show the pictures by now, and count on
            (void)page->stop.compare_exchange_strong(left, odd + 1);
            os_sync_wake_by_address_all(&page->stop, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
            const uint64_t end = ended && gapBegan.load() == last ? gapEnded.load() : Ticks();
            stopEnded = shown + 1;
            if (ended && end - last < page->worth.load(memory_order_relaxed)) { looks.clear(); row = before; continue; }
            timeval wall;
            gettimeofday(&wall, nullptr);
            tm local;
            localtime_r(&wall.tv_sec, &local);
            say("stop %u ms=%.1f%s began-us=%.0f at=%02d:%02d:%02d.%03d pictures-before=%llu\n", number, ms(last, end), ended ? "" : "+",
                double(last) * tickMs * 1000, local.tm_hour, local.tm_min, local.tm_sec, int(wall.tv_usec / 1000), (unsigned long long)recent);
            sayWork(last);
            sayProcesses();
            sayStop(last);
            flush();
            if (!ended) while (!next() && room) usleep(20000);
        }
    }
    void follow() {
        const pid_t self = getpid();
        while (room && page->presenter.load(memory_order_relaxed) != self) {
            const uint32_t stop = page->stop.load();
            if (!(stop & 1)) {
                (void)os_sync_wait_on_address_with_timeout(&page->stop, stop, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                           OS_CLOCK_MACH_ABSOLUTE_TIME, 5'000'000'000ull);
                continue;
            }
            const uint64_t began = page->began.load();
            const auto over = [&] { return page->stop.load(memory_order_relaxed) != stop || page->presenter.load(memory_order_relaxed) == self; };
            (void)watch(began, over);
            const uint64_t picture = page->picture.load(memory_order_relaxed); // the same as before when none has come
            if (picture > began && picture - began < page->worth.load(memory_order_relaxed)) { looks.clear(); continue; }
            say("stop %u\n", stop / 2 + 1);
            sayStop(began);
            flush();
            // The process that shows the pictures may have ended in this stop. Then the word stays until another one does.
            while (room && !over())
                (void)os_sync_wait_on_address_with_timeout(&page->stop, stop, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_SHARED,
                                                           OS_CLOCK_MACH_ABSOLUTE_TIME, 5'000'000'000ull);
        }
    }

public:
    void run() {
        while (room) page->presenter.load(memory_order_relaxed) == getpid() ? lead() : follow();
    }
};

void *watch(void *)
{
    pthread_setname_np("stall log");
    // It must see what goes on when the threads of the game take every core.
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    auto *watcher = new Watcher;
    watcher->run();
    return nullptr;
}

void begin()
{
    char path[1100];
    snprintf(path, sizeof(path), "%s.%d.txt", prefix, getpid());
    // One process can start a program over and over, with the same number.
    output = ::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (output < 0) { room = 0; return; }
    // The guest counts its descriptors from its own table. Keep out of the way of the host's low numbers all the same.
    if (const int high = fcntl(output, F_DUPFD_CLOEXEC, 200); high >= 0) { ::close(output); output = high; }
    room = 64 << 20;
    pthread_t thread;
    if (!pthread_create(&thread, nullptr, watch, nullptr)) pthread_detach(thread);
}

void presented(uint64_t now)
{
    const pid_t self = getpid();
    int32_t owner = page->presenter.load(memory_order_relaxed);
    if (owner != self) {
        const uint64_t last = page->picture.load(memory_order_relaxed);
        if (owner && now - last < gone && !kill(owner, 0)) return;
        if (!page->presenter.compare_exchange_strong(owner, self)) return;
        page->picture.store(now);
        uint32_t stop = page->stop.load(); // left odd by a process that has ended in a stop
        if (stop & 1) (void)page->stop.compare_exchange_strong(stop, stop + 1);
        os_sync_wake_by_address_all(&page->stop, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED);
        return;
    }
    const uint64_t last = page->picture.exchange(now, memory_order_relaxed);
    if (now - last > page->late.load(memory_order_relaxed)) { gapBegan.store(last); gapEnded.store(now); }
    pictures.fetch_add(1, std::memory_order_release);
}
}

void Start()
{
    const char *name = getenv("READY_STALL_LOG");
    if (Active || !name || name[0] != '/' || strlcpy(prefix, name, sizeof(prefix)) >= sizeof(prefix)) return;
    mach_timebase_info_data_t base{};
    mach_timebase_info(&base);
    tickMs = double(base.numer) / double(base.denom) / 1e6;
    shortCall = ticks(2);
    slowCall = ticks(3);
    slowWork = ticks(10);
    slowVulkan = ticks(3);
    slowGame = ticks(28);
    gone = ticks(2000);
    char path[1100];
    snprintf(path, sizeof(path), "%s.page", prefix);
    const int fd = ::open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    void *memory = fd < 0 || ftruncate(fd, 16384) ? MAP_FAILED : mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int error = errno;
    if (fd >= 0) ::close(fd);
    if (memory == MAP_FAILED) {
        std::fprintf(stderr, "READY_STALL_LOG failed=%s\n", std::strerror(error));
        return;
    }
    (void)mlock(memory, 16384); // the thread that shows the pictures writes there, and must not wait for a disk
    page = static_cast<Page *>(memory);
    if (!page->worth.load()) pace(ticks(16));
    Active = true;
    ready_lkd_note_wakes = 1;
    begin();
    std::fprintf(stderr, "READY_STALL_LOG pid=%d active=%d\n", getpid(), output >= 0);
}

void AfterFork()
{
    if (!Active) return;
    if (output >= 0) ::close(output);
    for (auto &event : events) event.sequence.store(0, memory_order_relaxed);
    begin();
}

void Entered(GuestThread *thread, uint64_t began) { thread->SysSince.store(began, memory_order_relaxed); }

void Left(GuestThread *thread, const lkd_sysreq &call, int64_t result, uint64_t began)
{
    thread->SysSince.store(0, memory_order_relaxed);
    const uint64_t now = Ticks(), took = now - began;
    if (took < shortCall) return;
    const auto kind = takes(call.nr);
    const bool stopped = stalling(now);
    if (stopped ? took >= slowCall : took >= slowWork && kind != Takes::Other && kind != Takes::Futex && kind != Takes::Control)
        note(thread, call, result, began, now, stopped);
}

uint64_t Vulkan::enter(uint32_t command)
{
    GuestThread *thread = CurrentGuestThread;
    if (!thread) return 0;
    const uint64_t now = Ticks();
    thread->GpuCall.store(command, memory_order_relaxed);
    thread->GpuSince.store(now, memory_order_relaxed);
    return now;
}

void Vulkan::leave(uint32_t command, int32_t status, uint64_t began)
{
    GuestThread *thread = CurrentGuestThread;
    thread->GpuSince.store(0, memory_order_relaxed);
    const uint64_t now = Ticks();
    if (now - began >= slowVulkan) {
        const bool waits = command == RVK_WaitSemaphores || command == RVK_WaitForFences || command == RVK_QueuePresentKHR ||
            command == RVK_AcquireNextImageKHR;
        if (!waits || stalling(now)) {
            uint32_t at;
            Event &event = openEvent(thread, at);
            event.vulkan = true;
            event.number = command;
            event.result = status;
            event.began = began;
            event.ended = now;
            closeEvent(event, at);
        }
    }
    if (command == RVK_QueuePresentKHR) presented(now);
}
}

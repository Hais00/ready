// SPDX-License-Identifier: GPL-3.0-only
#include "LkdLoader.h"
#include "Machine.h"
#include "Seccomp.h"
#include "Syscalls.h"

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <lkd/syscall_nr.h>
#include <memory>
#include <mutex>
#include <new>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int fexdarwin_lkd_install_stdio(lkd_task*);
extern "C" void fexdarwin_lkd_root_ro(int);
extern "C" int fexdarwin_lkd_bind(const char*, const char*, int);
extern "C" uint64_t fexdarwin_lkd_window_size();
extern "C" int fexdarwin_lkd_vma_describe(lkd_task*, uint64_t, uint64_t*, uint64_t*,
                                          uint32_t*, uint64_t*, char*, unsigned long);

namespace {
using namespace arm64;
std::unique_ptr<Machine> machine;
std::mutex execution;
bool verbose = false;
pid_t leader;

struct Thread {
    lkd_task* task;
    Registers regs;
};

Thread& threadFor(lkd_task* task)
{
    return *static_cast<Thread*>(lkd_task_engine_data(task));
}

int getRegs(lkd_task* task, lkd_regs* out)
{
    if (task != lkd_current())
        return -LX_ESRCH;
    auto& regs = threadFor(task).regs;
    *out = {};
    out->rip = regs.pc;
    out->rsp = regs.sp;
    out->fs_base = regs.tls;
    out->rax = regs.x[0];
    return 0;
}

void kick(lkd_task*)
{
    if (machine)
        machine->interrupt();
}

void run(Thread& thread);

void* threadEntry(void* context)
{
    std::unique_ptr<Thread> thread(static_cast<Thread*>(context));
    lkd_set_current(thread->task);
    run(*thread);
    return nullptr;
}

int spawnThread(lkd_task* child, const lkd_regs* start)
{
    auto* thread = new (std::nothrow) Thread { child, threadFor(lkd_current()).regs };
    if (!thread)
        return -LX_ENOMEM;
    thread->regs.x[0] = 0;
    thread->regs.sp = start->rsp;
    thread->regs.tls = start->fs_base;
    lkd_task_set_engine_data(child, thread);
    pthread_t handle;
    if (pthread_create(&handle, nullptr, threadEntry, thread)) {
        lkd_task_set_engine_data(child, nullptr);
        delete thread;
        return -LX_EAGAIN;
    }
    pthread_detach(handle);
    return 0;
}

void invalidateCode(uint64_t start, uint64_t length)
{
    if (machine)
        machine->invalidate(start, length);
}

bool loadProgram(lkd_task* task, LkdLoadRequest& request, Registers& regs)
{
    request.StackTop = LkdStackTop;
    request.HwCap = 3; // FP and ASIMD
    LkdEntry entry {};
    std::string error;
    if (!LkdLoadProgram(task, request, entry, &error)) {
        fprintf(stderr, "Ready LKD ARM64: %s\n", error.c_str());
        return false;
    }
    regs = {};
    regs.pc = entry.pc;
    regs.sp = entry.sp;
    if (verbose)
        fprintf(stderr, "Ready LKD ARM64: ELF entry=%#llx stack=%#llx\n", regs.pc, regs.sp);
    return installRestorer(task);
}

int executeImage(lkd_task* task, const lkd_exec_image* image)
{
    LkdLoadRequest request;
    request.GuestPath = image->guest_path;
    if (image->original_path)
        request.ExecFn = image->original_path;
    for (int i = 0; i < image->argc; ++i)
        request.Argv.emplace_back(image->argv[i]);
    for (auto** item = image->envp; item && *item; ++item)
        request.Envp.emplace_back(*item);
    std::lock_guard lock(execution);
    machine->reset();
    return loadProgram(task, request, threadFor(task).regs) ? 0 : -LX_ENOEXEC;
}

const lkd_engine_ops operations {
    .size = sizeof(lkd_engine_ops),
    .get_regs = getRegs,
    .set_regs = [](lkd_task* task, const lkd_regs* in) {
        if (task != lkd_current())
            return -LX_ESRCH;
        auto& regs = threadFor(task).regs;
        regs.pc = in->rip;
        regs.sp = in->rsp;
        regs.tls = in->fs_base;
        regs.x[0] = in->rax;
        return 0;
    },
    .get_fp = [](lkd_task*, int, void*, size_t*) { return -LX_EINVAL; },
    .set_fp = [](lkd_task*, int, const void*, size_t) { return -LX_EINVAL; },
    .kick = kick,
    .spawn_thread = spawnThread,
    .invalidate_code = invalidateCode,
    .frame_build = [](lkd_task* task, const lkd_delivery* action) {
        return deliver(threadFor(task).regs, *action);
    },
    .frame_restore = [](lkd_task* task, uint64_t* mask, lx_stack_t* stack) {
        return restore(threadFor(task).regs, *mask, *stack);
    },
    .exec_image = executeImage,
    .fork_prepare = [](lkd_task*) { execution.lock(); },
    .fork_parent = [](lkd_task*, pid_t) { execution.unlock(); },
    .fork_child = [](lkd_task*) {
        if (!startSupervisor(leader))
            _exit(70);
        new (&execution) std::mutex;
        machine = std::make_unique<Machine>();
    },
};

bool changesMappings(uint64_t nr)
{
    switch (nr) {
    case LKD_NR_mmap:
    case LKD_NR_munmap:
    case LKD_NR_madvise:
    case LKD_NR_mprotect:
    case LKD_NR_pkey_mprotect:
    case LKD_NR_brk:
    case LKD_NR_mremap:
    case LKD_NR_shmat:
    case LKD_NR_shmdt:
        return true;
    default:
        return false;
    }
}

bool systemCall(Thread& thread)
{
    auto& regs = thread.regs;
    const auto number = regs.x[8];
    int64_t result = 0;
    if (ready_seccomp_check(thread.task, number, regs.pc, regs.x.data(), &result)) {
        regs.x[0] = result;
        return true;
    }
    lkd_sysreq request { ready_lkd_syscall_number(number) };
    std::copy_n(regs.x.begin(), 6, request.a);
    if (verbose)
        fprintf(stderr, "A64 %d svc=%llu nr=%llu\n", lkd_task_tid(thread.task), number, request.nr);
    std::unique_lock lock(execution, std::defer_lock);
    if (changesMappings(request.nr))
        lock.lock();
    const auto disp = lkd_syscall(thread.task, &request, &result);
    switch (disp) {
    case LKD_RETURN:
        regs.x[0] = result;
        break;
    case LKD_RESTART:
        if (result == LKD_NR_restart_syscall)
            regs.x[8] = 128;
        regs.pc -= 4;
        break;
    case LKD_CONTEXT_REPLACED:
        break;
    case LKD_EXIT_GROUP:
    case LKD_EXIT_THREAD:
        return false;
    }
    return true;
}

void describe(lkd_task* task, uint64_t addr)
{
    uint64_t start, end, offset;
    uint32_t prot;
    char name[256];
    if (!fexdarwin_lkd_vma_describe(task, addr, &start, &end, &prot, &offset, name, sizeof(name)))
        fprintf(stderr, "  %#llx %s+%#llx prot=%u\n", addr, name, addr - start + offset, prot);
}

void run(Thread& thread)
{
    bool active = true;
    while (active) {
        Event event;
        {
            std::lock_guard lock(execution);
            event = machine->run(thread.regs);
        }
        if (event.kind == Event::Kind::Syscall) {
            active = systemCall(thread);
        } else if (event.kind == Event::Kind::Fault) {
            if (event.signal == LX_SIGILL || event.signal == LX_SIGTRAP)
                thread.regs.pc = event.address;
            if (verbose) {
                fprintf(stderr, "Ready LKD ARM64: signal=%d pc=%#llx address=%#llx\n",
                        event.signal, thread.regs.pc, event.address);
                describe(thread.task, thread.regs.pc);
                describe(thread.task, thread.regs.x[30]);
                describe(thread.task, event.address);
            }
            lkd_fault(thread.task, event.signal, event.code, event.address, 0, 0);
        }
        while (active && lkd_signal_pending(thread.task)) {
            int result = lkd_signal_next(thread.task);
            if (result <= 0) {
                active = !result;
                break;
            }
        }
    }
    int status = 0;
    if (lkd_task_release(thread.task, &status))
        _exit(status);
}

bool guestDirectory(const char* path, char (&canonical)[PATH_MAX])
{
    struct stat s;
    return path && path[0] == '/' && realpath(path, canonical) && strcmp(canonical, "/") &&
        !stat(canonical, &s) && S_ISDIR(s.st_mode);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3 || argv[1][0] != '/' || argv[2][0] != '/') {
        fprintf(stderr, "Usage: ready-lkd-arm64 ROOTFS /guest/executable [arguments ...]\n");
        return 64;
    }
    verbose = getenv("READY_ARM_TRACE") != nullptr;
    signal(SIGPIPE, SIG_IGN);
    leader = getpid();
    if (!startSupervisor(getppid()))
        return 70;
    char root[PATH_MAX];
    if (!guestDirectory(argv[1], root))
        return 66;
    lkd_config config {
        .size = sizeof(config),
        .guest_root = root,
        .guest_window_bytes = guestSize,
        .guest_window_base = 8ULL << 40,
    };
    if (lkd_init_config(&config) || lkd_init(&operations) || !lkd_guest_base ||
        fexdarwin_lkd_window_size() != guestSize)
        return 70;
    fexdarwin_lkd_root_ro(1);
    LkdStackTop = guestSize - (64ULL << 20);
    const char* environment[] = {"PATH=/usr/bin:/bin", "HOME=/tmp", "LANG=C", "TMPDIR=/tmp", nullptr};
    LkdLoadRequest request;
    request.GuestPath = argv[2];
    std::vector<const char*> args;
    for (int i = 2; i < argc; ++i) {
        request.Argv.emplace_back(argv[i]);
        args.push_back(argv[i]);
    }
    args.push_back(nullptr);
    for (const char* value : environment)
        if (value) request.Envp.emplace_back(value);
    Thread mainThread {};
    lkd_main_spec spec {
        .size = sizeof(spec),
        .exe_path = argv[2],
        .argv = args.data(),
        .envp = environment,
        .cwd = "/",
        .engine_data = &mainThread,
    };
    mainThread.task = lkd_task_create_main(&spec);
    if (!mainThread.task)
        return 70;
    lkd_set_current(mainThread.task);
    if (fexdarwin_lkd_install_stdio(mainThread.task))
        return 70;
    if (!loadProgram(mainThread.task, request, mainThread.regs))
        return 126;
    machine = std::make_unique<Machine>();
    run(mainThread);
    pthread_exit(nullptr);
}

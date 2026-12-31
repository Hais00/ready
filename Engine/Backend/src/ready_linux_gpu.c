/* SPDX-License-Identifier: MIT */
#include "ready_linux_gpu.h"
#include "ready_dma_policy.h"
#include "ready_driver_memory.h"
#include "ready_host_format.h"
#include "ReadyDeviceAccess.h"
#include "lkl_openpci_bridge.h"
#include "lkl_firmware_stage.h"
#include "ReadyTelemetry.h"
#include "ready_gpu_tuning.h"
#include "ready_gpu_sensors.h"
#include <math.h>
#include <lkl/linux/kdev_t.h>
#include <lkl/linux/stat.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <pthread.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <mach/semaphore.h>
#include <mach/mach_vm.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <mach-o/loader.h>
#include <lkl/linux/fcntl.h>

extern int lkl_host_execmem_reserve_near(void);
extern void ready_lkl_install_host_tls(struct lkl_host_operations *operations);
extern void ready_lkl_quiesce_host_tasks(void);
extern int lkl_darwin_mmu_reserve(void *base, size_t length);
/* Linux user window of this LKL build (CONFIG_LKL_TASK_UNMAPPED_BASE up to the
 * kernel's memory start). Reserved so the host never places mappings there. */
#ifndef READY_LKL_USER_BASE
#define READY_LKL_USER_BASE UINT64_C(0x7000000000)
#endif
#ifndef READY_LKL_KERNEL_BASE
#define READY_LKL_KERNEL_BASE UINT64_C(0x7080000000)
#endif
/* Kernel virtual span reserved above Linux RAM (vmalloc, ioremap, modules). */
#ifndef READY_LKL_VMALLOC_RESERVE
#define READY_LKL_VMALLOC_RESERVE ((size_t)64 << 30)
#endif
extern void lkl_host_execmem_release_arena(void);
extern int lkl_host_shmem_fd(void);
extern int lkl_host_shmem_move(int minimum);
/* For hosts that close descriptors on behalf of foreign code (Ready's Wine
 * launcher): true for descriptors this subsystem owns and that must stay
 * open while Linux runs. */
__attribute__((visibility("default"))) bool ready_linux_gpu_protected_fd_v1(int fd);
bool ready_linux_gpu_protected_fd_v1(int fd)
{
    return fd >= 0 && fd == lkl_host_shmem_fd();
}
extern void lkl_host_vmap_release_all(void);
extern int32_t openpci_direct_bar_sign(const char *key_path, uint64_t domain,
                                      const uint64_t challenge[3], uint64_t signature[8]);
#define DIRECT_BAR_AUTHORIZE_DOMAIN UINT64_C(0x4f504155544833)
#define DIRECT_BAR_RETIRE_DOMAIN UINT64_C(0x4f504155544834)

struct ready_linux_gpu {
    opci_device *device;
    uint64_t challenge[3];
    lkl_openpci_bridge bridge;
    bool bridge_installed, lkl_initialized, execmem;
    char command_line[512];
    const ready_linux_module *modules;
    size_t loaded_modules;
    uint16_t vendor, device_id;
};

#include <mach/mach_time.h>
static double ready_elapsed_ms(uint64_t start)
{
    static mach_timebase_info_data_t base;
    if (!base.denom) (void)mach_timebase_info(&base);
    return (double)(mach_absolute_time() - start) * base.numer / base.denom / 1e6;
}

/* Messages of the release paths: formatted on the stack and written with
 * write(2). Those paths run while other threads may have been ended at any
 * point (holding stdio's or the allocator's lock), and in signal handlers. */
static void rescue_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void rescue_log(const char *format, ...)
{
    /* The host's formatter: the kernel's vsnprintf (the one a plain call binds to in this image)
     * warns through printk on a conversion it lacks (%f), and the release must not enter a Linux
     * that a dead thread may have left wedged: it never came back from there. */
    char text[768];
    va_list arguments;
    va_start(arguments, format);
    const int length = ready_host_vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (length > 0) (void)write(2, text, (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1);
}

/* --- crash rescue ----------------------------------------------------------
 * OpenPCI quarantines a device whose owner dies with BARs exported, and only a
 * power cycle clears that. When this process takes a fatal signal, a thread
 * prepared at start retires the BAR export and resets the function (FLR)
 * before the process ends. The signal handler only uses Mach semaphores. */
static struct {
    ready_linux_gpu *gpu;
    semaphore_t request, done;
    pthread_t thread;
    atomic_int fired;
    /* 0: no release yet, 1: a thread is releasing the device, 2: finished
     * (status holds the result). */
    atomic_int phase;
    atomic_int status;
    /* The release belongs to the process's own exit: a thread that faults
     * meanwhile must leave ending the process to the exiting thread. */
    atomic_bool ending;
    pthread_t owner;              /* the exiting thread, valid while ending */
    struct sigaction previous[32];
} rescue;
/* Set by Linux's panic while the device is owned (see rescue_aware_panic); the threads that asked
 * for the emergency release so far. */
static atomic_bool linux_dead;
static atomic_int release_callers;

/* A release that another thread already started must be allowed to finish:
 * ending the process under it leaves the device owned (OpenPCI quarantines
 * it). Async-signal-safe. Returns once the release is over (or after 40 s). */
static void rescue_wait_finished(void)
{
    for (unsigned waited = 0; atomic_load(&rescue.phase) != 2 && waited < 40000; ++waited) (void)usleep(1000);
}
/* For a thread that faulted while the process's own exit releases the
 * device: wait, then sleep until the exiting thread ends the process. */
static void rescue_yield_to_owner(void)
{
    rescue_wait_finished();
    while (atomic_load(&rescue.ending)) (void)pause();
}
/* SIGINT/SIGTERM too: a stuck standalone probe ended by its timeout must
 * release the device (Wine installs its own handlers for these later). */
static const int rescue_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS, SIGINT, SIGTERM};

static int emergency_release(ready_linux_gpu *gpu);
static void *rescue_main(void *unused)
{
    (void)unused;
    while (semaphore_wait(rescue.request) != KERN_SUCCESS) {}
    atomic_store(&rescue.phase, 1);
    int status = rescue.gpu ? emergency_release(rescue.gpu) : 0;
    atomic_store(&rescue.status, status);
    atomic_store(&rescue.phase, 2);
    rescue_log("READY_LINUX_GPU crash_rescue released=%d\n", status == 0);
    (void)semaphore_signal(rescue.done);
    return NULL;
}
/* Text addresses of the loaded Linux modules (crash reports name them). */
static struct { const char *name; uintptr_t text; } module_texts[8];
static unsigned module_text_count;
static void rescue_describe(char *line, size_t size, const char *what, uintptr_t address)
{
    const char *best = NULL;
    uintptr_t base = 0;
    for (unsigned i = 0; i < module_text_count; ++i)
        if (address >= module_texts[i].text && module_texts[i].text >= base) { best = module_texts[i].name; base = module_texts[i].text; }
    Dl_info host = {0};
    if (dladdr((void *)address, &host) && host.dli_fname) {
        const char *slash = strrchr(host.dli_fname, '/');
        ready_host_snprintf(line, size, " %s=%#lx(%s:%s+%#lx)", what, (unsigned long)address, slash ? slash + 1 : host.dli_fname,
                            host.dli_sname ? host.dli_sname : "?",
                            (unsigned long)(address - (uintptr_t)(host.dli_sname ? host.dli_saddr : host.dli_fbase)));
    } else if (best) {
        ready_host_snprintf(line, size, " %s=%#lx(%s.text+%#lx)", what, (unsigned long)address, best, (unsigned long)(address - base));
    } else {
        ready_host_snprintf(line, size, " %s=%#lx", what, (unsigned long)address);
    }
}
static void rescue_report(int signal, siginfo_t *info, ucontext_t *uc)
{
    char text[2048];
    size_t used = (size_t)ready_host_snprintf(text, sizeof(text), "READY_LINUX_GPU crash signal=%d addr=%p", signal,
                                              info ? info->si_addr : NULL);
    if (uc && uc->uc_mcontext) {
        uintptr_t pc = uc->uc_mcontext->__ss.__pc, lr = uc->uc_mcontext->__ss.__lr, fp = uc->uc_mcontext->__ss.__fp;
        rescue_describe(text + used, sizeof(text) - used, "pc", pc); used = strlen(text);
        rescue_describe(text + used, sizeof(text) - used, "lr", lr); used = strlen(text);
        for (int depth = 0; depth < 16 && fp && !(fp & 15) && used < sizeof(text) - 128; ++depth) {
            uintptr_t frame[2];
            vm_size_t got = 0;
            if (vm_read_overwrite(mach_task_self(), fp, sizeof(frame), (vm_address_t)frame, &got) != KERN_SUCCESS ||
                got != sizeof(frame)) break;
            rescue_describe(text + used, sizeof(text) - used, "ret", frame[1]); used = strlen(text);
            if (frame[0] <= fp) break;
            fp = frame[0];
        }
    }
    used = strlen(text);
    if (used < sizeof(text) - 1) { text[used++] = '\n'; text[used] = 0; }
    (void)write(2, text, used);
}
/* Linux modules are kernel code: built to run at EL1, where the CPU's ID
 * registers are readable. Here that code runs unprivileged, so those
 * accesses trap; complete them as the kernel's own CPU would, from the same
 * host CPU description LKL's arch code uses (lkl_host_cpu.c). This is what
 * lets a vendor's prebuilt module core (NVIDIA's nv-kernel.o_binary reads
 * MIDR_EL1 and the cache geometry inline) run unmodified. Any other
 * register stays a fault and is reported. */
extern int lkl_host_execmem_contains(unsigned long address);
extern uint32_t lkl_host_cpu_midr(void);
extern void lkl_host_cpu_cache_select(uint32_t selection);
extern uint32_t lkl_host_cpu_ccsidr(void);
bool ready_linux_kernel_sysreg_access(int signal, ucontext_t *uc);   /* also called from the ELF signal dispatch */
bool ready_linux_kernel_sysreg_access(int signal, ucontext_t *uc)
{
    if (signal != SIGILL || !uc || !uc->uc_mcontext) return false;
    const uintptr_t pc = uc->uc_mcontext->__ss.__pc;
    if ((pc & 3) || !lkl_host_execmem_contains(pc)) return false;
    uint32_t instruction;
    memcpy(&instruction, (const void *)pc, sizeof(instruction));
    const unsigned rt = instruction & 0x1f;
    uint64_t value = rt < 29 ? uc->uc_mcontext->__ss.__x[rt] : rt == 29 ? uc->uc_mcontext->__ss.__fp
                   : rt == 30 ? uc->uc_mcontext->__ss.__lr : 0;
    bool write_back = false;
    switch (instruction & ~UINT32_C(0x1f)) {
    case UINT32_C(0xd5380000): value = lkl_host_cpu_midr(); write_back = true; break;      /* mrs Xt, MIDR_EL1 */
    case UINT32_C(0xd5390000): value = lkl_host_cpu_ccsidr(); write_back = true; break;    /* mrs Xt, CCSIDR_EL1 */
    case UINT32_C(0xd51a0000): lkl_host_cpu_cache_select((uint32_t)value); break;          /* msr CSSELR_EL1, Xt */
    default: return false;
    }
    if (write_back) {
        if (rt < 29) uc->uc_mcontext->__ss.__x[rt] = value;
        else if (rt == 29) uc->uc_mcontext->__ss.__fp = value;
        else if (rt == 30) uc->uc_mcontext->__ss.__lr = value;
    }
    uc->uc_mcontext->__ss.__pc = pc + 4;
    return true;
}
static void rescue_handler(int signal, siginfo_t *info, void *context)
{
    if (ready_linux_kernel_sysreg_access(signal, context)) return;
    if (!atomic_load(&rescue.fired)) rescue_report(signal, info, context);
    if (!atomic_exchange(&rescue.fired, 1)) {
        (void)semaphore_signal(rescue.request);
        /* Orderly halt (up to 8 s), interrupt retirement (up to 5 s) and
         * the release itself must all fit before the signal is re-raised. */
        mach_timespec_t limit = {40, 0};
        (void)semaphore_timedwait(rescue.done, limit);
    } else {
        /* A signal that lands on the exiting thread itself while it releases
         * the device (a termination request arriving late): let it finish. */
        if (atomic_load(&rescue.ending) && pthread_equal(pthread_self(), rescue.owner)) return;
        /* The device is already being released (the process is exiting, or
         * another thread crashed first): Linux code faulting now, e.g. an
         * interrupt handler on a BAR that just went away, is expected. */
        rescue_yield_to_owner();
    }
    (void)sigaction(signal, &rescue.previous[signal], NULL);
    (void)raise(signal);
}
/* For hosts that install their own handlers for synchronous signals after
 * the GPU stack is up (Wine does): a fault, trap or illegal instruction in
 * Linux code (the kernel and its modules) must reach the rescue, not the
 * host's handler, which may not even run on these threads (an LKL timer or
 * interrupt thread has no Wine thread state, and Wine's handler then faults
 * itself until the stack is gone). Called by the host's handlers once their
 * own emulations have declined the signal. Returns false when the signal is
 * not from Linux code; otherwise the device is released and the signal is
 * delivered again with the default action (the process ends, reported). */
/* This image's own text, found once outside signal context: the crash entry
 * below runs in the host's signal handlers for every synchronous signal of
 * the process (an emulator's write/execute page flips arrive by the thousand
 * per second), where dladdr is neither async-signal-safe nor cheap. */
static uintptr_t self_text_start, self_text_end;
static void self_text_find(void)
{
    Dl_info here = {0};
    if (self_text_end || !dladdr((const void *)&self_text_find, &here) || !here.dli_fbase) return;
    const struct mach_header_64 *header = here.dli_fbase;
    if (header->magic != MH_MAGIC_64) return;
    const struct load_command *command = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i, command = (const void *)((const char *)command + command->cmdsize)) {
        if (command->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *segment = (const void *)command;
        if (strcmp(segment->segname, "__TEXT") != 0) continue;
        self_text_start = (uintptr_t)header;
        self_text_end = self_text_start + segment->vmsize;
        return;
    }
}
__attribute__((visibility("default"))) bool ready_linux_gpu_crash_v1(int signal, siginfo_t *info, void *context);
bool ready_linux_gpu_crash_v1(int signal, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    if (!uc || !uc->uc_mcontext || !rescue.gpu) return false;
    const uintptr_t pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
    bool linux_code = lkl_host_execmem_contains(pc);
    if (!linux_code) {
        /* This image also holds host code that runs for the ELF libraries on
         * the application's threads; a fault there on the application's own
         * memory (a write-watched page, a guard page) is Wine's to handle.
         * Only those on Linux's memory, or on page zero, are crashes. */
        linux_code = self_text_end && pc >= self_text_start && pc < self_text_end;
        if (linux_code && (signal == SIGSEGV || signal == SIGBUS)) {
            const uint64_t address = (uint64_t)(uintptr_t)(info ? info->si_addr : NULL);
            linux_code = address < 0x10000 || (address >= READY_LKL_USER_BASE && address < UINT64_C(0x8180000000));
        }
    }
    if (!linux_code) return false;
    rescue_handler(signal, info, context);
    return true;
}
/* A termination request (SIGTERM) must release the device before the process
 * ends, also when no thread can take the signal: its handler only runs on a
 * thread that returns to user mode with the signal unblocked, and a process
 * being torn down may have none left (threads ended, or waiting in the driver
 * of a lost device). A kqueue reports the signal when it is posted to the
 * process, whatever happens to its delivery. */
/* Termination requested while the process does not end by itself: which
 * threads are still there and where they are (names, pc, frames), so the
 * cause can be found. No dyld or libc lookups (a thread that was stopped may
 * hold their locks): frames are attributed to images through dyld's image
 * list read directly from memory, as image+offset for offline symbolization. */
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
static const char *image_of(uint64_t pc, uint64_t *offset)
{
    struct task_dyld_info dyld = {0};
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&dyld, &count) != KERN_SUCCESS) return NULL;
    const struct dyld_all_image_infos *all = (const void *)(uintptr_t)dyld.all_image_info_addr;
    const char *best = NULL;
    uint64_t best_base = 0;
    for (uint32_t i = 0; all && i < all->infoArrayCount; ++i) {
        const struct mach_header_64 *header = (const void *)all->infoArray[i].imageLoadAddress;
        const uint64_t base = (uint64_t)(uintptr_t)header;
        if (!header || base > pc || base < best_base || header->magic != MH_MAGIC_64) continue;
        const struct load_command *command = (const void *)(header + 1);
        uint64_t size = 0;
        for (uint32_t c = 0; c < header->ncmds && c < 256; ++c, command = (const void *)((const char *)command + command->cmdsize)) {
            if (command->cmd != LC_SEGMENT_64) continue;
            const struct segment_command_64 *segment = (const void *)command;
            if (!strcmp(segment->segname, "__TEXT")) { size = segment->vmsize; break; }
        }
        if (pc - base >= size) continue;
        best = all->infoArray[i].imageFilePath;
        best_base = base;
    }
    if (best) { *offset = pc - best_base; const char *slash = strrchr(best, '/'); return slash ? slash + 1 : best; }
    return NULL;
}
static void dump_threads(const char *why)
{
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) return;
    const thread_t self = mach_thread_self();
    rescue_log("READY_THREADS %s: %u threads\n", why, count);
    /* First the state of every thread, which does not stop it: reading the
     * registers of a thread waits until it can be stopped, so a thread stuck in
     * an uninterruptible kernel wait would hang the dump. */
    bool stuck[512] = {false};
    for (mach_msg_type_number_t i = 0; i < count && i < 512; ++i) {
        struct thread_basic_info basic = {0};
        mach_msg_type_number_t basic_count = THREAD_BASIC_INFO_COUNT;
        struct thread_identifier_info ident = {0};
        mach_msg_type_number_t ident_count = THREAD_IDENTIFIER_INFO_COUNT;
        struct thread_extended_info extended = {0};
        mach_msg_type_number_t extended_count = THREAD_EXTENDED_INFO_COUNT;
        (void)thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &ident_count);
        (void)thread_info(threads[i], THREAD_EXTENDED_INFO, (thread_info_t)&extended, &extended_count);
        if (thread_info(threads[i], THREAD_BASIC_INFO, (thread_info_t)&basic, &basic_count) != KERN_SUCCESS) continue;
        stuck[i] = basic.run_state == TH_STATE_UNINTERRUPTIBLE || basic.run_state == TH_STATE_STOPPED;
        rescue_log("READY_THREADS state #%u tid=%llu name=\"%.40s\" run_state=%d flags=0x%x suspend=%d sleep_s=%d "
                   "cpu_s=%d.%06d dispatch_qaddr=%#llx%s\n", i, (unsigned long long)ident.thread_id, extended.pth_name,
                   basic.run_state, basic.flags, basic.suspend_count, basic.sleep_time,
                   basic.user_time.seconds + basic.system_time.seconds, basic.user_time.microseconds,
                   (unsigned long long)ident.dispatch_qaddr, stuck[i] ? "  <-- uninterruptible/stopped" : "");
    }
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        if (i < 512 && stuck[i]) { (void)mach_port_deallocate(mach_task_self(), threads[i]); continue; }
        char name[64] = {0}, line[1600];
        struct thread_identifier_info ident = {0};
        mach_msg_type_number_t ident_count = THREAD_IDENTIFIER_INFO_COUNT;
        (void)thread_info(threads[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &ident_count);
        struct thread_extended_info extended = {0};
        mach_msg_type_number_t extended_count = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(threads[i], THREAD_EXTENDED_INFO, (thread_info_t)&extended, &extended_count) == KERN_SUCCESS)
            memcpy(name, extended.pth_name, sizeof(name) - 1);
        arm_thread_state64_t state;
        mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
        if (threads[i] == self ||
            thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&state, &state_count) != KERN_SUCCESS) {
            (void)mach_port_deallocate(mach_task_self(), threads[i]);
            continue;
        }
        size_t at = (size_t)ready_host_snprintf(line, sizeof(line), "READY_THREADS #%u tid=%llu \"%s\" run_state=%d", i,
                                                 (unsigned long long)ident.thread_id, name, extended.pth_run_state);
        uint64_t frames[16] = {arm_thread_state64_get_pc(state), arm_thread_state64_get_lr(state)};
        unsigned n = 2;
        uint64_t fp = arm_thread_state64_get_fp(state);
        for (; n < 16 && fp && !(fp & 7); ++n) {
            uint64_t pair[2] = {0, 0};
            vm_size_t got = 0;
            if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof(pair), (vm_address_t)pair, &got) != KERN_SUCCESS)
                break;
            frames[n] = pair[1];
            if (pair[0] <= fp) { ++n; break; }
            fp = pair[0];
        }
        for (unsigned k = 0; k < n && at < sizeof(line) - 96; ++k) {
            uint64_t offset = 0;
            const uint64_t pc = frames[k] & 0x0000ffffffffffffull;
            const char *image = image_of(pc, &offset);
            if (image) at += (size_t)ready_host_snprintf(line + at, sizeof(line) - at, " %s+%#llx", image, (unsigned long long)offset);
            else at += (size_t)ready_host_snprintf(line + at, sizeof(line) - at, " %#llx", (unsigned long long)pc);
        }
        if (at < sizeof(line) - 1) line[at++] = '\n';
        (void)write(2, line, at);
        (void)mach_port_deallocate(mach_task_self(), threads[i]);
    }
    (void)mach_port_deallocate(mach_task_self(), self);
    (void)vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads));
}

/* A host that ends its own programs on SIGTERM and then releases the card with the full proof
 * (ReadyGPUOwner --service) gives that release this long before the emergency one. The signal
 * reaches both, the host's handler and this watcher: without the wait the emergency release ran
 * under a live game and the next session on a Vega got no interrupt at all. */
static _Atomic unsigned termination_grace_ms;
__attribute__((visibility("default"))) void ready_linux_gpu_termination_grace_v1(unsigned milliseconds);
void ready_linux_gpu_termination_grace_v1(unsigned milliseconds) { atomic_store(&termination_grace_ms, milliseconds); }

static void *rescue_watch_main(void *unused)
{
    (void)unused;
    pthread_setname_np("ready.linux.termwatch");
    const int queue = kqueue();
    struct kevent change;
    EV_SET(&change, SIGTERM, EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    if (queue < 0 || kevent(queue, &change, 1, NULL, 0, NULL) != 0) return NULL;
    for (;;) {
        struct kevent event;
        if (kevent(queue, NULL, 0, &event, 1, NULL) < 1) continue;
        ready_linux_gpu *gpu = rescue.gpu;
        if (!gpu || atomic_load(&rescue.ending)) continue;   /* nothing owned, or the exit already releases it */
        const unsigned grace = atomic_load(&termination_grace_ms);
        if (grace) {
            rescue_log("READY_LINUX_GPU termination requested (SIGTERM): the host ends its programs, up to %u ms\n", grace);
            for (unsigned waited = 0; waited < grace && rescue.gpu && !atomic_load(&rescue.ending); waited += 50)
                (void)usleep(50000);
            /* Its own release has begun (shutdown_gpu disarms first): it ends the process. */
            if (!rescue.gpu || atomic_load(&rescue.ending)) continue;
        }
        rescue_log("READY_LINUX_GPU termination requested (SIGTERM): releasing the device\n");
        if (!atomic_exchange(&rescue.fired, 1)) {
            atomic_store(&rescue.phase, 1);
            const int status = emergency_release(gpu);
            atomic_store(&rescue.status, status);
            atomic_store(&rescue.phase, 2);
            rescue_log("READY_LINUX_GPU termination release released=%d\n", status == 0);
        } else {
            rescue_wait_finished();
        }
        if (atomic_load(&rescue.ending)) continue;
        dump_threads("termination requested, process not ending by itself");
        /* End as the signal would have: default action, then by hand. */
        struct sigaction standard = {0};
        standard.sa_handler = SIG_DFL;
        (void)sigaction(SIGTERM, &standard, NULL);
        (void)kill(getpid(), SIGTERM);
        (void)usleep(2000000);
        _exit(128 + SIGTERM);
    }
    return NULL;
}

static void rescue_arm(ready_linux_gpu *gpu)
{
    self_text_find();
    rescue.gpu = gpu;
    if (rescue.thread) return;
    if (semaphore_create(mach_task_self(), &rescue.request, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS ||
        semaphore_create(mach_task_self(), &rescue.done, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS ||
        pthread_create(&rescue.thread, NULL, rescue_main, NULL) != 0) {
        fprintf(stderr, "READY_LINUX_GPU crash_rescue unavailable\n");
        return;
    }
    {
        pthread_t watcher;
        if (pthread_create(&watcher, NULL, rescue_watch_main, NULL) == 0) (void)pthread_detach(watcher);
    }
    struct sigaction action = {0};
    action.sa_sigaction = rescue_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    /* A host that ends its own programs on SIGTERM (a termination grace is set) keeps its handler
     * for the termination requests: taking them here turned every stop of a game into an emergency
     * release under live clients. The watcher above still releases after the grace. */
    const bool host_terminates = atomic_load(&termination_grace_ms) != 0;
    for (size_t i = 0; i < sizeof(rescue_signals) / sizeof(rescue_signals[0]); ++i) {
        if (host_terminates && (rescue_signals[i] == SIGTERM || rescue_signals[i] == SIGINT)) continue;
        (void)sigaction(rescue_signals[i], &action, &rescue.previous[rescue_signals[i]]);
    }
}
static void rescue_disarm(void) { rescue.gpu = NULL; }
static int emergency_release(ready_linux_gpu *gpu);
/* For a host whose process is ending with the device still owned (e.g. Wine
 * exiting with live Vulkan objects): skip Linux, retire the BAR export, FLR. */
__attribute__((visibility("default"))) int ready_linux_gpu_emergency_release_v1(void);
static void (*emergency_hook)(void);
void ready_linux_gpu_set_emergency_hook(void (*hook)(void)) { emergency_hook = hook; }
int ready_linux_gpu_emergency_release_v1(void)
{
    if (emergency_hook) emergency_hook();
    ready_linux_gpu *gpu = rescue.gpu;
    if (!gpu) return -1;
    atomic_fetch_add(&release_callers, 1);
    if (atomic_exchange(&rescue.fired, 1)) {
        /* Already released, or being released by a crashing thread's rescue:
         * answer with that release's result once it is over. */
        rescue_wait_finished();
        return atomic_load(&rescue.phase) == 2 ? atomic_load(&rescue.status) : -1;
    }
    rescue.owner = pthread_self();
    atomic_store(&rescue.ending, true);
    atomic_store(&rescue.phase, 1);
    const uint64_t start = mach_absolute_time();
    const int status = emergency_release(gpu);
    atomic_store(&rescue.status, status);
    atomic_store(&rescue.phase, 2);
    rescue_log("READY_LINUX_GPU exit_release released=%d ms=%.1f\n", status == 0, ready_elapsed_ms(start));
    return status;
}

/* --- faults on Linux user mappings -----------------------------------------
 * Linux userspace (the Vulkan ICD) runs as host code. Mappings whose pages
 * the kernel inserts only on fault (TTM buffer objects, shmem GEM objects)
 * have no host pages until then, so the host faults first: resolve the
 * fault in the kernel (LKL_SYSCALL_USER_FAULT) and retry the instruction.
 * Faults anywhere else go to the previous handler (the crash rescue). */
#define LKL_SYSCALL_USER_FAULT (-0x4c4b46)
static struct sigaction fault_previous[32];
static bool fault_installed;
static _Thread_local uintptr_t fault_last;
static _Thread_local unsigned fault_repeats;
/* Exported for hosts that own the process's fault handlers (Ready's Wine
 * launcher chains Wine's): true when the fault was a Linux-user page fault
 * or a Device-memory alignment fault and has been resolved. */
__attribute__((visibility("default"))) bool ready_linux_gpu_user_fault_v1(int signal, siginfo_t *info, void *context);
int linux_elf_lkl_mapping_contains(uintptr_t address); /* nvml_elf_probe.c, signal-safe */
static void user_fault_report(const char *what, uintptr_t address, const ucontext_t *uc, long result)
{
    mach_vm_address_t region = address;
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t basic;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    int protection = -1;
    if (mach_vm_region(mach_task_self(), &region, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&basic,
                       &count, &object) == KERN_SUCCESS && region <= address)
        protection = basic.protection;
    char line[320];
    const int length = ready_host_snprintf(
        line, sizeof(line),
        "READY_LINUX_GPU user_fault_%s addr=0x%llx pc=0x%llx esr=0x%x lkl=%ld repeats=%u host_prot=%d "
        "region=0x%llx+0x%llx\n",
        what, (unsigned long long)address,
        (unsigned long long)(uc && uc->uc_mcontext ? uc->uc_mcontext->__ss.__pc : 0),
        uc && uc->uc_mcontext ? uc->uc_mcontext->__es.__esr : 0, result, fault_repeats, protection,
        (unsigned long long)region, (unsigned long long)size);
    if (length > 0) (void)write(2, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}

/* A Linux user page that the kernel cannot (or did not) map is fatal for the
 * Vulkan ICD. Handing it to the host's next handler is not safe: Wine resumes
 * the instruction and the thread faults forever with the device owned, so
 * the process can only be killed and OpenPCI quarantines the device. Release
 * the device through the crash rescue and end the process here instead. */
static __attribute__((noreturn)) void user_fault_fatal(void)
{
    if (rescue.gpu && rescue.thread) {
        if (!atomic_exchange(&rescue.fired, 1)) {
            (void)semaphore_signal(rescue.request);
            mach_timespec_t limit = {40, 0};
            (void)semaphore_timedwait(rescue.done, limit);
        } else {
            rescue_yield_to_owner();
        }
    }
    static const char message[] = "READY_LINUX_GPU user_fault_fatal exiting\n";
    (void)write(2, message, sizeof(message) - 1);
    _exit(70);
}

/* The mask restored when the handler returns must never block the fault
 * signals: XNU leaves a fault signal that is blocked pending and resumes the
 * instruction, so the thread would spin on it forever with nothing handling
 * it (seen in Wine runs: a RADV thread resumed with SIGBUS blocked). */
static _Thread_local bool mask_reported;
static bool user_fault_resolved(ucontext_t *uc)
{
    if (uc) {
        if (!mask_reported && (sigismember(&uc->uc_sigmask, SIGBUS) == 1 ||
                               sigismember(&uc->uc_sigmask, SIGSEGV) == 1)) {
            mask_reported = true;
            char line[160];
            const int length = ready_host_snprintf(line, sizeof(line),
                "READY_LINUX_GPU user_fault_mask interrupted_mask=0x%x pc=0x%llx (fault signals unblocked)\n",
                (unsigned)uc->uc_sigmask, (unsigned long long)uc->uc_mcontext->__ss.__pc);
            if (length > 0) (void)write(2, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
        }
        (void)sigdelset(&uc->uc_sigmask, SIGBUS);
        (void)sigdelset(&uc->uc_sigmask, SIGSEGV);
    }
    return true;
}

bool ready_linux_gpu_user_fault_v1(int signal, siginfo_t *info, void *context)
{
    (void)signal;
    /* Unaligned accesses to Device memory (BAR apertures such as AMD's
     * CPU-visible VRAM): completed with aligned pieces, as Linux's
     * Normal-NC mapping would allow. */
    if (ready_device_access_fault(info, (ucontext_t *)context)) return user_fault_resolved(context);
    const uintptr_t address = (uintptr_t)info->si_addr;
    /* Linux's user window, and the mappings this process's ELF loader routed to LKL outside
     * it (adopted host reservations: CUDA's address space, where nvidia-uvm maps managed
     * memory and unmaps a page when it migrates it to the card). Both are Linux VMAs of this
     * process's own kernel; anything else goes to the previous handler as before. */
    const bool window = address >= READY_LKL_USER_BASE && address < READY_LKL_KERNEL_BASE;
    if (lkl_is_running() && (window || (address >= 0x10000 && linux_elf_lkl_mapping_contains(address) == 1))) {
        fault_repeats = address == fault_last ? fault_repeats + 1 : 0;
        fault_last = address;
        const ucontext_t *uc = context;
        const uint32_t esr = uc && uc->uc_mcontext ? uc->uc_mcontext->__es.__esr : 0;
        long params[6] = {(long)address, (long)((esr >> 6) & 1) /* WnR */};
        if (fault_repeats < 4) {
            long result = lkl_syscall(LKL_SYSCALL_USER_FAULT, params);
            /* -EAGAIN: the kernel left no PTE (object busy or not yet
             * CPU-visible). Give it up to ~2 s before declaring it stuck. */
            for (unsigned wait = 0; result == -11 && wait < 200; ++wait) {
                const struct timespec pause = {0, 10 * 1000 * 1000};
                (void)nanosleep(&pause, NULL);
                result = lkl_syscall(LKL_SYSCALL_USER_FAULT, params);
            }
            /* 0: Linux inserted the page now. That is progress, also when
             * the address repeats (a new mapping reusing a freed range). */
            if (result == 0) { fault_repeats = 0; return user_fault_resolved(context); }
            /* 1: Linux had the page and the host mirror was missing; it has
             * been restored. Counted: repeating it means it does not hold. */
            if (result == 1) {
                user_fault_report("restored", address, uc, result);
                return user_fault_resolved(context);
            }
            user_fault_report("failed", address, uc, result);
        } else {
            user_fault_report("stuck", address, uc, 0);
        }
        user_fault_fatal();
    }
    return false;
}

static void user_fault_handler(int signal, siginfo_t *info, void *context)
{
    if (ready_linux_gpu_user_fault_v1(signal, info, context)) return;
    const struct sigaction *previous = &fault_previous[signal];
    if ((previous->sa_flags & SA_SIGINFO) && previous->sa_sigaction) {
        previous->sa_sigaction(signal, info, context);
    } else if (previous->sa_handler == SIG_DFL || previous->sa_handler == SIG_IGN) {
        (void)sigaction(signal, previous, NULL);
        (void)raise(signal);
    } else {
        previous->sa_handler(signal);
    }
}
static void user_fault_install(void)
{
    if (fault_installed) return;
    ready_device_access_init();
    char warm[8]; /* resolve the host formatter now, not inside a handler */
    (void)ready_host_snprintf(warm, sizeof(warm), "%d", 0);
    struct sigaction action = {0};
    action.sa_sigaction = user_fault_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGSEGV, &action, &fault_previous[SIGSEGV]);
    (void)sigaction(SIGBUS, &action, &fault_previous[SIGBUS]);
    fault_installed = true;
}

static void report(opci_device *device, const char *operation, opci_status status)
{
    opci_error error = {0};
    if (device) opci_last_error(device, &error);
    rescue_log("READY_LINUX_GPU_FAIL operation=%s status=%" PRId32 " native=%" PRId32
            " sdk_operation=%s\n", operation, status, error.native_code, error.operation);
}

/* --- firmware requests ------------------------------------------------------
 * The kernel is built with the firmware loader's user-mode fallback: a
 * request it cannot satisfy from /lib/firmware appears as
 * /sys/class/firmware/<name> (with '/' written as '!') until someone writes
 * the bytes to its "data" attribute between "1" and "0" on "loading", or
 * "-1" to refuse. This host thread does that from host directories, as
 * udev's firmware helper does on Linux, so firmware is read only when a
 * driver asks for it. */
static struct {
    pthread_t thread;
    atomic_bool stop;
    bool running;
    const char *const *dirs;
    size_t dir_count;
    unsigned served, refused;
} firmware;

static long sysfs_write_text(const char *path, const char *text)
{
    long fd = lkl_sys_open(path, LKL_O_WRONLY, 0);
    if (fd < 0) return fd;
    long written = lkl_sys_write((unsigned)fd, text, strlen(text));
    (void)lkl_sys_close((unsigned)fd);
    return written;
}

/* For card tuning (ready_gpu_tuning.c, ready_gpu_led.c). */
long ready_linux_sysfs_write(const char *path, const char *text) { return sysfs_write_text(path, text); }
long ready_linux_sysfs_read(const char *path, char *text, size_t size)
{
    long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) { if (size) text[0] = 0; return fd; }
    long bytes = lkl_sys_read((unsigned)fd, text, size - 1);
    (void)lkl_sys_close((unsigned)fd);
    text[bytes > 0 ? bytes : 0] = 0;
    return bytes;
}
long ready_linux_ioctl(long fd, unsigned long request, void *argument)
{
    return lkl_sys_ioctl((unsigned)fd, (unsigned)request, (unsigned long)argument);
}
void ready_linux_close(long fd) { if (fd >= 0) (void)lkl_sys_close((unsigned)fd); }
long ready_linux_open_readonly(const char *path) { return lkl_sys_open(path, LKL_O_RDONLY, 0); }
long ready_linux_open(const char *path) { return lkl_sys_open(path, LKL_O_RDWR, 0); }
/* Positioned read (DisplayPort AUX nodes: the offset is the DPCD address). */
long ready_linux_pread(long fd, void *data, size_t size, long long offset)
{
    const long moved = lkl_sys_lseek((unsigned)fd, offset, 0 /* SEEK_SET */);
    if (moved < 0) return moved;
    return lkl_sys_read((unsigned)fd, data, size);
}
/* /dev/i2c-N (i2c-dev, major 89); devtmpfs usually has it already. */
long ready_linux_i2c_open(unsigned bus)
{
    char node[32];
    ready_host_snprintf(node, sizeof(node), "/dev/i2c-%u", bus);
    long fd = lkl_sys_open(node, LKL_O_RDWR, 0);
    if (fd == -2 /* ENOENT */) {
        (void)lkl_sys_mknod(node, LKL_S_IFCHR | 0600, LKL_MKDEV(89, bus));
        fd = lkl_sys_open(node, LKL_O_RDWR, 0);
    }
    return fd;
}

static void firmware_answer(const char *entry)
{
    char relative[256], loading[320], data[320];
    size_t n = 0;
    for (; entry[n] && n + 1 < sizeof(relative); ++n) relative[n] = entry[n] == '!' ? '/' : entry[n];
    relative[n] = '\0';
    ready_host_snprintf(loading, sizeof(loading), "/sys/class/firmware/%s/loading", entry);
    ready_host_snprintf(data, sizeof(data), "/sys/class/firmware/%s/data", entry);
    FILE *input = NULL;
    char host[1024];
    for (size_t i = 0; i < firmware.dir_count && !input && !strstr(relative, ".."); ++i) {
        ready_host_snprintf(host, sizeof(host), "%s/%s", firmware.dirs[i], relative);
        input = fopen(host, "rb");
    }
    if (!input) {
        (void)sysfs_write_text(loading, "-1");
        ++firmware.refused;
        fprintf(stderr, "READY_LINUX_GPU firmware=%s missing\n", relative);
        return;
    }
    if (sysfs_write_text(loading, "1") < 0) { fclose(input); return; }
    long fd = lkl_sys_open(data, LKL_O_WRONLY, 0);
    unsigned long long total = 0;
    bool ok = fd >= 0;
    static unsigned char buffer[65536];
    size_t count;
    while (ok && (count = fread(buffer, 1, sizeof(buffer), input)) > 0) {
        for (size_t at = 0; ok && at < count;) {
            long written = lkl_sys_write((unsigned)fd, (const char *)buffer + at, count - at);
            if (written <= 0) ok = false;
            else { at += (size_t)written; total += (unsigned long long)written; }
        }
    }
    ok = ok && !ferror(input);
    fclose(input);
    if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
    (void)sysfs_write_text(loading, ok ? "0" : "-1");
    if (ok) ++firmware.served; else ++firmware.refused;
    fprintf(stderr, "READY_LINUX_GPU firmware=%s bytes=%llu from=%s ok=%d\n", relative, total, host, ok);
}

extern int lkl_cpu_get(void);
extern void lkl_cpu_put(void);

/* The existing firmware worker lives from kernel boot through the last
 * driver user. Keep maintenance and Mach queries off the submit and IRQ paths. */
static int memory_pressure(void)
{
    int level = 0;
    size_t size = sizeof(level);
    return sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, NULL, 0) ? 0 : level;
}

static void report_driver_memory(ready_linux_gpu *gpu, int level)
{
    ready_linux_gpu_memory_stats stats;
    if (ready_linux_gpu_memory(gpu, &stats) == 0)
        fprintf(stderr, "READY_DRIVER_DMA pressure=%d linux_free_kib=%llu linux_available_kib=%llu "
                "window_bytes=%llu dynamic_bytes=%llu idle_regions=%llu idle_bytes=%llu "
                "retire_pending=%llu trimmed_regions=%llu trimmed_bytes=%llu\n",
                level, stats.ram_free_kb, stats.ram_available_kb, stats.dma_window_bytes, stats.dma_region_bytes,
                stats.dma_idle_regions, stats.dma_idle_bytes, stats.dma_retire_pending,
                stats.dma_trim_count, stats.dma_trimmed_bytes);
    ready_driver_memory_report();
}

static void *firmware_main(void *context)
{
    ready_linux_gpu *gpu = context;
    const uint64_t interval = UINT64_C(5000000000);
    uint64_t next_sample = 0, next_return = 0;
    int level = 0;
    pthread_setname_np("ready.linux.firmware");
    char buffer[4096];
    while (!atomic_load(&firmware.stop)) {
        long dir = lkl_sys_open("/sys/class/firmware", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
        long count = dir >= 0 ? lkl_sys_getdents64((unsigned)dir, (void *)buffer, sizeof(buffer)) : 0;
        char pending[8][128];
        unsigned found = 0;
        for (long offset = 0; offset < count && found < 8;) {
            uint16_t length;
            memcpy(&length, buffer + offset + 16, 2);
            const char *name = buffer + offset + 19;
            offset += length;
            if (name[0] == '.' || !strcmp(name, "timeout")) continue;
            ready_host_snprintf(pending[found++], sizeof(pending[0]), "%s", name);
        }
        if (dir >= 0) (void)lkl_sys_close((unsigned)dir);
        for (unsigned i = 0; i < found; ++i) firmware_answer(pending[i]);
        if (!found && !atomic_load(&firmware.stop) && !atomic_load(&rescue.fired)) {
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (now >= next_return) {
                level = memory_pressure();
                bool more = false;
                if (lkl_cpu_get() >= 0) {
                    more = lkl_openpci_bridge_trim(&gpu->bridge, now, level > 1);
                    lkl_cpu_put();
                }
                next_return = now + (more ? 20000000 : 1000000000);
            }
            if (gpu->bridge.manage_memory) {
                if (now >= next_sample) {
                    report_driver_memory(gpu, level);
                    next_sample = now + interval;
                }
                ready_driver_lkl_step(&gpu->bridge, now, level > 1);
            }
        }
        usleep(found ? 1000 : 5000);
    }
    return NULL;
}

static void firmware_start(const ready_linux_gpu_config *config, ready_linux_gpu *gpu)
{
    firmware.dirs = config->firmware_dirs;
    firmware.dir_count = config->firmware_dirs ? config->firmware_dir_count : 0;
    atomic_store(&firmware.stop, false);
    (void)sysfs_write_text("/sys/class/firmware/timeout", "30");
    firmware.running = pthread_create(&firmware.thread, NULL, firmware_main, gpu) == 0;
    fprintf(stderr, "READY_LINUX_GPU firmware_helper=%d dirs=%zu\n", firmware.running, firmware.dir_count);
}

static void firmware_stop(void)
{
    if (!firmware.running) return;
    atomic_store(&firmware.stop, true);
    pthread_join(firmware.thread, NULL);
    ready_driver_lkl_stop();
    firmware.running = false;
    fprintf(stderr, "READY_LINUX_GPU firmware_helper served=%u refused=%u\n", firmware.served, firmware.refused);
}

static long read_sysfs_hex(const char *path)
{
    long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) return fd;
    char text[32] = {0};
    long bytes = lkl_sys_read((unsigned)fd, text, sizeof(text) - 1);
    (void)lkl_sys_close((unsigned)fd);
    return bytes > 0 ? strtol(text, NULL, 16) : -1;
}

static int load_module(const ready_linux_module *module)
{
    FILE *input = fopen(module->path, "rb");
    if (!input) { perror(module->path); return -1; }
    if (fseek(input, 0, SEEK_END) != 0) { fclose(input); return -1; }
    long length = ftell(input);
    void *bytes = length > 0 ? malloc((size_t)length) : NULL;
    bool read = bytes && fseek(input, 0, SEEK_SET) == 0 &&
                fread(bytes, 1, (size_t)length, input) == (size_t)length;
    fclose(input);
    if (!read) { free(bytes); return -1; }
    long status = lkl_sys_init_module(bytes, (unsigned long)length,
                                      module->parameters ? module->parameters : "");
    free(bytes);
    fprintf(stderr, "READY_LINUX_GPU module=%s init=%ld (%s)\n", module->name, status,
            lkl_strerror((int)status));
    return status == 0 ? 0 : -1;
}

static int unload_modules(ready_linux_gpu *gpu)
{
    int result = 0;
    while (gpu->loaded_modules) {
        const ready_linux_module *module = &gpu->modules[gpu->loaded_modules - 1];
        long status = -11;
        for (int attempt = 0; attempt < 20 && status == -11; ++attempt) {
            status = lkl_sys_delete_module(module->name, 0);
            if (status == -11) usleep(100000);
        }
        fprintf(stderr, "READY_LINUX_GPU module=%s delete=%ld\n", module->name, status);
        if (status != 0) { result = -1; break; }
        --gpu->loaded_modules;
    }
    return result;
}

int ready_linux_gpu_drm_nodes(void *context)
{
    const char *node = context ? context : "/dev/dri/renderD128";
    struct lkl_stat info = {0};
    long status = lkl_sys_stat(node, &info);
    fprintf(stderr, "READY_LINUX_GPU drm_node=%s stat=%ld mode=0%o rdev=%u:%u\n", node, status,
            (unsigned)info.st_mode, (unsigned)LKL_MAJOR(info.st_rdev), (unsigned)LKL_MINOR(info.st_rdev));
    return status == 0 ? 0 : -1;
}

static opci_status find_gpu_endpoint(uint16_t vendor_id, opci_device_info *out)
{
    const char *exact = getenv("READY_LINUX_GPU_PCI_ID");
    if (!exact || !*exact) return vendor_id ? opci_find(vendor_id, out) : opci_find_gpu(out);
    if (*exact < '0' || *exact > '9') return OPCI_E_ARGUMENT;
    char *end = NULL;
    errno = 0;
    const unsigned long long parsed = strtoull(exact, &end, 10);
    if (errno || !end || *end || !parsed) return OPCI_E_ARGUMENT;
    return opci_find_gpu_at_pci(vendor_id, parsed, out);
}

int ready_linux_gpu_detect(uint16_t *vendor, uint16_t *device, bool *simulated)
{
    /* With several GPUs attached, READY_LINUX_GPU_VENDOR=amd|nvidia picks one;
     * otherwise the first GPU OpenPCI offers (NVIDIA, then AMD). */
    opci_device_info info;
    const char *want = getenv("READY_LINUX_GPU_VENDOR");
    const uint16_t vendor_id = !want ? 0 : !strcmp(want, "amd") ? 0x1002 : !strcmp(want, "nvidia") ? 0x10de
                             : (uint16_t)strtoul(want, NULL, 16);
    if (find_gpu_endpoint(vendor_id, &info) != OPCI_OK) return -1;
    if (vendor) *vendor = info.vendor_id;
    if (device) *device = info.device_id;
    if (simulated) {
        const char *sim = getenv("READY_OPENPCI_SIM");
        *simulated = sim && *sim && strcmp(sim, "0");
    }
    return 0;
}

/* Open to every Linux user, as nvidia-modprobe makes them: the driver decides what
 * each may do. mknod alone loses the write bits to the kernel's umask. */
static long device_node(const char *path, unsigned major, unsigned minor)
{
    const long status = lkl_sys_mknod(path, LKL_S_IFCHR | 0666, LKL_MKDEV(major, minor));
    return status && status != -LKL_EEXIST ? status : lkl_sys_chmod(path, 0666) ?: status;
}

int ready_linux_gpu_nvidia_nodes(void *context)
{
    (void)context;
    /* /dev/nvidiactl is 195:255, GPU minors follow /proc/driver/nvidia/gpus;
     * /dev/nvidia-modeset (NVKMS, when nvidia-modeset.ko is loaded) is 195:254. */
    long status = device_node("/dev/nvidiactl", 195, 255);
    if (status != 0 && status != -17) return -1;
    long modeset = lkl_sys_open("/sys/module/nvidia_modeset", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (modeset >= 0) {
        (void)lkl_sys_close((unsigned)modeset);
        status = lkl_sys_mknod("/dev/nvidia-modeset", LKL_S_IFCHR | 0666, LKL_MKDEV(195, 254));
        fprintf(stderr, "READY_LINUX_GPU nvidia_node=/dev/nvidia-modeset status=%ld\n", status);
    }
    /* /dev/nvidia-uvm (minor 0) and /dev/nvidia-uvm-tools (minor 1): nvidia-uvm
     * registers a dynamic character major, read back from /proc/devices. */
    {
        char devices[4096] = {0};
        long fd = lkl_sys_open("/proc/devices", LKL_O_RDONLY, 0);
        long bytes = fd >= 0 ? lkl_sys_read((unsigned)fd, devices, sizeof(devices) - 1) : -1;
        if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
        for (char *line = devices; bytes > 0 && line && *line;) {
            char *end = strchr(line, '\n');
            if (end) *end = 0;
            unsigned major = 0;
            char name[64] = {0};
            if (sscanf(line, " %u %63s", &major, name) == 2 && !strcmp(name, "nvidia-uvm")) {
                long a = device_node("/dev/nvidia-uvm", major, 0);
                long b = lkl_sys_mknod("/dev/nvidia-uvm-tools", LKL_S_IFCHR | 0666, LKL_MKDEV(major, 1));
                fprintf(stderr, "READY_LINUX_GPU nvidia_node=/dev/nvidia-uvm major=%u status=%ld,%ld\n", major, a, b);
            }
            line = end ? end + 1 : NULL;
        }
    }
    (void)lkl_sys_mkdir("/dev/char", 0755);
    (void)lkl_sys_symlinkat("../nvidiactl", LKL_AT_FDCWD, "/dev/char/195:255");
    long dir = lkl_sys_open("/proc/driver/nvidia/gpus", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (dir < 0) return -1;
    char buffer[4096];
    unsigned minor = 0;
    long count;
    while ((count = lkl_sys_getdents64((unsigned)dir, (void *)buffer, sizeof(buffer))) > 0) {
        for (long offset = 0; offset < count;) {
            uint16_t length;
            memcpy(&length, buffer + offset + 16, 2);
            const char *name = buffer + offset + 19;
            offset += length;
            if (name[0] == '.') continue;
            char node[32], target[32], link[32];
            ready_host_snprintf(node, sizeof(node), "/dev/nvidia%u", minor);
            ready_host_snprintf(target, sizeof(target), "../nvidia%u", minor);
            ready_host_snprintf(link, sizeof(link), "/dev/char/195:%u", minor);
            status = device_node(node, 195, minor);
            if (status != 0 && status != -17) { (void)lkl_sys_close((unsigned)dir); return -1; }
            (void)lkl_sys_symlinkat(target, LKL_AT_FDCWD, link);
            fprintf(stderr, "READY_LINUX_GPU nvidia_node=%s pci=%s\n", node, name);
            {
                /* The driver's own report of the firmware in use: "GPU Firmware: <version>"
                 * when the resource manager runs on GSP, "N/A" when it runs on the CPU. */
                char path[96], text[2048];
                ready_host_snprintf(path, sizeof(path), "/proc/driver/nvidia/gpus/%s/information", name);
                long info = lkl_sys_open(path, LKL_O_RDONLY, 0);
                long got = info >= 0 ? lkl_sys_read((unsigned)info, text, sizeof(text) - 1) : 0;
                if (info >= 0) (void)lkl_sys_close((unsigned)info);
                text[got > 0 ? got : 0] = 0;
                for (char *line = text, *end; line && *line; line = end ? end + 1 : NULL) {
                    end = strchr(line, '\n');
                    if (end) *end = 0;
                    if (strstr(line, "Firmware") || strstr(line, "Model")) fprintf(stderr, "READY_LINUX_GPU nvidia_info %s\n", line);
                }
            }
            ++minor;
        }
    }
    (void)lkl_sys_close((unsigned)dir);
    return minor ? 0 : -1;
}

/* Devices released without a reset (AMD: quiesced group release) depend on
 * their driver's own shutdown to be reusable: amdgpu's PCI shutdown unloads
 * the SMU so the next owner can re-initialize the GPU warm. Try Linux's halt
 * (device_shutdown) from a helper thread, bounded: Linux may be wedged by a
 * crashed thread, and then the emergency release proceeds without it. */
static void *halt_main(void *done)
{
    pthread_setname_np("ready.linux.halt");
    const int status = lkl_sys_halt();
    rescue_log("READY_LINUX_GPU emergency_halt=%d\n", status);
    (void)semaphore_signal(*(semaphore_t *)done);
    return NULL;
}
/* The monitor attached to the GPU goes dark when the session ends (see ready_elf_drm_blank);
 * from a helper thread and bounded like the halt, for the same reason. */
extern int ready_elf_drm_blank(void);
extern int ready_elf_nvkms_release(void);
static void *blank_main(void *done)
{
    pthread_setname_np("ready.linux.blank");
    const int status = ready_elf_drm_blank();
    if (status) rescue_log("READY_LINUX_GPU monitor_blank=%d\n", status);
    /* NVIDIA: the monitor is NVKMS's; its last client closing shuts the heads down. */
    const int nvkms = ready_elf_nvkms_release();
    if (nvkms) rescue_log("READY_LINUX_GPU nvkms_released=%d\n", nvkms);
    (void)semaphore_signal(*(semaphore_t *)done);
    return NULL;
}
/* Start detached so the caller never touches the pthread after a short
 * worker can have completed. The semaphore carries the bounded completion. */
static int start_detached_worker(void *(*entry)(void *), void *context)
{
    pthread_attr_t attributes;
    int result = pthread_attr_init(&attributes);
    if (result) return result;
    result = pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (!result) {
        pthread_t thread;
        result = pthread_create(&thread, &attributes, entry, context);
    }
    pthread_attr_destroy(&attributes);
    return result;
}

static void blank_monitor_if_possible(ready_linux_gpu *gpu)
{
    if (!gpu->lkl_initialized || !lkl_is_running() || atomic_load(&linux_dead)) return;
    static semaphore_t done;
    if (semaphore_create(mach_task_self(), &done, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) return;
    if (start_detached_worker(blank_main, &done) != 0) return;
    mach_timespec_t limit = {2, 0};
    if (semaphore_timedwait(done, limit) != KERN_SUCCESS) rescue_log("READY_LINUX_GPU monitor_blank=timeout\n");
}

static void orderly_halt_if_possible(ready_linux_gpu *gpu)
{
    if (!gpu->device || !opci_group_release(gpu->device) || !gpu->lkl_initialized || !lkl_is_running()) return;
    if (atomic_load(&linux_dead)) { rescue_log("READY_LINUX_GPU emergency_orderly_halt=skipped (Linux is gone)\n"); return; }
    static semaphore_t done;
    if (semaphore_create(mach_task_self(), &done, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) return;
    if (start_detached_worker(halt_main, &done) != 0) return;
    mach_timespec_t limit = {8, 0};
    const kern_return_t waited = semaphore_timedwait(done, limit);
    rescue_log("READY_LINUX_GPU emergency_orderly_halt=%s\n", waited == KERN_SUCCESS ? "done" : "timeout");
}

/* Linux keeps running while the device is released without it: its timers,
 * its work queues, and an interrupt left pending that the next thread giving
 * up the Linux CPU would run. All of them touch the BARs. Linux code runs
 * only on the thread that owns the Linux CPU, so a helper thread takes it
 * and never gives it back: whatever is inside Linux finishes first, nothing
 * enters afterwards. Bounded, because a thread that died inside Linux owns
 * the CPU forever (and then nothing of Linux runs anyway). */
static atomic_int linux_cpu_taken;
static void *freeze_main(void *done)
{
    pthread_setname_np("ready.linux.freeze");
    atomic_store(&linux_cpu_taken, lkl_cpu_get());
    (void)semaphore_signal(*(semaphore_t *)done);
    for (;;) (void)pause();
    return NULL;
}
static void freeze_linux(ready_linux_gpu *gpu)
{
    if (!gpu->lkl_initialized || atomic_load(&linux_dead)) return;
    const uint64_t start = mach_absolute_time();
    static semaphore_t done;
    if (semaphore_create(mach_task_self(), &done, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS) return;
    if (start_detached_worker(freeze_main, &done) != 0) return;
    mach_timespec_t limit = {2, 0};
    const kern_return_t waited = semaphore_timedwait(done, limit);
    rescue_log("READY_LINUX_GPU rescue_freeze=%s cpu=%d ms=%.1f\n", waited == KERN_SUCCESS ? "done" : "timeout",
            atomic_load(&linux_cpu_taken), ready_elapsed_ms(start));
}

/* Crash path: Linux may be wedged, so skip it; stop the device seeing the
 * process (bus mastering and decode off), retire the BARs, reset it. */
/* The function's PCI Express parameters as the hardware has them now (after
 * Linux and the driver configured it): what each DMA transaction may carry
 * and how it is ordered. Printed once per start. */
static void pcie_report(ready_linux_gpu *gpu)
{
    uint32_t value = 0, cap = 0;
    if (opci_config_read(gpu->device, 0x34, 1, &value) != OPCI_OK) return;
    for (unsigned guard = 0, at = value & 0xfc; at && guard < 48; ++guard) {
        uint32_t header = 0;
        if (opci_config_read(gpu->device, at, 2, &header) != OPCI_OK) return;
        if ((header & 0xff) == 0x10) { cap = at; break; }
        at = (header >> 8) & 0xfc;
    }
    if (!cap) { rescue_log("READY_PCIE no express capability\n"); return; }
    uint32_t devcap = 0, devctl = 0, linkcap = 0, linkctl = 0, linksta = 0, devcap2 = 0, devctl2 = 0;
    (void)opci_config_read(gpu->device, cap + 0x04, 4, &devcap);
    (void)opci_config_read(gpu->device, cap + 0x08, 2, &devctl);
    (void)opci_config_read(gpu->device, cap + 0x0c, 4, &linkcap);
    (void)opci_config_read(gpu->device, cap + 0x10, 2, &linkctl);
    (void)opci_config_read(gpu->device, cap + 0x12, 2, &linksta);
    (void)opci_config_read(gpu->device, cap + 0x24, 4, &devcap2);
    (void)opci_config_read(gpu->device, cap + 0x28, 2, &devctl2);
    rescue_log("READY_PCIE cap=0x%x max_payload=%u (supported %u) max_read_request=%u relaxed_ordering=%u no_snoop=%u "
               "ext_tag=%u link=gen%u x%u (capable gen%u x%u) aspm=%u devctl=0x%04x devctl2=0x%04x devcap2=0x%08x\n",
               cap, 128u << ((devctl >> 5) & 7), 128u << (devcap & 7), 128u << ((devctl >> 12) & 7),
               (devctl >> 4) & 1, (devctl >> 11) & 1, (devctl >> 8) & 1, linksta & 0xf, (linksta >> 4) & 0x3f,
               linkcap & 0xf, (linkcap >> 4) & 0x3f, linkctl & 3, devctl, devctl2, devcap2);
}

/* Linux's panic must not end the process while the device is owned: OpenPCI would
 * quarantine it. Typical case: Wine ends a thread that a signal interrupted inside a
 * Linux system call; the thread's exit re-enters Linux, which finds its CPU still taken
 * and panics. From then on Linux is gone (linux_dead: the release skips every step that
 * needs it) and the panicking thread never returns into it. If a release is already
 * running or done, the thread is parked; otherwise it releases the device itself and,
 * unless an exiting thread came for the release meanwhile (that one ends the process),
 * ends the process. Without a device, LKL's own behaviour (abort). */
static atomic_bool emergency_in_progress;
static void (*lkl_host_panic)(void);
static void rescue_aware_panic(void)
{
    if (rescue.gpu || atomic_load(&emergency_in_progress)) {
        const bool first = !atomic_exchange(&linux_dead, true);
        if (first) rescue_log("READY_LINUX_GPU linux_panic: Linux is gone, the device is released without it\n");
        if (first && !atomic_load(&rescue.fired)) {
            const int status = ready_linux_gpu_emergency_release_v1();
            (void)usleep(200000);
            if (atomic_load(&release_callers) <= 1) {
                rescue_log("READY_LINUX_GPU linux_panic released=%d: ending the process\n", status == 0);
                _exit(70);
            }
        }
        for (;;) (void)pause();
    }
    if (lkl_host_panic) lkl_host_panic();
    abort();
}

/* Stop the function's DMA (Bus Master Enable off, read back so the write has
 * reached the device, then a moment for requests already in flight) before
 * any of its DMA mappings goes away: a GPU whose firmware still runs (NVIDIA's
 * GSP) keeps reading and writing host memory after Linux has stopped, and a
 * request to an address just removed from the Thunderbolt DART preceded a
 * macOS panic in AppleT8110DART (RTX 3090, 2026-12-09). */
static bool stop_bus_mastering(ready_linux_gpu *gpu, const char *when)
{
    uint32_t command = 0;
    if (opci_config_read(gpu->device, 4, 2, &command) != OPCI_OK ||
        ((command & 4) && (opci_config_write(gpu->device, 4, 2, command & ~UINT32_C(4)) != OPCI_OK ||
                          opci_config_read(gpu->device, 4, 2, &command) != OPCI_OK || (command & 4)))) {
        rescue_log("READY_LINUX_GPU bus_master_off=unknown (%s)\n", when);
        return false;
    }
    usleep(5000);
    rescue_log("READY_LINUX_GPU bus_master_off=1 (%s)\n", when);
    return true;
}

static int emergency_release(ready_linux_gpu *gpu)
{
    if (gpu->bridge.dma_frozen) return -1;
    atomic_store(&emergency_in_progress, true);
    const uint64_t halt_start = mach_absolute_time();
    blank_monitor_if_possible(gpu);
    orderly_halt_if_possible(gpu);
    rescue_log("READY_LINUX_GPU rescue_halt ms=%.1f\n", ready_elapsed_ms(halt_start));
    if (!gpu->bridge.dma_window) {
        /* Before Linux registered its RAM nothing was mapped or registered:
         * end ownership the way shutdown does in that state. */
        opci_status released = OPCI_E_UNSAFE;
        for (int attempt = 0; attempt < 5 && released != OPCI_OK; ++attempt) {
            released = opci_release(gpu->device);
            if (released != OPCI_OK) usleep(200000);
        }
        rescue_log("READY_LINUX_GPU rescue_early_release=%d\n", released == OPCI_OK);
        return released == OPCI_OK ? 0 : -1;
    }
    /* The FLR release accepts only the main DMA window: drop every streaming
     * region the driver registered (the device is about to be reset). */
    /* The FLR release also requires the interrupt source retired. */
    /* The DEXT cancels interrupt sources asynchronously: retirement answers
     * NotReady until that completes, and the client keeps the IRQ for a
     * retry (as the normal stop path does). */
    /* An interrupt delivery already inside Linux's handler still writes the
     * BARs: wait for it before anything below unmaps them. */
    const unsigned irq_running = lkl_openpci_bridge_quiesce_irq(&gpu->bridge, 2000);
    if (irq_running) rescue_log("READY_LINUX_GPU rescue_irq_inflight=%u after 2 s\n", irq_running);
    freeze_linux(gpu);
    const uint64_t irq_start = mach_absolute_time();
    unsigned irq_attempts = 0;
    for (; gpu->bridge.irq && irq_attempts < 250; ++irq_attempts) {
        opci_status closed = opci_irq_close(&gpu->bridge.irq);
        if (closed == OPCI_OK) break;
        if (irq_attempts == 0 || irq_attempts == 249) report(gpu->device, "rescue_irq_close", closed);
        usleep(20000);
    }
    rescue_log("READY_LINUX_GPU rescue_irq closed=%d attempts=%u ms=%.1f\n", gpu->bridge.irq == NULL,
            irq_attempts, ready_elapsed_ms(irq_start));
    if (gpu->bridge.dma_frozen || !stop_bus_mastering(gpu, "before DMA unmap")) return -1;
    unsigned dropped = 0, kept = 0;
    for (size_t i = 0; i < gpu->bridge.dma_capacity; ++i) {
        if (!gpu->bridge.dma_regions[i].buffer) continue;
        opci_status status = opci_dma_unregister(&gpu->bridge.dma_regions[i].buffer);
        if (status == OPCI_OK) ++dropped;
        else { ++kept; report(gpu->device, "rescue_dma_unregister", status); }
    }
    rescue_log("READY_LINUX_GPU rescue_dma dropped=%u kept=%u capacity=%zu\n", dropped, kept,
            gpu->bridge.dma_capacity);
    uint32_t command = 0;
    if (opci_config_read(gpu->device, 4, 2, &command) == OPCI_OK)
        (void)opci_config_write(gpu->device, 4, 2, command & ~UINT32_C(6));
    for (unsigned i = 0; i < 6; ++i) {
        if (!gpu->bridge.mapped_bar[i]) continue;
        if (gpu->bridge.bar_cpu[i] &&
            gpu->bridge.bar_cpu[i] != (uintptr_t)opci_mapping_address(gpu->bridge.mapped_bar[i]))
            (void)mach_vm_deallocate(mach_task_self(), gpu->bridge.bar_cpu[i], gpu->bridge.bar_cpu_bytes[i]);
        (void)opci_bar_unmap(&gpu->bridge.mapped_bar[i]);
    }
    if (gpu->bridge.bar_export_attempted) {
        uint64_t signature[8] = {0};
        if (openpci_direct_bar_sign("builtin", DIRECT_BAR_RETIRE_DOMAIN, gpu->challenge, signature) != 0) {
            rescue_log("READY_LINUX_GPU rescue_sign_failed\n");
            return -1;
        }
        opci_status status = opci_direct_bar_retire(gpu->device, signature);
        if (status != OPCI_OK) { report(gpu->device, "rescue_bar_retire", status); return -1; }
    }
    opci_status status = opci_warm_release_flr(gpu->device, &gpu->bridge.dma_window);
    if (status != OPCI_OK) { report(gpu->device, "rescue_flr_release", status); return -1; }
    return 0;
}

/* Halt Linux, retire the BAR export and release the device. Returns 0 only
 * when OpenPCI acknowledged the release; otherwise ownership is retained. */
static void dump_linux_file(const char *path)
{
    long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) return;
    char text[2048] = {0};
    long bytes = lkl_sys_read((unsigned)fd, text, sizeof(text) - 1);
    (void)lkl_sys_close((unsigned)fd);
    if (bytes > 0) fprintf(stderr, "READY_LINUX_GPU %s:\n%s", path, text);
}

static unsigned long long meminfo_kb(const char *text, const char *key)
{
    const char *line = strstr(text, key);
    return line ? strtoull(line + strlen(key), NULL, 10) : 0;
}

int ready_linux_gpu_memory(ready_linux_gpu *gpu, ready_linux_gpu_memory_stats *out)
{
    if (!gpu || !out || !gpu->lkl_initialized || !lkl_is_running()) return -1;
    *out = (ready_linux_gpu_memory_stats){0};
    long fd = lkl_sys_open("/proc/meminfo", LKL_O_RDONLY, 0);
    if (fd >= 0) {
        char text[2048] = {0};
        long bytes = lkl_sys_read((unsigned)fd, text, sizeof(text) - 1);
        (void)lkl_sys_close((unsigned)fd);
        if (bytes > 0) {
            out->ram_total_kb = meminfo_kb(text, "MemTotal:");
            out->ram_free_kb = meminfo_kb(text, "MemFree:");
            out->ram_available_kb = meminfo_kb(text, "MemAvailable:");
        }
    }
    if (lkl_cpu_get() < 0) return -1;
    out->dma_window_bytes = gpu->bridge.dma_window_bytes;
    for (size_t i = 0; i < gpu->bridge.dma_capacity; ++i) {
        const lkl_openpci_dma_region *region = &gpu->bridge.dma_regions[i];
        if (!region->buffer) continue;
        ++out->dma_regions;
        out->dma_region_bytes += region->bytes;
        if (region->retire_pending) ++out->dma_retire_pending;
        else if (region->lazy && !region->references) {
            ++out->dma_idle_regions;
            out->dma_idle_bytes += region->bytes;
        }
    }
    out->dma_trim_count = gpu->bridge.trim_count;
    out->dma_trimmed_bytes = gpu->bridge.trimmed_bytes;
    out->dma_maps_total = gpu->bridge.dma_maps;
    lkl_cpu_put();
    out->bar_memcpy_calls = atomic_load(&gpu->bridge.bar_memcpy_calls);
    out->bar_memset_calls = atomic_load(&gpu->bridge.bar_memset_calls);
    return 0;
}

/* --- amdgpu sampler (READY_AMD_SAMPLE_MS) ------------------------------------
 * amdgpu's own sysfs counters, read from inside Linux: PCIe traffic over the
 * last second (pcie_bw: messages received and posted requests sent, times the
 * max payload size), VRAM / CPU-visible VRAM / GTT in use, current shader
 * and memory clocks, GPU busy, power and temperature, plus the bridge's DMA
 * regions (system RAM the GPU reaches over Thunderbolt). */
static struct {
    ready_linux_gpu *gpu;
    pthread_t thread;
    atomic_bool stop;
    bool running;
    unsigned interval_ms;
    char hwmon[96];
    bool log;                        /* READY_AMD_SAMPLE_MS: diagnostic lines on stderr */
    ReadyTelemetryShared *telemetry; /* Ready's live counters */
    uint64_t requested;
    ready_amd_sensors sensors;
    ready_gpu_readings initial, sample;
} amd_sampler;

static long sysfs_text(const char *path, char *text, size_t size)
{
    long fd = lkl_sys_open(path, LKL_O_RDONLY, 0);
    if (fd < 0) { text[0] = 0; return fd; }
    long bytes = lkl_sys_read((unsigned)fd, text, size - 1);
    (void)lkl_sys_close((unsigned)fd);
    text[bytes > 0 ? bytes : 0] = 0;
    return bytes;
}
static unsigned long long sysfs_u64(const char *path)
{
    char text[64];
    return sysfs_text(path, text, sizeof(text)) > 0 ? strtoull(text, NULL, 10) : 0;
}
/* The level marked with '*' in pp_dpm_sclk / pp_dpm_mclk ("1: 1630Mhz *"). */
static unsigned current_dpm_mhz(const char *path)
{
    char text[512];
    if (sysfs_text(path, text, sizeof(text)) <= 0) return 0;
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next) *next++ = 0;
        if (strchr(line, '*')) {
            const char *colon = strchr(line, ':');
            return colon ? (unsigned)strtoul(colon + 1, NULL, 10) : 0;
        }
        line = next;
    }
    return 0;
}
#define AMDGPU_SYSFS "/sys/bus/pci/devices/0000:00:00.0/"

/* hwmon numbering is allocated by the kernel. A board can have fans
 * or power readings even when the first temperature channel is absent. */
static void find_amd_hwmon(void)
{
    amd_sampler.hwmon[0] = 0;
    long dir = lkl_sys_open(AMDGPU_SYSFS "hwmon", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
    if (dir < 0) return;
    char buffer[2048];
    long count;
    while ((count = lkl_sys_getdents64((unsigned)dir, (void *)buffer, sizeof(buffer))) > 0) {
        for (long offset = 0; offset + 19 < count;) {
            uint16_t length;
            memcpy(&length, buffer + offset + 16, sizeof(length));
            if (length < 20 || length > count - offset) break;
            const char *entry = buffer + offset + 19;
            offset += length;
            if (!memchr(entry, 0, length - 19) || strncmp(entry, "hwmon", 5) || !entry[5] ||
                entry[5 + strspn(entry + 5, "0123456789")]) continue;
            char name[64], path[192];
            ready_host_snprintf(path, sizeof(path), AMDGPU_SYSFS "hwmon/%s/name", entry);
            if (sysfs_text(path, name, sizeof(name)) <= 0) continue;
            name[strcspn(name, "\r\n")] = 0;
            if (strcmp(name, "amdgpu")) continue;
            ready_host_snprintf(amd_sampler.hwmon, sizeof(amd_sampler.hwmon), AMDGPU_SYSFS "hwmon/%s/", entry);
            (void)lkl_sys_close((unsigned)dir);
            return;
        }
    }
    (void)lkl_sys_close((unsigned)dir);
}

static void prepare_amd_sensors(void)
{
    if (amd_sampler.initial.data.schema == READY_GPU_CATALOG_V1) return;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    find_amd_hwmon();
    ready_amd_open(&amd_sampler.sensors, sysfs_text, amd_sampler.hwmon);
    ready_sensors_init(&amd_sampler.initial, amd_sampler.sensors.driver);
    ready_amd_read(&amd_sampler.sensors, &amd_sampler.initial, READY_GPU_ALL);
    amd_sampler.initial.data.scan_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
}

int ready_linux_gpu_amd_sensor_profile(ready_linux_gpu *gpu, char *out, size_t size)
{
    prepare_amd_sensors();
    return ready_sensors_description(&amd_sampler.initial, ready_linux_gpu_vendor(gpu),
                                     ready_linux_gpu_device(gpu), out, size);
}

void ready_linux_gpu_amd_sensor_reset(void)
{
    memset(&amd_sampler.initial, 0, sizeof(amd_sampler.initial));
}

static void amd_telemetry_publish(void)
{
    ReadyTelemetryShared *tm = amd_sampler.telemetry;
    if (!tm) return;
    ready_gpu_readings *sample = &amd_sampler.sample;
    uint64_t requested = ready_sensors_wanted(tm);
    if (!requested && !amd_sampler.requested) return;
    amd_sampler.requested = requested;
    ready_sensors_select(sample, requested);
    uint64_t mask = ready_sensors_dynamic(sample, requested);
    /* Diagnostics already do the one-second bandwidth read separately. */
    if (amd_sampler.log)
        mask &= ~(READY_SENSOR(READY_GPU_PCIE_RX_MIB_S) | READY_SENSOR(READY_GPU_PCIE_TX_MIB_S));
    if (mask) ready_amd_read(&amd_sampler.sensors, sample, mask);
    ready_sensors_publish(tm, sample, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
}

static void *amd_telemetry_main(void *unused)
{
    (void)unused;
    pthread_setname_np("ready.amdgpu.telemetry");
    while (!atomic_load(&amd_sampler.stop) && lkl_is_running()) {
        uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        amd_telemetry_publish();
        ready_gpu_tuning_tick(amd_sampler.sample.data.values[READY_GPU_TEMPERATURE_C]);
        /* pcie_bw already sleeps in the driver. Do not double the interval. */
        const uint64_t duration = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - before;
        for (uint64_t slept = duration / 1000000; slept < amd_sampler.interval_ms && !atomic_load(&amd_sampler.stop) &&
             ready_sensors_wanted(amd_sampler.telemetry) == amd_sampler.requested; slept += 50) /* a new request goes first */
            usleep(50000);
    }
    return NULL;
}
/* READY_LINUX_TRACE=1: Linux tracepoints of the GPU stack (DRM scheduler
 * jobs and their dependencies, dma_fence lifetimes, amdgpu submissions),
 * streamed to READY_LINUX_TRACE_FILE (default /tmp/ready-linux-trace.txt). */
static int trace_fd = -1;
static FILE *trace_out;
static void trace_write(const char *path, const char *value)
{
    long fd = lkl_sys_open(path, LKL_O_WRONLY, 0);
    if (fd < 0) { fprintf(stderr, "READY_LINUX_TRACE open %s=%ld\n", path, fd); return; }
    long r = lkl_sys_write((unsigned)fd, value, strlen(value));
    (void)lkl_sys_close((unsigned)fd);
    if (r < 0) fprintf(stderr, "READY_LINUX_TRACE write %s=%ld\n", path, r);
}
static void trace_start(void)
{
    const char *on = getenv("READY_LINUX_TRACE");
    if (!on || on[0] != '1' || trace_out) return;
    (void)lkl_sys_mkdir("/sys/kernel/tracing", 0755);
    long m = lkl_sys_mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL);
    const char *file = getenv("READY_LINUX_TRACE_FILE");
    trace_out = fopen(file && *file ? file : "/tmp/ready-linux-trace.txt", "w");
    {
        char listing[4096] = {0};
        long fd = lkl_sys_open("/sys/kernel/tracing/available_events", LKL_O_RDONLY, 0);
        long n = fd >= 0 ? lkl_sys_read((unsigned)fd, listing, sizeof(listing) - 1) : fd;
        if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
        for (char *c = listing; *c; ++c) if (*c == '\n') *c = ' ';
        fprintf(stderr, "READY_LINUX_TRACE available_events(%ld): %.3000s\n", n, listing);
        char dirents[4096];
        fd = lkl_sys_open("/sys/kernel/tracing", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
        long count = fd >= 0 ? lkl_sys_getdents64((unsigned)fd, (void *)dirents, sizeof(dirents)) : fd;
        fprintf(stderr, "READY_LINUX_TRACE tracing_dir:");
        for (long off = 0; off < count;) {
            uint16_t len; memcpy(&len, dirents + off + 16, 2);
            fprintf(stderr, " %s", dirents + off + 19);
            off += len;
        }
        fprintf(stderr, "\n");
        if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
    }
    trace_write("/sys/kernel/tracing/buffer_size_kb", "16384");
    static const char *const events[] = {"gpu_scheduler", "dma_fence", "amdgpu/amdgpu_cs_ioctl", "amdgpu/amdgpu_sched_run_job",
                                         "amdgpu/amdgpu_cs", "amdgpu/amdgpu_vm_flush", "drm/drm_vblank_event", "amdgpu/amdgpu_iv"};
    /* READY_LINUX_TRACE_EVENTS=a,b/c,...: event systems or events to enable instead of the default set. */
    const char *custom = getenv("READY_LINUX_TRACE_EVENTS");
    if (custom && *custom) {
        char list[512];
        ready_host_snprintf(list, sizeof(list), "%s", custom);
        for (char *name = list; name && *name;) {
            char *comma = strchr(name, ',');
            if (comma) *comma = 0;
            char path[200];
            ready_host_snprintf(path, sizeof(path), "/sys/kernel/tracing/events/%s/enable", name);
            trace_write(path, "1");
            name = comma ? comma + 1 : NULL;
        }
    } else for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        char path[160];
        ready_host_snprintf(path, sizeof(path), "/sys/kernel/tracing/events/%s/enable", events[i]);
        trace_write(path, "1");
    }
    trace_write("/sys/kernel/tracing/tracing_on", "1");
    trace_fd = (int)lkl_sys_open("/sys/kernel/tracing/trace_pipe", LKL_O_RDONLY | LKL_O_NONBLOCK, 0);
    fprintf(stderr, "READY_LINUX_TRACE mount=%ld pipe=%d file=%p\n", m, trace_fd, (void *)trace_out);
}
static void trace_drain(void)
{
    if (trace_fd < 0 || !trace_out) return;
    char buffer[65536];
    long n;
    while ((n = lkl_sys_read((unsigned)trace_fd, buffer, sizeof(buffer))) > 0) fwrite(buffer, 1, (size_t)n, trace_out);
    fflush(trace_out);
}

static void *amd_sampler_main(void *unused)
{
    (void)unused;
    pthread_setname_np("ready.amdgpu.sampler");
    const uint64_t start = mach_absolute_time();
    trace_start();
    {
        /* The card's own fan parameters (Vega10 PowerPlay table, fan table V2/V3):
         * what the SMU's automatic fan control aims for. Logged once. */
        static uint8_t table[4096];
        long fd = lkl_sys_open(AMDGPU_SYSFS "pp_table", LKL_O_RDONLY, 0);
        long bytes = fd >= 0 ? lkl_sys_read((unsigned)fd, (char *)table, sizeof(table)) : -1;
        if (fd >= 0) (void)lkl_sys_close((unsigned)fd);
        if (bytes > 52) {
            const unsigned fan = table[50] | (unsigned)table[51] << 8;
            if (fan && fan + 34 <= (unsigned long)bytes) {
                const uint8_t *f = table + fan;
#define FAN16(o) ((unsigned)(f[o] | f[(o) + 1] << 8))
                fprintf(stderr, "READY_AMDGPU_FANTABLE rev=%u sensitivity=%u acoustic_limit_rpm=%u throttling_rpm=%u target_c=%u "
                        "min_pwm_pct=%u target_gfxclk=%u zero_rpm=%u stop_c=%u start_c=%u\n",
                        f[0], FAN16(1), FAN16(3), FAN16(5), FAN16(7), FAN16(9), FAN16(11), f[27], FAN16(28), FAN16(30));
#undef FAN16
            }
        } else fprintf(stderr, "READY_AMDGPU_FANTABLE unavailable (pp_table bytes=%ld)\n", bytes);
    }
    while (!atomic_load(&amd_sampler.stop) && lkl_is_running()) {
        amd_telemetry_publish();
        ready_gpu_tuning_tick(NAN);
        trace_drain();
        char bw[128];
        unsigned long long received = 0, sent = 0, mps = 0;
        /* pcie_bw counts over one second inside the kernel. */
        if (trace_fd < 0 && sysfs_text(AMDGPU_SYSFS "pcie_bw", bw, sizeof(bw)) > 0)
            (void)sscanf(bw, "%llu %llu %llu", &received, &sent, &mps);
        if (atomic_load(&amd_sampler.stop)) break;
        char path[160];
        ready_host_snprintf(path, sizeof(path), "%spower1_average", amd_sampler.hwmon);
        unsigned long long power_uw = amd_sampler.hwmon[0] ? sysfs_u64(path) : 0;
        if (!power_uw && amd_sampler.hwmon[0]) {
            ready_host_snprintf(path, sizeof(path), "%spower1_input", amd_sampler.hwmon);
            power_uw = sysfs_u64(path);
        }
        /* Measured average clocks (freq1 = shader, freq2 = memory), not the DPM level. */
        ready_host_snprintf(path, sizeof(path), "%sfreq1_input", amd_sampler.hwmon);
        const unsigned long long sclk_hz = amd_sampler.hwmon[0] ? sysfs_u64(path) : 0;
        ready_host_snprintf(path, sizeof(path), "%sfreq2_input", amd_sampler.hwmon);
        const unsigned long long mclk_hz = amd_sampler.hwmon[0] ? sysfs_u64(path) : 0;
        ready_host_snprintf(path, sizeof(path), "%stemp1_input", amd_sampler.hwmon);
        const unsigned long long temp_mc = amd_sampler.hwmon[0] ? sysfs_u64(path) : 0;
        /* PCIe link as Linux sees it (the GPU's Link Status) and amdgpu's DPM level. */
        char link_speed[32] = {0}, link_width[16] = {0}, pcie_dpm[256] = {0};
        (void)sysfs_text(AMDGPU_SYSFS "current_link_speed", link_speed, sizeof(link_speed));
        (void)sysfs_text(AMDGPU_SYSFS "current_link_width", link_width, sizeof(link_width));
        (void)sysfs_text(AMDGPU_SYSFS "pp_dpm_pcie", pcie_dpm, sizeof(pcie_dpm));
        for (char *c = link_speed; *c; ++c) if (*c == '\n') *c = 0;
        for (char *c = link_width; *c; ++c) if (*c == '\n') *c = 0;
        for (char *c = pcie_dpm; *c; ++c) if (*c == '\n') *c = '|';
        static unsigned link_reports;
        if (link_reports++ % 5 == 0)
            fprintf(stderr, "READY_AMDGPU_LINK speed=%s width=x%s pp_dpm_pcie=%s\n", link_speed, link_width, pcie_dpm);
        {
            /* Interrupt rate seen by the bridge, and Linux's own count per source. */
            static unsigned long last[4];
            unsigned long now[4];
            lkl_openpci_bridge_irq_counters(now);
            const double seconds = amd_sampler.interval_ms / 1000.0;
            fprintf(stderr, "READY_AMDGPU_IRQ callbacks_s=%.0f delivered_s=%.0f disarmed_s=%.0f polls_s=%.0f\n",
                    (now[0] - last[0]) / seconds, (now[1] - last[1]) / seconds, (now[2] - last[2]) / seconds,
                    (now[3] - last[3]) / seconds);
            memcpy(last, now, sizeof(last));
            {
                /* READY_IRQ_TRACE=1: every interrupt, callback and end of delivery (host microseconds). */
                static uint64_t entries[8192][2];
                const unsigned count = lkl_openpci_bridge_irq_trace(entries, 8192);
                for (unsigned i = 0; i < count; ++i)
                    fprintf(stderr, "IRQT cb=%llu done=%llu\n", (unsigned long long)(entries[i][0] / 1000),
                            (unsigned long long)(entries[i][1] / 1000));
            }
            {
                /* READY_LKL_SWITCH_TRACE=<start_s>:<seconds> (from the sampler's start): every Linux
                 * context switch in that window, host microseconds (same clock as IRQT and DRMT). */
                struct lkl_switch_event { unsigned long long ns; int prev, next; char comm[16]; };
                extern void lkl_switch_trace_enable(int on);
                extern unsigned long lkl_switch_trace_read(struct lkl_switch_event *out, unsigned long capacity);
                static int state; /* 0 unparsed, 1 waiting, 2 recording, 3 done, -1 off */
                static uint64_t from_ns, to_ns;
                static struct lkl_switch_event events[65536];
                const uint64_t now_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                if (state == 0) {
                    const char *spec = getenv("READY_LKL_SWITCH_TRACE");
                    const char *colon = spec ? strchr(spec, ':') : NULL;
                    state = -1;
                    if (colon && atof(colon + 1) > 0) {
                        from_ns = now_ns + (uint64_t)(atof(spec) * 1e9);
                        to_ns = from_ns + (uint64_t)(atof(colon + 1) * 1e9);
                        state = 1;
                    }
                }
                if (state == 1 && now_ns >= from_ns) { lkl_switch_trace_enable(1); state = 2; }
                if (state == 2) {
                    if (now_ns >= to_ns) { lkl_switch_trace_enable(0); state = 3; }
                    /* lkl_ops->time is CLOCK_MONOTONIC: bring it to CLOCK_UPTIME_RAW. */
                    struct timespec mono;
                    clock_gettime(CLOCK_MONOTONIC, &mono);
                    const int64_t shift = (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) -
                                          ((int64_t)mono.tv_sec * 1000000000 + mono.tv_nsec);
                    unsigned long count;
                    while ((count = lkl_switch_trace_read(events, 65536)) > 0)
                        for (unsigned long i = 0; i < count; ++i)
                            fprintf(stderr, "LKSW t=%lld prev=%d next=%d comm=%.16s\n",
                                    (long long)(((int64_t)events[i].ns + shift) / 1000), events[i].prev, events[i].next,
                                    events[i].comm);
                }
            }
            static unsigned irq_reports;
            if (irq_reports++ % 10 == 0) {
                char interrupts[2048] = {0};
                (void)sysfs_text("/proc/interrupts", interrupts, sizeof(interrupts));
                for (char *c = interrupts; *c; ++c) if (*c == '\n') *c = '|';
                fprintf(stderr, "READY_AMDGPU_INTERRUPTS %s\n", interrupts);
            }
        }
        {
            /* Power management state: forced level, profile, caps and DPM tables. */
            static unsigned pm_reports;
            if (pm_reports++ % 15 == 0) {
                static const char *const files[] = {"power_dpm_force_performance_level", "power_dpm_state", "pp_dpm_sclk",
                                                    "pp_dpm_mclk", "pp_dpm_socclk", "pp_dpm_fclk", "pp_dpm_dcefclk",
                                                    "pp_power_profile_mode", "pp_features", "pp_sclk_od", "pp_mclk_od",
                                                    "gpu_metrics"};
                for (size_t k = 0; k < sizeof(files) / sizeof(files[0]); ++k) {
                    char path[160], text[1536] = {0};
                    ready_host_snprintf(path, sizeof(path), AMDGPU_SYSFS "%s", files[k]);
                    long n = sysfs_text(path, text, sizeof(text));
                    if (k == sizeof(files) / sizeof(files[0]) - 1) { fprintf(stderr, "READY_AMDGPU_PM gpu_metrics bytes=%ld\n", n); continue; }
                    for (char *c = text; *c; ++c) if (*c == '\n') *c = '|';
                    fprintf(stderr, "READY_AMDGPU_PM %s(%ld)=%.1400s\n", files[k], n, text);
                }
                if (amd_sampler.hwmon[0]) {
                    static const char *const hw[] = {"power1_cap", "power1_cap_max", "power1_cap_default", "temp1_crit", "temp2_crit",
                                                     "in0_input", "freq1_input"};
                    for (size_t k = 0; k < sizeof(hw) / sizeof(hw[0]); ++k) {
                        char path[200], text[64] = {0};
                        ready_host_snprintf(path, sizeof(path), "%s%s", amd_sampler.hwmon, hw[k]);
                        long n = sysfs_text(path, text, sizeof(text));
                        for (char *c = text; *c; ++c) if (*c == '\n') *c = 0;
                        fprintf(stderr, "READY_AMDGPU_PM hwmon %s(%ld)=%s\n", hw[k], n, text);
                    }
                }
            }
        }
        if (amd_sampler.hwmon[0]) {
            /* Cooling as the driver sees it: control mode (0 none/full, 1 manual,
             * 2 automatic), duty cycle, measured and target speed, and the
             * temperatures the fan curve follows (edge, junction, memory). */
            char fan_path[160];
            unsigned long long value[9];
            static const char *const names[9] = {"pwm1_enable", "pwm1", "fan1_input", "fan1_target", "fan1_min",
                                                 "fan1_max", "temp1_input", "temp2_input", "temp3_input"};
            for (int k = 0; k < 9; ++k) {
                ready_host_snprintf(fan_path, sizeof(fan_path), "%s%s", amd_sampler.hwmon, names[k]);
                char text[32] = {0};
                value[k] = sysfs_text(fan_path, text, sizeof(text)) > 0 ? strtoull(text, NULL, 10) : ULLONG_MAX;
            }
            fprintf(stderr, "READY_AMDGPU_FAN mode=%lld pwm=%lld rpm=%lld target_rpm=%lld min_rpm=%lld max_rpm=%lld "
                    "edge_c=%.1f junction_c=%.1f mem_c=%.1f\n",
                    (long long)value[0], (long long)value[1], (long long)value[2], (long long)value[3],
                    (long long)value[4], (long long)value[5], value[6] == ULLONG_MAX ? -1.0 : value[6] / 1000.0,
                    value[7] == ULLONG_MAX ? -1.0 : value[7] / 1000.0, value[8] == ULLONG_MAX ? -1.0 : value[8] / 1000.0);
        }
        ready_linux_gpu_memory_stats memory = {0};
        (void)ready_linux_gpu_memory(amd_sampler.gpu, &memory);
        fprintf(stderr,
                "READY_AMDGPU t=%.1f sclk=%u mclk=%u sclk_avg=%llu mclk_avg=%llu busy=%llu%% vram_mib=%.0f vis_vram_mib=%.0f gtt_mib=%.0f "
                "pcie_rx_mib_s=%.1f pcie_tx_mib_s=%.1f mps=%llu power_w=%.1f temp_c=%.1f dma_regions=%llu "
                "dma_region_mib=%.0f\n",
                ready_elapsed_ms(start) / 1000.0, current_dpm_mhz(AMDGPU_SYSFS "pp_dpm_sclk"),
                current_dpm_mhz(AMDGPU_SYSFS "pp_dpm_mclk"), sclk_hz / 1000000, mclk_hz / 1000000,
                sysfs_u64(AMDGPU_SYSFS "gpu_busy_percent"),
                sysfs_u64(AMDGPU_SYSFS "mem_info_vram_used") / 1048576.0,
                sysfs_u64(AMDGPU_SYSFS "mem_info_vis_vram_used") / 1048576.0,
                sysfs_u64(AMDGPU_SYSFS "mem_info_gtt_used") / 1048576.0, received * mps / 1048576.0,
                sent * mps / 1048576.0, mps, power_uw / 1e6, temp_mc / 1000.0, memory.dma_regions,
                memory.dma_region_bytes / 1048576.0);
        /* Per DRM client (the Vulkan driver's render-node descriptors): what it
         * asked for in VRAM / visible VRAM / GTT and where it actually is. */
        for (int fd = 0; fd < 64; ++fd) {
            char path_fd[64], info[4096], line[512];
            ready_host_snprintf(path_fd, sizeof(path_fd), "/proc/self/fdinfo/%d", fd);
            if (sysfs_text(path_fd, info, sizeof(info)) <= 0 || !strstr(info, "drm-driver:\tamdgpu")) continue;
            size_t used = (size_t)ready_host_snprintf(line, sizeof(line), "READY_AMDGPU_CLIENT fd=%d", fd);
            for (char *row = info; row && *row && used < sizeof(line) - 64;) {
                char *next = strchr(row, '\n');
                if (next) *next++ = 0;
                if (!strncmp(row, "drm-memory-", 11) || !strncmp(row, "drm-total-", 10) ||
                    !strncmp(row, "drm-resident-", 13) || !strncmp(row, "amd-", 4)) {
                    char *colon = strchr(row, ':');
                    if (colon) {
                        *colon = 0;
                        char *value = colon + 1;
                        while (*value == '\t' || *value == ' ') ++value;
                        used += (size_t)ready_host_snprintf(line + used, sizeof(line) - used, " %s=%s", row, value);
                    }
                }
                row = next;
            }
            fprintf(stderr, "%s\n", line);
        }
        for (unsigned slept = 0; slept < amd_sampler.interval_ms && !atomic_load(&amd_sampler.stop); slept += 50) {
            usleep(50000);
            trace_drain();
        }
    }
    if (lkl_is_running()) trace_drain();   /* short runs: keep what was traced since the last pass */
    return NULL;
}
/* amdgpu power policy. Linux boots amdgpu in the BOOTUP_DEFAULT workload
 * profile; the Windows driver switches to its 3D profile while a game runs.
 * Ready runs games, so by default the 3D_FULL_SCREEN profile (found by name
 * in pp_power_profile_mode, which every powerplay/swsmu part lists) is
 * selected. Parts whose driver accepts a profile only in the "manual"
 * performance level (powerplay hwmgr: Polaris, Vega) get that level first;
 * clocks still follow the SMU's DPM within all levels.
 * READY_AMDGPU_POWER_PROFILE=off keeps the boot profile, =<n> picks profile n.
 * READY_AMDGPU_PERF_LEVEL=<auto|high|low|manual|profile_*> forces a level. */
static long amd_profile_index(const char *table, const char *name)
{
    for (const char *line = table; line && *line;) {
        const char *end = strchr(line, '\n');
        const size_t length = end ? (size_t)(end - line) : strlen(line);
        const char *hit = strstr(line, name);
        if (hit && (size_t)(hit - line) < length) {
            while (*line == ' ') ++line;
            if (*line >= '0' && *line <= '9') return strtol(line, NULL, 10);
        }
        line = end ? end + 1 : NULL;
    }
    return -1;
}
static void amd_power_policy(void)
{
    const char *level = getenv("READY_AMDGPU_PERF_LEVEL");
    const char *profile = getenv("READY_AMDGPU_POWER_PROFILE");
    if (level && level[0]) {
        long r = sysfs_write_text(AMDGPU_SYSFS "power_dpm_force_performance_level", level);
        fprintf(stderr, "READY_AMDGPU_POWER perf_level=%s result=%ld\n", level, r);
    }
    if (profile && !strcmp(profile, "off")) return;
    char table[1024] = {0};
    if (sysfs_text(AMDGPU_SYSFS "pp_power_profile_mode", table, sizeof(table)) <= 0) {
        fprintf(stderr, "READY_AMDGPU_POWER profile unavailable\n");
        return;
    }
    char wanted[16];
    if (profile && profile[0]) ready_host_snprintf(wanted, sizeof(wanted), "%s", profile);
    else {
        const long index = amd_profile_index(table, "3D_FULL_SCREEN");
        if (index < 0) { fprintf(stderr, "READY_AMDGPU_POWER profile 3D_FULL_SCREEN not listed\n"); return; }
        ready_host_snprintf(wanted, sizeof(wanted), "%ld", index);
    }
    long r = sysfs_write_text(AMDGPU_SYSFS "pp_power_profile_mode", wanted);
    const char *via = "direct";
    if (r == -22 && !(level && level[0])) {
        (void)sysfs_write_text(AMDGPU_SYSFS "power_dpm_force_performance_level", "manual");
        r = sysfs_write_text(AMDGPU_SYSFS "pp_power_profile_mode", wanted);
        via = "manual_level";
    }
    char now[1024] = {0};
    (void)sysfs_text(AMDGPU_SYSFS "pp_power_profile_mode", now, sizeof(now));
    const char *star = strchr(now, '*');
    const char *start = star;
    while (start && start > now && start[-1] != '\n') --start;
    fprintf(stderr, "READY_AMDGPU_POWER profile=%s result=%ld via=%s active=%.*s\n", wanted, r, via,
            star && start ? (int)(star - start + 1) : 4, star && start ? start : "none");
}
bool ready_linux_gpu_amd_sampler_start(ready_linux_gpu *gpu, ReadyTelemetryShared *session)
{
    if (!gpu || amd_sampler.running) return false;
    if (!session) amd_power_policy();
    const char *interval = getenv("READY_AMD_SAMPLE_MS");
    const bool log = interval && atoi(interval) > 0;
    ReadyTelemetryShared *telemetry = session ? session : ready_telemetry_shared();
    if (!log && !telemetry) return false;
    amd_sampler.gpu = gpu;
    amd_sampler.log = log;
    amd_sampler.telemetry = telemetry;
    amd_sampler.requested = 0;
    amd_sampler.interval_ms = log ? (unsigned)atoi(interval) : 1000;
    prepare_amd_sensors();
    amd_sampler.sample = amd_sampler.initial;
    ready_sensors_begin_title(&amd_sampler.sample);
    if (telemetry) {
        ready_telemetry_gpu_begin(telemetry);
        telemetry->gpu_vendor = ready_linux_gpu_vendor(gpu);
        telemetry->gpu_device = ready_linux_gpu_device(gpu);
        telemetry->gpu_writer_pid = (uint32_t)getpid();
        memcpy(telemetry->gpu_driver, amd_sampler.sample.driver, sizeof(telemetry->gpu_driver));
        memcpy(&telemetry->gpu_block, &amd_sampler.sample.data, offsetof(ReadyTelemetryGPUBlock, request));
        ready_telemetry_gpu_end(telemetry, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    }
    if (telemetry && amd_sampler.hwmon[0]) ready_gpu_tuning_start_amd(AMDGPU_SYSFS, amd_sampler.hwmon);
    atomic_store(&amd_sampler.stop, false);
    amd_sampler.running = pthread_create(&amd_sampler.thread, NULL, log ? amd_sampler_main : amd_telemetry_main, NULL) == 0;
    fprintf(stderr, "READY_AMDGPU sampler=%d interval_ms=%u hwmon=%s\n", amd_sampler.running, amd_sampler.interval_ms,
            amd_sampler.hwmon[0] ? amd_sampler.hwmon : "none");
    return amd_sampler.running;
}
/* Stop before Linux goes away. The emergency path does not wait for the
 * thread (it may be inside a one-second pcie_bw read). */
void ready_linux_gpu_amd_sampler_stop(bool wait)
{
    if (!amd_sampler.running) return;
    atomic_store(&amd_sampler.stop, true);
    if (wait) pthread_join(amd_sampler.thread, NULL);
    else pthread_detach(amd_sampler.thread);
    amd_sampler.running = false;
    /* Settings back to the card's defaults; not on the emergency path (the
     * device is about to be reset and the thread may still be inside it). */
    if (wait) ready_gpu_tuning_restore();
}

/* READY_LINUX_GPU_DRM_DUMP=1: the KMS connectors Linux sees (status, modes,
 * EDID size). Each round forces a detect; a monitor that is slow to wake is
 * retried for READY_LINUX_GPU_DRM_WAIT_MS (default 10000). */
static void drm_dump_connectors(void)
{
    const char *on = getenv("READY_LINUX_GPU_DRM_DUMP");
    if (!on || on[0] != '1') return;
    const char *wait_env = getenv("READY_LINUX_GPU_DRM_WAIT_MS");
    const unsigned wait_ms = wait_env && atoi(wait_env) > 0 ? (unsigned)atoi(wait_env) : 10000;
    for (unsigned waited = 0;; waited += 1000) {
        unsigned connectors = 0, connected = 0;
        long dir = lkl_sys_open("/sys/class/drm", LKL_O_RDONLY | LKL_O_DIRECTORY, 0);
        if (dir < 0) { fprintf(stderr, "READY_DRM no /sys/class/drm (%ld)\n", dir); return; }
        char buffer[4096];
        long count;
        while ((count = lkl_sys_getdents64((unsigned)dir, (void *)buffer, sizeof(buffer))) > 0) {
            for (long offset = 0; offset < count;) {
                uint16_t length;
                memcpy(&length, buffer + offset + 16, 2);
                const char *name = buffer + offset + 19;
                offset += length;
                if (strncmp(name, "card", 4) || !strchr(name, '-')) continue;
                ++connectors;
                char path[160], status[32] = {0}, modes[512] = {0}, enabled[16] = {0};
                ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/status", name);
                long fd = lkl_sys_open(path, LKL_O_WRONLY, 0);
                if (fd >= 0) { (void)lkl_sys_write((unsigned)fd, "detect", 6); (void)lkl_sys_close((unsigned)fd); }
                (void)sysfs_text(path, status, sizeof(status));
                ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/enabled", name);
                (void)sysfs_text(path, enabled, sizeof(enabled));
                ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/modes", name);
                (void)sysfs_text(path, modes, sizeof(modes));
                for (char *c = modes; *c; ++c) if (*c == '\n') *c = ' ';
                for (char *c = status; *c; ++c) if (*c == '\n') *c = 0;
                for (char *c = enabled; *c; ++c) if (*c == '\n') *c = 0;
                char edid[2048];
                ready_host_snprintf(path, sizeof(path), "/sys/class/drm/%s/edid", name);
                const long edid_bytes = sysfs_text(path, edid, sizeof(edid));
                if (!strcmp(status, "connected")) ++connected;
                fprintf(stderr, "READY_DRM connector=%s status=%s enabled=%s edid_bytes=%ld modes=%.300s\n", name, status,
                        enabled, edid_bytes > 0 ? edid_bytes : 0, modes);
            }
        }
        (void)lkl_sys_close((unsigned)dir);
        fprintf(stderr, "READY_DRM connectors=%u connected=%u waited_ms=%u\n", connectors, connected, waited);
        if (connected || waited >= wait_ms) return;
        usleep(1000000);
    }
}

static int shutdown_gpu(ready_linux_gpu *gpu)
{
    rescue_disarm();
    if (gpu->bridge.dma_frozen) {
        fprintf(stderr, "READY_LINUX_GPU DMA retirement unconfirmed, backing retained\n");
        return -1;
    }
    ready_lkl_quiesce_host_tasks();
    blank_monitor_if_possible(gpu);
    firmware_stop();
    if (gpu->lkl_initialized && lkl_is_running()) dump_linux_file("/proc/interrupts");
    if (unload_modules(gpu) != 0) {
        /* A module that will not unload must not keep the device exported
         * past this process (OpenPCI would quarantine it): release it the
         * crash-path way instead. */
        fprintf(stderr, "READY_LINUX_GPU unload_failed: emergency release\n");
        const int released = emergency_release(gpu);
        fprintf(stderr, "READY_LINUX_GPU unload_failed released=%d\n", released == 0);
        return released == 0 ? 0 : -1;
    }
    if (gpu->lkl_initialized && lkl_is_running()) {
        int halted = lkl_sys_halt();
        fprintf(stderr, "READY_LINUX_GPU lkl_halt=%d\n", halted);
        if (halted != 0) return -1;
    }
    /* The bridge's uninstall unregisters DMA: stop the function's DMA first. */
    if (gpu->bridge.dma_frozen ||
        (gpu->bridge.dma_window && !stop_bus_mastering(gpu, "before bridge uninstall"))) return -1;
    if (gpu->bridge_installed && lkl_openpci_bridge_uninstall(&gpu->bridge) != 0) return -1;
    gpu->bridge_installed = false;
    opci_status status;
    bool released = false;
    if (gpu->bridge.dma_window) {
        if (gpu->bridge.bar_export_attempted) {
            uint32_t command = 0;
            status = opci_config_read(gpu->device, 4, 2, &command);
            if (status == OPCI_OK)
                status = opci_config_write(gpu->device, 4, 2, command & ~UINT32_C(6));
            if (status != OPCI_OK) { report(gpu->device, "disable_command", status); return -1; }
            uint64_t signature[8] = {0};
            if (openpci_direct_bar_sign("builtin", DIRECT_BAR_RETIRE_DOMAIN,
                                       gpu->challenge, signature) != 0) return -1;
            status = opci_direct_bar_retire(gpu->device, signature);
            if (status != OPCI_OK) { report(gpu->device, "direct_bar_retire", status); return -1; }
            fprintf(stderr, "READY_LINUX_GPU bar_retired=1\n");
        }
        status = opci_warm_release_flr(gpu->device, &gpu->bridge.dma_window);
        if (status != OPCI_OK) { report(gpu->device, "flr_release", status); return -1; }
        released = true;
        fprintf(stderr, "READY_LINUX_GPU flr_released=1\n");
    }
    if (gpu->bridge.dma_regions) lkl_openpci_bridge_dispose_records(&gpu->bridge);
    if (gpu->lkl_initialized) { lkl_cleanup(); gpu->lkl_initialized = false; }
    if (gpu->bridge.manage_memory) ready_driver_memory_stop();
    if (!released) {
        status = OPCI_E_UNSAFE;
        for (int attempt = 0; attempt < 5 && status != OPCI_OK; ++attempt) {
            status = opci_release(gpu->device);
            if (status != OPCI_OK) sleep(1);
        }
        if (status != OPCI_OK) { report(gpu->device, "device_release", status); return -1; }
    }
    opci_dma_stats stats;
    if (opci_dma_snapshot(gpu->device, &stats) == OPCI_OK)
        fprintf(stderr, "READY_DMA limit=%" PRIu64 " reserve=%" PRIu64 " peak=%" PRIu64
                " margin_min=%" PRIu64 " refusals=%" PRIu64 " residual=%" PRIu64 " uncertain=%" PRIu64 "\n",
                stats.limit, stats.reserve, stats.peak, stats.limit - stats.reserve - stats.peak,
                stats.refused, stats.charged, stats.uncertain);
    fprintf(stderr, "READY_LINUX_GPU openpci_released=1\n");
    (void)opci_close(&gpu->device);
    if (gpu->execmem) lkl_host_execmem_release_arena();
    lkl_host_vmap_release_all();
    return 0;
}

/* READY_LKL_SEMSTATS=<ms>: how long macOS takes to run a Linux task after
 * Linux switched to it (each context switch hands over between two host
 * threads): wakes per second, average and maximum, and the distribution. */
void lkl_host_sem_wake_stats(unsigned long long out[13], int reset_max);
static void *semstats_main(void *argument)
{
    const unsigned interval_ms = (unsigned)(uintptr_t)argument;
    pthread_setname_np("ready.linux.semstats");
    unsigned long long last[13] = {0};
    lkl_host_sem_wake_stats(last, 1);
    for (;;) {
        usleep(interval_ms * 1000);
        unsigned long long now[13];
        lkl_host_sem_wake_stats(now, 1);
        const unsigned long long wakes = now[0] - last[0];
        fprintf(stderr, "READY_LKL_SEM wakes_s=%.0f avg_us=%.1f max_us=%.0f wait_ms_per_s=%.1f "
                "below_us(5,10,20,50,100,200,500,1000,5000,more)=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                wakes * 1000.0 / interval_ms, wakes ? (now[1] - last[1]) / 1000.0 / wakes : 0, now[2] / 1000.0,
                (now[1] - last[1]) / 1e6 * 1000.0 / interval_ms, now[3] - last[3], now[4] - last[4], now[5] - last[5],
                now[6] - last[6], now[7] - last[7], now[8] - last[8], now[9] - last[9], now[10] - last[10],
                now[11] - last[11], now[12] - last[12]);
        memcpy(last, now, sizeof(last));
    }
    return NULL;
}

#ifdef READY_LKL_CONTROL_PROFILE
#include "../SharedLKL/ExportReserve.h"
static int export_retire(void *bridge, uint64_t address, uint64_t bytes)
{ return lkl_openpci_bridge_release_ram(bridge, address, bytes); }
#endif
int ready_linux_gpu_start(const ready_linux_gpu_config *config, ready_linux_gpu **output)
{
    if (!config || !output || *output) return -1;
    ready_dma_policy policy;
    const char *command = config->kernel_command_line;
    if (!ready_dma_configure(&policy) ||
        (command && config->extra_command_line && *config->extra_command_line) ||
        !(command ? ready_dma_validate_command(&policy, command, true)
                  : ready_dma_kernel_options(&policy, config->extra_command_line))) {
        fprintf(stderr, "READY_LINUX_GPU invalid RAM, DMA or kernel options\n");
        return -1;
    }
    ready_linux_gpu *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) return -1;
    gpu->modules = config->modules;
    /* The OpenPCI DEXT endpoint for this vendor, opened directly. */
    opci_device_info endpoint;
    opci_status status = find_gpu_endpoint(config->vendor_id, &endpoint);
    if (status == OPCI_OK) status = opci_open(&endpoint, &gpu->device);
    if (status != OPCI_OK) {
        report(gpu->device, "find_open", status);
        free(gpu);
        return -1;
    }
    fprintf(stderr, "READY_LINUX_GPU openpci_endpoint=0x%llx pci=0x%llx device=%04x:%04x generation=%llu direct=1"
            " simulated=%d\n",
            (unsigned long long)endpoint.registry_id, (unsigned long long)endpoint.pci_registry_id,
            endpoint.vendor_id, endpoint.device_id, (unsigned long long)opci_generation(gpu->device),
            opci_simulated(gpu->device));
    /* Before claiming, nothing needs releasing beyond the handles. */
    uint64_t signature[8] = {0};
    status = opci_direct_bar_challenge(gpu->device, gpu->challenge);
    if (status == OPCI_OK && openpci_direct_bar_sign("builtin", DIRECT_BAR_AUTHORIZE_DOMAIN,
                                                      gpu->challenge, signature) != 0)
        status = OPCI_E_UNSAFE;
    if (status == OPCI_OK) status = opci_direct_bar_authorize(gpu->device, signature);
    if (status == OPCI_OK) status = opci_claim(gpu->device);
    if (status != OPCI_OK) {
        report(gpu->device, "authorize_claim", status);
        if (opci_close(&gpu->device) != OPCI_OK) {
            fprintf(stderr, "READY_LINUX_GPU owner_retained after uncertain claim\n");
            /* The device's lifetime is protected by the OpenPCI owner view.
             * No bridge, RAM or GPU worker exists at this point. */
            free(gpu);
            return -2;
        }
        free(gpu);
        return -1;
    }
    /* Claimed: from here every failure goes through shutdown_gpu. */
    rescue_arm(gpu);
    fprintf(stderr, "READY_LINUX_GPU openpci_claimed=1\n");
    /* The DEXT opens a session with 512 MiB and takes another ceiling only
     * before the first registration. Memory is mapped as Linux uses it and goes
     * back when it rests, so the ceiling itself takes nothing from the Mac. */
    status = opci_raise_dma_budget(gpu->device, policy.budget);
    if (status == OPCI_E_UNSUPPORTED) fprintf(stderr, "READY_LINUX_GPU this DEXT keeps its own DMA ceiling\n");
    else if (status != OPCI_OK) { report(gpu->device, "dma_raise", status); goto fail; }
    const uint64_t cap = ready_dma_limit(opci_max_dma_bytes(gpu->device), policy.budget);
    uint64_t window_charge;
    if (!ready_dma_charge(0, policy.window, &window_charge) ||
        !ready_dma_fits(cap, 0, window_charge) || !opci_max_dma_regions(gpu->device)) {
        fprintf(stderr, "READY_LINUX_GPU DMA window exceeds available capacity\n");
        goto fail;
    }
    status = opci_set_dma_budget(gpu->device, cap);
    if (status != OPCI_OK) { report(gpu->device, "dma_budget", status); goto fail; }
    const unsigned long ram_mb = policy.ram / READY_DMA_MIB;
    const char *extra = config->extra_command_line ? config->extra_command_line : "";
    int length = command
        ? ready_host_snprintf(gpu->command_line, sizeof(gpu->command_line), "%s", command)
        : ready_host_snprintf(gpu->command_line, sizeof(gpu->command_line),
                              "mem=%luM loglevel=4 noirqdebug %s", ram_mb, extra);
    if (length < 0 || (size_t)length >= sizeof(gpu->command_line)) goto fail;
    if (endpoint.vendor_id == 0x1002) {
        /* GTT is a policy on useful pages, not an additional DMA registration.
         * Static mode already maps all of RAM. */
        const uint64_t maximum = policy.dynamic ? ready_dma_gtt_limit(&policy, cap) : ram_mb;
        if (maximum < 256 || policy.gtt_mib > maximum) {
            fprintf(stderr, "READY_LINUX_GPU incompatible GTT and DMA budgets\n");
            goto fail;
        }
        if (!policy.gtt_in_cmdline) {
            const uint64_t gtt = policy.gtt_mib ? policy.gtt_mib : (maximum < 1760 ? maximum : 1760);
            const size_t room = sizeof(gpu->command_line) - length;
            int n = ready_host_snprintf(gpu->command_line + length, room, " amdgpu.gttsize=%llu",
                                        (unsigned long long)gtt);
            if (n < 0 || (size_t)n >= room) goto fail;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fprintf(stderr, "READY_LINUX_GPU ram_mb=%lu dma_budget=%llu dma_reserve=%llu\n", ram_mb,
            (unsigned long long)cap, (unsigned long long)ready_dma_reserve(cap));
    fprintf(stderr, "READY_LINUX_GPU step=preflight\n");
    status = opci_flr_preflight(gpu->device);
    if (status == OPCI_E_UNSUPPORTED) {
        /* No FLR on this function (AMD GPUs): reset the slot instead. */
        status = opci_group_preflight_pin(gpu->device);
        fprintf(stderr, "READY_LINUX_GPU reset=group status=%d\n", status);
        /* The GPU is not reset at release (see opci_group_preflight_pin):
         * Linux's shutdown leaves amdgpu ready for a warm re-init. */
    } else if (status == OPCI_OK) {
        fprintf(stderr, "READY_LINUX_GPU reset=flr\n");
    }
    if (status == OPCI_OK) status = opci_restore_bars(gpu->device);
    if (status != OPCI_OK) { report(gpu->device, "preflight_restore_bars", status); goto fail; }
    fprintf(stderr, "READY_LINUX_GPU step=execmem\n");
    if (lkl_host_execmem_reserve_near() != 0) goto fail;
    gpu->execmem = true;
    fprintf(stderr, "READY_LINUX_GPU step=bridge_install\n");
    if (lkl_openpci_bridge_install(&gpu->bridge, gpu->device, &policy) != 0) goto fail;
    gpu->bridge.amd_gtt = endpoint.vendor_id == 0x1002;
    gpu->bridge_installed = true;
    gpu->bridge.manage_memory = ready_driver_memory_start(&lkl_host_ops);
    if (gpu->bridge.manage_memory) {
        ready_driver_pin_control(gpu);
        ready_driver_pin_control(gpu->bridge.dma_regions);
        ready_driver_pin_control(gpu->device);
    }
    /* Linux boots without the device; it is attached once sysfs, devtmpfs
     * and the firmware helper are up (drivers built into the kernel bind at
     * that moment). */
    gpu->bridge.defer_add = true;
    /* This subsystem always maps the device's own BARs (the authorized
     * direct export above); never the bridge's synthetic addresses. */
    gpu->bridge.direct_bar = true;
    rescue_arm(gpu);
    static uint64_t reserved_ram;
    if (reserved_ram && policy.ram > reserved_ram) goto fail;
    if (!reserved_ram) {
        if (lkl_darwin_mmu_reserve((void *)(uintptr_t)READY_LKL_USER_BASE,
                                   (size_t)(READY_LKL_KERNEL_BASE - READY_LKL_USER_BASE)) != 0) goto fail;
        /* Linux's kernel addresses are host addresses too: RAM from
         * READY_LKL_KERNEL_BASE, then (after an 8 MiB hole) vmalloc, ioremap
         * and module space growing up from the end of RAM. Reserve RAM plus
         * a generous vmalloc span before Wine starts, so the host never puts
         * its own memory where Linux will map pages (and vfree never takes a
         * host allocation away). Allocations past the span still never
         * overwrite host memory: they fail instead. */
        const size_t kernel_span = ((size_t)ram_mb << 20) + READY_LKL_VMALLOC_RESERVE;
        if (lkl_darwin_mmu_reserve((void *)(uintptr_t)READY_LKL_KERNEL_BASE, kernel_span) != 0) goto fail;
        fprintf(stderr, "READY_LINUX_GPU reserved user=0x%llx-0x%llx kernel=0x%llx-0x%llx\n",
                (unsigned long long)READY_LKL_USER_BASE, (unsigned long long)READY_LKL_KERNEL_BASE,
                (unsigned long long)READY_LKL_KERNEL_BASE,
                (unsigned long long)(READY_LKL_KERNEL_BASE + kernel_span));
        reserved_ram = policy.ram;
    }
    fprintf(stderr, "READY_LINUX_GPU step=lkl_init\n");
    if (lkl_host_ops.panic != rescue_aware_panic) {
        lkl_host_panic = lkl_host_ops.panic;
        lkl_host_ops.panic = rescue_aware_panic;
    }
    ready_lkl_install_host_tls(&lkl_host_ops);
#ifdef READY_LKL_CONTROL_PROFILE
    {
        /* Pages that isolated clients may map, outside the fixed DMA window. */
        const size_t length = strlen(gpu->command_line), room = sizeof(gpu->command_line) - length;
        uint64_t exported;
        if (!ready_dma_option("READY_LKL_EXPORT_MB", 64, 2, 2048, &exported) ||
            rk_export_prepare(&lkl_host_ops, export_retire, &gpu->bridge) != 0 ||
            ready_host_snprintf(gpu->command_line + length, room, " lkl_export=%lluM",
                                (unsigned long long)exported) >= (int)room) goto fail;
    }
#endif
    if (lkl_init(&lkl_host_ops) != 0) goto fail;
    gpu->lkl_initialized = true;
    fprintf(stderr, "READY_LINUX_GPU step=start_kernel cmdline=%s\n", gpu->command_line);
    int linux_status = lkl_start_kernel("%s", gpu->command_line);
    fprintf(stderr, "READY_LINUX_GPU lkl_start_kernel=%d\n", linux_status);
    if (linux_status != 0) goto fail;
    {
        /* Linux's wall clock = macOS's, as on a PC. LKL boots it at the host's monotonic time
         * (seconds since the Mac started), while the Linux libraries read CLOCK_REALTIME from
         * macOS (epoch). NVIDIA's kernel module keeps the GPU timer on Linux's wall clock and the
         * user-space driver converts GPU timestamps through its own CLOCK_REALTIME: with the two
         * apart by ~56 years it drops them and stamps the CPU time instead (Reflex timings, RTX
         * 3090, 2026-12-10). Before any driver loads. READY_LINUX_REALTIME_SYNC=0 leaves it. */
        const char *sync = getenv("READY_LINUX_REALTIME_SYNC");
        if (!(sync && sync[0] == '0')) {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            struct __lkl__kernel_timespec wall = {.tv_sec = now.tv_sec, .tv_nsec = now.tv_nsec};
            const long result = lkl_sys_clock_settime(0 /* CLOCK_REALTIME */, &wall);
            fprintf(stderr, "READY_LINUX_GPU realtime_sync=%ld\n", result);
        }
    }
    user_fault_install();
    {
        /* Linux's RAM is one host descriptor; Wine manages descriptors by
         * number and has closed a low one under it (LKL then panics on the
         * next mapping). Keep it high and close-on-exec; the host checks
         * ready_linux_gpu_protected_fd_v1 before closing descriptors. */
        const int moved = lkl_host_shmem_move(900);
        fprintf(stderr, "READY_LINUX_GPU shmem_fd=%d\n", moved >= 0 ? moved : lkl_host_shmem_fd());
    }
    (void)lkl_sys_mkdir("/sys", 0755);
    (void)lkl_sys_mkdir("/proc", 0755);
    (void)lkl_sys_mkdir("/dev", 0755);
    (void)lkl_sys_mkdir("/tmp", 01777);
    if (lkl_sys_mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 ||
        lkl_sys_mount("proc", "/proc", "proc", 0, NULL) != 0) goto fail;
    {
        long devtmpfs = lkl_sys_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        fprintf(stderr, "READY_LINUX_GPU devtmpfs=%ld\n", devtmpfs);
    }
    {
        /* A Linux process starts with descriptors 0, 1 and 2 open (standard
         * input, output, error); libraries never get them for their own
         * files, and some treat 0 as "no descriptor". Linux's task here has
         * none, so the first device a driver opened became descriptor 0.
         * Occupy them as a process would; the ELF loader sends writes to 1
         * and 2 to the host's standard output and error. */
        long standard[3] = {-1, -1, -1};
        for (int i = 0; i < 3; ++i) {
            standard[i] = lkl_sys_open("/dev/null", LKL_O_RDWR, 0);
            if (standard[i] > 2) { (void)lkl_sys_close((unsigned int)standard[i]); break; }
        }
        fprintf(stderr, "READY_LINUX_GPU stdio fds=%ld,%ld,%ld\n", standard[0], standard[1], standard[2]);
    }
    firmware_start(config, gpu);
    if (config->nvidia_firmware_dir && lkl_stage_nvidia_firmware(config->nvidia_firmware_dir) != 0)
        goto fail;
    fprintf(stderr, "READY_LINUX_GPU step=attach\n");
    if (lkl_openpci_bridge_attach(&gpu->bridge) != 0) goto fail;
    long vendor = read_sysfs_hex("/sys/bus/pci/devices/0000:00:00.0/vendor");
    long device = read_sysfs_hex("/sys/bus/pci/devices/0000:00:00.0/device");
    fprintf(stderr, "READY_LINUX_GPU pci=0000:00:00.0 vendor=0x%lx device=0x%lx\n", vendor, device);
    if (vendor != endpoint.vendor_id || device < 0) goto fail;
    gpu->vendor = (uint16_t)vendor;
    gpu->device_id = (uint16_t)device;
    if (lkl_openpci_bridge_start_probe(&gpu->bridge) != 0) goto fail;
    {
        char driver[128] = {0};
        long length = lkl_sys_readlinkat(LKL_AT_FDCWD, "/sys/bus/pci/devices/0000:00:00.0/driver", driver,
                                         sizeof(driver) - 1);
        fprintf(stderr, "READY_LINUX_GPU bound_driver=%s\n", length > 0 ? strrchr(driver, '/') + 1 : "(none)");
    }
    for (size_t i = 0; i < config->module_count; ++i) {
        if (load_module(&config->modules[i]) != 0) goto fail;
        gpu->loaded_modules = i + 1;
    }
    if (config->module_count) {
        /* Where each module's code lives: crash reports then symbolize. */
        char modules[2048] = {0};
        (void)sysfs_text("/proc/modules", modules, sizeof(modules));
        for (char *c = modules; *c; ++c) if (*c == '\n') *c = '|';
        fprintf(stderr, "READY_LINUX_GPU modules %s\n", modules);
        for (size_t i = 0; i < config->module_count; ++i) {
            char path[160], text[64] = {0};
            ready_host_snprintf(path, sizeof(path), "/sys/module/%s/sections/.text", config->modules[i].name);
            if (sysfs_text(path, text, sizeof(text)) > 0) {
                for (char *c = text; *c; ++c) if (*c == '\n') *c = 0;
                fprintf(stderr, "READY_LINUX_GPU module_text %s=%s\n", config->modules[i].name, text);
                if (module_text_count < sizeof(module_texts) / sizeof(module_texts[0])) {
                    module_texts[module_text_count].name = config->modules[i].name;
                    module_texts[module_text_count++].text = (uintptr_t)strtoull(text, NULL, 16);
                }
            }
        }
    }
    if (config->create_nodes && config->create_nodes(config->node_context) != 0) goto fail;
    pcie_report(gpu);
    drm_dump_connectors();
    {
        const char *semstats = getenv("READY_LKL_SEMSTATS");
        if (semstats && atoi(semstats) >= 100) {
            pthread_t thread;
            if (pthread_create(&thread, NULL, semstats_main, (void *)(uintptr_t)atoi(semstats)) == 0) pthread_detach(thread);
        }
    }
    *output = gpu;
    return 0;
fail:
    fprintf(stderr, "READY_LINUX_GPU start_failed\n");
    if (shutdown_gpu(gpu) != 0) {
        fprintf(stderr, "READY_LINUX_GPU owner_retained after start failure\n");
        return -2; /* deliberately leaked: OpenPCI did not acknowledge */
    }
    free(gpu);
    return -1;
}

uint16_t ready_linux_gpu_vendor(const ready_linux_gpu *gpu) { return gpu ? gpu->vendor : 0; }
uint16_t ready_linux_gpu_device(const ready_linux_gpu *gpu) { return gpu ? gpu->device_id : 0; }

int ready_linux_gpu_stop(ready_linux_gpu **gpu)
{
    if (!gpu || !*gpu) return 0;
    if (shutdown_gpu(*gpu) != 0) {
        fprintf(stderr, "READY_LINUX_GPU owner_retained\n");
        return -1;
    }
    free(*gpu);
    *gpu = NULL;
    return 0;
}

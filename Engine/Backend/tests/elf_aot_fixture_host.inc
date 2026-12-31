/* SPDX-License-Identifier: GPL-3.0-only */
/* elf_aot_probe.c: the host's side of elf_aot_fixture.c. */
#include <sys/wait.h>
#include <unwind.h>
static void trapped(int number, siginfo_t *info, void *context)
{
    if (!ready_linux_elf_signal_v1(number, info, context)) fault(number, info, context);
}
static atomic_ulong shaken;
static void shake(int number) { (void)number; atomic_fetch_add(&shaken, 1); }
static long (*fixture_x18)(long);
static atomic_long lost_x18;
static void *keep_x18(void *unused) { (void)unused; atomic_fetch_add(&lost_x18, fixture_x18(4000)); return NULL; }

#ifdef READY_ELF_AOT
static void slot_handler(int number, void *info, struct linux_ucontext *context)
{
    (void)number; (void)info;
    CHECK(context->regs[18] == 0x4321, "x18 of the interrupted code %#llx", context->regs[18]);
    *elf_x18_slot() = 0x7777;
    context->regs[0] = 77;
    context->pc += 4;
}
#endif

static long (*fixture_registers)(void);
static void *two_calls(void *values) { for (int i = 0; i < 2; ++i) ((long *)values)[i] = fixture_registers(); return NULL; }

/* Counts this library's frames between two of the host: here, and main() after them. */
static _Unwind_Reason_Code step(struct _Unwind_Context *context, void *data)
{
    const uintptr_t at = _Unwind_GetIP(context);
    *(int *)data += at >= elf_ranges[0].start && at < elf_ranges[0].end;
    return _URC_NO_REASON;
}
static int walk(void)
{
    int frames = 0;
    (void)_Unwind_Backtrace(step, &frames);
    return frames;
}

static void fixture(const char *path, bool aborts)
{
    static struct loaded_elf image;
    unresolved_soft = true;
    CHECK(!elf_load_image(path, &image), "load");
    if (wrong) return;
    elf_run_initializers(&image);
    if (aborts) (void)((int (*)(int))elf_symbol(&image, "fixture_abort"))(1); /* says where, and ends here */
#define CALL(type, name, ...) ((type (*)(__VA_ARGS__))elf_symbol(&image, name))
    int result;
#ifdef READY_ELF_AOT
    const int sealed = 1;
#else
    const int sealed = 0;
#endif
    CHECK(!(result = CALL(int, "fixture_basics", int)(sealed)), "basics=%d", result);
    CHECK(!(result = CALL(int, "fixture_callbacks", void)()), "callbacks=%d", result);
    CHECK(!(result = CALL(int, "fixture_threads", void)()), "threads=%d", result);
    const char *const *const *names = elf_symbol(&image, "all_names");
    CHECK(names && !strcmp(**names, "relative"), "data");

    /* A child has the slot and the variables of the thread that made it. */
    const pid_t child = fork();
    if (!child) _exit(CALL(long, "fixture_x18", long)(50) != 0 || CALL(long, "read_tls", void)() != 2);
    CHECK(child > 0 && waitpid(child, &result, 0) == child && result == 0, "fork=%d status=%#x", child, result);

    /* On a new thread the first call makes the block and the second takes the short way: both keep the registers. */
    fixture_registers = CALL(long, "fixture_tls_registers", void);
    pthread_t fresh;
    long values[2] = {0};
    pthread_create(&fresh, NULL, two_calls, values);
    pthread_join(fresh, NULL);
#ifndef LEGACY_X18 /* that one keeps what the ABI asks for, which the flags are not */
    CHECK(values[0] == 0x1234 && values[1] == 0x1234, "tls registers first=%#lx second=%#lx", values[0], values[1]);
#endif

    result = CALL(int, "fixture_deep", int, int (*)(void))(5, walk);
    CHECK(result == 5006, "unwound=%d", result);

#ifndef LEGACY_X18 /* there the calls out of a library go through generated code that no unwinder can pass */
    CHECK(!(result = CALL(int, "fixture_exception", void)()), "exception=%d", result);
#endif

    const struct sigaction act = {.sa_sigaction = trapped, .sa_flags = SA_SIGINFO};
    (void)sigaction(SIGTRAP, &act, NULL);
    CHECK(!CALL(int, "fixture_handle", void)() && CALL(long, "fixture_trap", void)() == 5, "a library's own handler");
#ifdef READY_ELF_AOT
    /* The handler uses the slot of x18 as translated code does. The code it interrupted must not notice. */
    const struct linux_sigaction uses_slot = {.handler = (uint64_t)(uintptr_t)slot_handler, .flags = LINUX_SA_SIGINFO};
    CHECK(!linux_sigaction_set(5, &uses_slot, NULL), "sigaction");
    *elf_x18_slot() = 0x4321;
    CHECK(CALL(long, "fixture_trap", void)() == 77 && *elf_x18_slot() == 0x4321, "the slot after a handler %#llx", *elf_x18_slot());
#endif
#ifdef READY_ELF_AOT
    CHECK(CALL(long, "fixture_cache", void)() == LINUX_CTR_EL0, "CTR_EL0");
#endif

    const struct sigaction noise = {.sa_handler = shake, .sa_flags = SA_RESTART};
    (void)sigaction(SIGALRM, &noise, NULL);
    const struct itimerval often = {{0, 100}, {0, 100}}, never = {{0, 0}, {0, 0}};
    (void)setitimer(ITIMER_REAL, &often, NULL);
    fixture_x18 = CALL(long, "fixture_x18", long);
    pthread_t threads[8];
    for (unsigned i = 0; i < 8; ++i) pthread_create(&threads[i], NULL, keep_x18, NULL);
    for (unsigned i = 0; i < 8; ++i) pthread_join(threads[i], NULL);
    (void)setitimer(ITIMER_REAL, &never, NULL);
    printf("X18 lost=%ld of=%d signals=%lu\n", atomic_load(&lost_x18), 8 * 4000, atomic_load(&shaken));
    CHECK(!atomic_load(&lost_x18), "x18 lost");
#ifdef READY_ELF_AOT
    CHECK(!foreign_code(), "executable memory that no image owns");
#endif
}

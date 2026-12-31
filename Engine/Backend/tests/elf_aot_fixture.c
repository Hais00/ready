/* SPDX-License-Identifier: GPL-3.0-only
 * A small Linux library with what the ELF loader must provide, for elf_aot_probe.c. Built by test_elf_aot.py with
 * clang --target=aarch64-linux-gnu -shared and no C library: every import is the loader's answer. */
typedef unsigned long size_t;
typedef long intptr_t;
typedef unsigned int uint32_t;
typedef unsigned long uint64_t;
#define PUBLIC __attribute__((visibility("default")))
#define NULL ((void *)0)

extern void *malloc(size_t);
extern void free(void *);
extern int snprintf(char *, size_t, const char *, ...);
extern int strcmp(const char *, const char *);
extern void qsort(void *, size_t, size_t, int (*)(const void *, const void *));
extern int pthread_create(uint64_t *, const void *, void *(*)(void *), void *);
extern int pthread_join(uint64_t, void **);
extern int pthread_key_create(uint32_t *, void (*)(void *));
extern int pthread_setspecific(uint32_t, const void *);
extern int _setjmp(uint64_t *) __attribute__((returns_twice));
extern void longjmp(uint64_t *, int) __attribute__((noreturn));
extern int sigaction(int, const void *, void *);
extern void *mmap(void *, size_t, int, int, int, long);
extern int mprotect(void *, size_t, int);
extern int *__errno_location(void);
extern void abort(void) __attribute__((noreturn));
extern long ready_fixture_nobody_has_this(long);
extern long ready_fixture_weak(void) __attribute__((weak));

PUBLIC __thread long tls_number = 0x1234;
static __thread char tls_zero[200];
static int constructed;
__attribute__((constructor)) static void first(void) { constructed += 1; }
__attribute__((constructor)) static void second(void) { constructed += 10; }

/* Values that only the loader's relocations can give. */
static const char *const names[] = {"relative", "pointer"};
PUBLIC const char *const *const all_names = names;

PUBLIC int fixture_basics(int sealed)
{
    if (constructed != 11) return 1;
    if (strcmp(all_names[1], "pointer")) return 2;
    char text[128];
    /* Nine arguments after the format: registers first, then the stack, which Darwin does otherwise. */
    snprintf(text, sizeof(text), "%d %s %d %ld %d %s %d %d %d", 1, "two", 3, 4l, 5, "six", 7, 8, 9);
    if (strcmp(text, "1 two 3 4 5 six 7 8 9")) return 3;
    if (ready_fixture_weak) return 4;
    if (ready_fixture_nobody_has_this(5) != -1 || *__errno_location() != 38) return 5;
    /* No code is made in a process of this kind. */
    if (!sealed) return 0;
    if (mmap(NULL, 65536, 5, 0x22, -1, 0) != (void *)-1 || *__errno_location() != 13) return 6;
    void *plain = mmap(NULL, 65536, 3, 0x22, -1, 0);
    if (plain == (void *)-1 || !mprotect(plain, 65536, 5)) return 7;
    return 0;
}

static int order(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }
PUBLIC int fixture_callbacks(void)
{
    int values[64];
    for (int i = 0; i < 64; ++i) values[i] = (i * 37) % 64;
    qsort(values, 64, sizeof(int), order);
    for (int i = 0; i < 64; ++i) if (values[i] != i) return 1;
    uint64_t jump[39];
    volatile int again = 0;
    const int came = _setjmp(jump);
    if (!came && !again) { again = 1; longjmp(jump, 7); }
    return came == 7 ? 0 : 2;
}

PUBLIC long read_tls(void) { return tls_number + tls_zero[199]; }
PUBLIC void write_tls(long value) { tls_number = value; tls_zero[199] = 1; }
static uint32_t key;
static int destroyed;
PUBLIC long fixture_x18(long rounds);
/* While a thread ends, its variables and x18 are still there for this library. */
static void destroy(void *value)
{
    __atomic_fetch_add(&destroyed, *(int *)value + (int)(read_tls() == 0x1234) - 1000 * (int)fixture_x18(2), __ATOMIC_SEQ_CST);
    free(value);
}
static void *thread(void *argument)
{
    const long before = read_tls();
    write_tls((long)argument);
    int *value = malloc(sizeof(int));
    *value = 100;
    pthread_setspecific(key, value);
    return (void *)(before == 0x1234 && read_tls() == (long)argument + 1 ? argument : NULL);
}
PUBLIC int fixture_threads(void)
{
    uint64_t ids[8];
    if (pthread_key_create(&key, destroy)) return 1;
    write_tls(1);
    for (long i = 0; i < 8; ++i) if (pthread_create(&ids[i], NULL, thread, (void *)(i + 100))) return 2;
    for (long i = 0; i < 8; ++i) { void *result = NULL; pthread_join(ids[i], &result); if (result != (void *)(i + 100)) return 3; }
    return read_tls() == 2 && destroyed >= 800 ? 0 : 4;
}

/* The descriptor call keeps every register but x0, and here the flags too. Returns how many changed. */
PUBLIC __attribute__((naked)) long fixture_tls_registers(void)
{
    __asm__(
        "stp x29, x30, [sp, #-176]!\n mov x29, sp\n"
        "stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n"
        "stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
        ".irp n, 2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,19,20,21,22,23,24,25,26,27,28\n mov x\\n, #(\\n * 257)\n.endr\n"
        ".irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n movi v\\n\\().16b, #(\\n + 1)\n.endr\n"
        "cmp x2, x2\n"
        "adrp x0, :tlsdesc:tls_number\n ldr x1, [x0, #:tlsdesc_lo12:tls_number]\n add x0, x0, #:tlsdesc_lo12:tls_number\n"
        ".tlsdesccall tls_number\n blr x1\n"
        "cset x1, ne\n"
        ".irp n, 2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,19,20,21,22,23,24,25,26,27,28\n"
        "sub x\\n, x\\n, #(\\n * 257) & 0xfff\n sub x\\n, x\\n, #(\\n * 257) & 0xfff000\n orr x1, x1, x\\n\n.endr\n"
        ".irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "umov x2, v\\n\\().d[0]\n umov x3, v\\n\\().d[1]\n movz x4, #((\\n + 1) * 257)\n movk x4, #((\\n + 1) * 257), lsl #16\n orr x4, x4, x4, lsl #32\n"
        "eor x2, x2, x4\n eor x3, x3, x4\n orr x1, x1, x2\n orr x1, x1, x3\n.endr\n"
        "mrs x2, TPIDR_EL0\n ldr x0, [x2, x0]\n"        /* the variable itself */
        "cmp x1, #0\n cset x1, ne\n orr x0, x0, x1, lsl #32\n"
        "ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n ldp d14, d15, [sp, #144]\n"
        "ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n"
        "ldp x29, x30, [sp], #176\n ret\n");
}

/* Frames for the host's unwinder, which finds them by this library's .eh_frame. */
PUBLIC int fixture_deep(int depth, int (*walk)(void))
{
    static int (*volatile again)(int, int (*)(void)) = fixture_deep;
    if (depth) return again(depth - 1, walk) + 1000;
    const int frames = walk();
    __asm__ volatile(""); /* no tail call: this frame counts */
    return frames;
}

/* An exception through two functions of this library: one cleans up and lets it go on, one catches it. Both call through
 * x18, from a sequence, and keep something in it on the way out: the unwinder must find both by the return addresses. */
struct exception { uint64_t kind; void (*done)(int, struct exception *); uint64_t of_the_unwinder[2]; } __attribute__((aligned(16)));
extern int _Unwind_RaiseException(struct exception *);
extern uint64_t _Unwind_GetIPInfo(void *, int *), _Unwind_GetRegionStart(void *), _Unwind_GetLanguageSpecificData(void *);
extern void _Unwind_SetGR(void *, int, uint64_t), _Unwind_SetIP(void *, uint64_t);
static struct exception thrown = {.kind = 0x5245414459};
__attribute__((visibility("hidden"))) int cleaned; /* counted below */

__attribute__((used)) static int personality(int version, int phase, uint64_t kind, struct exception *what, void *context)
{
    int before = 0;
    const uint64_t start = _Unwind_GetRegionStart(context), at = _Unwind_GetIPInfo(context, &before) - !before - start;
    /* The start of the pads left out, the types left out, numbers of four bytes, one call site of 13 bytes */
    const unsigned char *area = (const unsigned char *)_Unwind_GetLanguageSpecificData(context);
    if (version != 1 || kind != 0x5245414459 || area[0] != 0xff || area[1] != 0xff || area[2] != 3 || area[3] != 13) return 3;
    uint32_t site[3];
    for (unsigned i = 0; i < 12; ++i) ((unsigned char *)site)[i] = area[4 + i];
    if (at < site[0] || at >= site[0] + site[1]) return 8; /* _URC_CONTINUE_UNWIND */
    const int catches = area[16];
    if (phase & 1) return catches ? 6 /* _URC_HANDLER_FOUND */ : 8;
    _Unwind_SetGR(context, 0, (uint64_t)what);
    _Unwind_SetGR(context, 1, (uint64_t)catches);
    _Unwind_SetIP(context, start + site[2]);
    return 7; /* _URC_INSTALL_CONTEXT */
}
__attribute__((noinline)) static int throws(int number) { return number == 5 ? _Unwind_RaiseException(&thrown) : 100; }

#define THROUGH(name, catches, pad)                                                                        \
    __asm__(".text\n.p2align 2\n.globl " #name "\n.hidden " #name "\n.type " #name ", %function\n" #name ":\n"  \
            ".cfi_startproc\n .cfi_personality 0x1b, personality\n .cfi_lsda 0x1b, .Larea_" #name "\n"         \
            "stp x29, x30, [sp, #-32]!\n .cfi_def_cfa_offset 32\n .cfi_offset 29, -32\n .cfi_offset 30, -24\n"  \
            "str x19, [sp, #16]\n .cfi_offset 19, -16\n mov x29, sp\n"                                       \
            "mov w19, #0x1234\n mov x18, x0\n mov x0, x1\n mov x1, x2\n"                                       \
            ".irp n, 9,10,11,12,13,14,15,16,17,30\n mov x\\n, #\\n\n.endr\n" /* no register is left for x18 */    \
            ".irp n, 9,10,11,12,13,14,15,16,17,30\n add x2, x2, x\\n\n.endr\n"                                \
            ".Lcall_" #name ": blr x18\n .Lcalled_" #name ":\n mov w0, #200\n"                               \
            ".Lout_" #name ": ldr x19, [sp, #16]\n ldp x29, x30, [sp], #32\n .cfi_remember_state\n .cfi_restore 19\n" \
            ".cfi_restore 29\n .cfi_restore 30\n .cfi_def_cfa_offset 0\n ret\n .cfi_restore_state\n"         \
            ".Lpad_" #name ": " pad                                                                         \
            ".cfi_endproc\n.size " #name ", .-" #name "\n"                                                  \
            ".section .gcc_except_table,\"a\",%progbits\n.p2align 2\n.Larea_" #name ":\n.byte 0xff, 0xff, 3, 13\n"  \
            ".word .Lcall_" #name "-" #name ", 4, .Lpad_" #name "-" #name "\n.byte " #catches "\n.previous\n")
extern int fixture_between(int (*)(int), int), fixture_catches(int (*)(int (*)(int), int), int (*)(int), int);
/* Counts, and goes on with the exception, which it keeps in x18. */
THROUGH(fixture_between, 0, "mov x18, x0\n adrp x2, cleaned\n add x2, x2, :lo12:cleaned\n ldr w3, [x2]\n add w3, w3, w1\n add w3, w3, #1\n"
                            "str w3, [x2]\n mov x0, x18\n bl _Unwind_Resume\n");
/* 0 when x19 is again what it was before the call. */
THROUGH(fixture_catches, 1, "mov w18, w19\n mov w2, #0x1234\n sub w0, w18, w2\n sub w1, w1, #1\n orr w0, w0, w1\n b .Lout_fixture_catches\n");
PUBLIC int fixture_exception(void)
{
    const int result = fixture_catches(fixture_between, throws, 5);
    return result ? result : cleaned == 1 ? 0 : 300 + cleaned;
}

/* A trap that a handler of this library takes and steps over, as compilers' own recovery does. */
struct action { uint64_t handler, mask[16]; int flags, pad; uint64_t restorer; };
static void handler(int number, void *info, uint64_t *context)
{
    (void)info;
    uint64_t *registers = context + 23; /* ucontext_t: uc_mcontext.regs */
    registers[0] = (uint64_t)number;
    registers[32] += 4;                 /* pc: after the trap */
}
PUBLIC int fixture_handle(void)
{
    const struct action act = {.handler = (uint64_t)handler, .flags = 4 /* SA_SIGINFO */};
    return sigaction(5 /* SIGTRAP */, &act, NULL);
}
PUBLIC __attribute__((naked)) long fixture_trap(void) { __asm__("mov x0, #0\n brk #0x55\n ret\n"); }

PUBLIC __attribute__((noinline)) int fixture_abort(int code) { if (code) abort(); return 1; }

/* The cache geometry, which macOS does not let a program read. */
PUBLIC long fixture_cache(void) { long value; __asm__("mrs %0, CTR_EL0" : "=r"(value)); return value; }

/* x18 over a time in which a thread is interrupted. Returns the number of losses. */
PUBLIC long fixture_x18(long rounds)
{
    long lost;
    __asm__ volatile(
        "mov %0, #0\n mov x9, %1\n movz x18, #0x1111, lsl #32\n movk x18, #0x2222\n"
        "1: mov x10, #2000\n"
        "2: add x18, x18, #3\n sub x10, x10, #1\n eor x18, x18, #1\n eor x18, x18, #1\n cbnz x10, 2b\n"
        "mov x11, #6000\n sub x18, x18, x11\n"
        "movz x12, #0x1111, lsl #32\n movk x12, #0x2222\n cmp x18, x12\n cinc %0, %0, ne\n mov x18, x12\n"
        "sub x9, x9, #1\n cbnz x9, 1b\n"
        : "=&r"(lost) : "r"(rounds) : "x9", "x10", "x11", "x12", "x18", "cc");
    return lost;
}

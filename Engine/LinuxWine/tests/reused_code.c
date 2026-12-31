// SPDX-License-Identifier: GPL-3.0-only
// Code at an address that held other code before, as when a DLL takes the place
// of an unloaded one. A function of the new code starts where the old code had
// the head of a loop: nothing of the old translation may be left there.
// Freestanding: no C library in the guest.
typedef unsigned char u8;
typedef unsigned long u64;

static long call(long n, long a, long b, long c, long d, long e, long f)
{
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return r;
}
enum { MMAP = 9, MPROTECT = 10, MUNMAP = 11, WRITE = 1, EXIT = 231, SIZE = 4096, HEAD = 0x20 };
static u8 *map(void *where, int fixed) { return (u8 *)call(MMAP, (long)where, SIZE, 3, 0x22 | (fixed ? 0x10 : 0), -1, 0); }

// xor eax,eax; mov ecx,5; jmp head; head: inc eax; dec ecx; jne head; ret
static const u8 before[] = {0x31, 0xc0, 0xb9, 5, 0, 0, 0, 0xeb, HEAD - 9};
static const u8 loop[] = {0xff, 0xc0, 0xff, 0xc9, 0x75, 0xfa, 0xc3};
// mov eax,42; ret
static const u8 after[] = {0xb8, 42, 0, 0, 0, 0xc3};

static void put(volatile u8 *to, const u8 *from, u64 size) { while (size--) *to++ = *from++; }
static void old(u8 *page) { put(page, before, sizeof(before)); put(page + HEAD, loop, sizeof(loop)); }
static int enter(const u8 *code)
{
    int result;
    // One turn, if the old loop is still there.
    __asm__ volatile("call *%1" : "=a"(result) : "r"(code), "a"(0), "c"(1) : "memory", "cc");
    return result;
}

static int run(void)
{
    int wrong = 0;
    for (int turn = 0; turn < 3; ++turn) {
        u8 *page = map(0, 0);
        if ((u64)page > (u64)-4096) return 64;
        // Another mapping at the same address, new contents behind mprotect, a plain write.
        old(page);
        if (call(MPROTECT, (long)page, SIZE, turn == 2 ? 7 : 5, 0, 0, 0)) return 65;
        if (enter(page) != 5) return 66;
        if (turn == 0) {
            if (call(MUNMAP, (long)page, SIZE, 0, 0, 0, 0) || map(page, 1) != page) return 67;
        } else if (turn == 1 && call(MPROTECT, (long)page, SIZE, 3, 0, 0, 0)) return 68;
        put(page + HEAD, after, sizeof(after));
        if (turn != 2 && call(MPROTECT, (long)page, SIZE, 5, 0, 0, 0)) return 69;
        if (enter(page + HEAD) != 42) wrong |= 1 << turn;
        call(MUNMAP, (long)page, SIZE, 0, 0, 0, 0);
    }
    return wrong;
}

__attribute__((used, noreturn)) static void start(void)
{
    const int status = run();
    static const char text[] = "READY_LINUX_REUSED_CODE stale=0\n";
    char line[sizeof(text)];
    put((u8 *)line, (const u8 *)text, sizeof(text));
    line[sizeof(text) - 3] = (char)('0' + (status & 7));
    call(WRITE, 1, (long)line, sizeof(text) - 1, 0, 0, 0);
    for (;;) call(EXIT, status, 0, 0, 0, 0, 0);
}
__asm__(".globl _start\n_start:\n  xor %ebp,%ebp\n  and $-16,%rsp\n  call start\n");

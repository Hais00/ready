/* SPDX-License-Identifier: MIT
 * Linux AAPCS64 -> Darwin arm64 adapters for the kernel's formatting APIs.
 * The fixed-argument wrappers receive x0..x7 exactly as an ELF variadic call
 * emits them, then Clang emits Darwin stack varargs for the Mach-O callee.
 * Linux va_list conversion covers general-purpose arguments used at probe.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

_Static_assert(sizeof(va_list) == sizeof(void *), "Darwin arm64 va_list layout changed");

struct linux_aarch64_va_list {
    void *stack;
    void *gr_top;
    void *vr_top;
    int gr_offs;
    int vr_offs;
};

static void convert_linux_va(const void *source, uint64_t words[24])
{
    const struct linux_aarch64_va_list *input = source;
    int offset = input->gr_offs;
    const unsigned char *stack = input->stack;
    for (unsigned i = 0; i < 24; ++i) {
        if (offset < 0 && offset >= -64) {
            memcpy(&words[i], (const unsigned char *)input->gr_top + offset, 8);
            offset += 8;
        } else {
            memcpy(&words[i], stack, 8);
            stack += 8;
        }
    }
}

static void *darwin_va_pointer(uint64_t words[24]) { return words; }

extern int vprintk(const char *format, va_list args);
extern char *kvasprintf(unsigned int flags, const char *format, va_list args);
extern int _printk(const char *format, ...);
extern void _dev_info(const void *device, const char *format, ...);
extern int dev_printk_emit(int level, const void *device, const char *format, ...);
extern int seq_printf(void *seq, const char *format, ...);
extern int trace_event_printf(void *iter, const char *format, ...);

int lkl_linux_vsnprintf(char *buffer, size_t size, const char *format,
                        const void *linux_args)
{
    uint64_t words[24];
    va_list darwin_args;
    convert_linux_va(linux_args, words);
    void *pointer = darwin_va_pointer(words);
    memcpy(&darwin_args, &pointer, sizeof(darwin_args));
    return vsnprintf(buffer, size, format, darwin_args);
}

int lkl_linux_vprintk(const char *format, const void *linux_args)
{
    uint64_t words[24];
    va_list darwin_args;
    convert_linux_va(linux_args, words);
    void *pointer = darwin_va_pointer(words);
    memcpy(&darwin_args, &pointer, sizeof(darwin_args));
    return vprintk(format, darwin_args);
}

char *lkl_linux_kvasprintf(unsigned int flags, const char *format,
                           const void *linux_args)
{
    uint64_t words[24];
    va_list darwin_args;
    convert_linux_va(linux_args, words);
    void *pointer = darwin_va_pointer(words);
    memcpy(&darwin_args, &pointer, sizeof(darwin_args));
    return kvasprintf(flags, format, darwin_args);
}

#define LKL_ARGS15 \
    uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, \
    uintptr_t a5, uintptr_t a6, uintptr_t a7, uintptr_t a8, uintptr_t a9, \
    uintptr_t a10, uintptr_t a11, uintptr_t a12, uintptr_t a13, uintptr_t a14
#define LKL_PASS15 a0,a1,a2,a3,a4,a5,a6,a7,a8,a9,a10,a11,a12,a13,a14

int lkl_linux_printk(const char *format, LKL_ARGS15)
{ return _printk(format, LKL_PASS15); }

void lkl_linux_dev_info(const void *device, const char *format, LKL_ARGS15)
{ _dev_info(device, format, LKL_PASS15); }

int lkl_linux_dev_printk_emit(int level, const void *device,
                              const char *format, LKL_ARGS15)
{ return dev_printk_emit(level, device, format, LKL_PASS15); }

int lkl_linux_seq_printf(void *seq, const char *format, LKL_ARGS15)
{ return seq_printf(seq, format, LKL_PASS15); }

int lkl_linux_trace_event_printf(void *iter, const char *format, LKL_ARGS15)
{ return trace_event_printf(iter, format, LKL_PASS15); }

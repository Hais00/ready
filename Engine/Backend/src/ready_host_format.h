/* SPDX-License-Identifier: MIT
 * Host formatting for code linked with liblkl.a. That archive defines the
 * Linux kernel's snprintf/vsnprintf, and the static link binds this image's
 * references to them; they copy text through LKL's host operations, which do
 * not exist before (or after) the kernel runs. Use libSystem's instead. */
#ifndef READY_HOST_FORMAT_H
#define READY_HOST_FORMAT_H
#include <dlfcn.h>
#include <stdarg.h>
#include <stddef.h>

__attribute__((format(printf, 3, 0)))
static inline int ready_host_vsnprintf(char *buffer, size_t size, const char *format, va_list args)
{
    static int (*host)(char *, size_t, const char *, va_list);
    if (!host) host = (int (*)(char *, size_t, const char *, va_list))dlsym(RTLD_DEFAULT, "vsnprintf");
    return host(buffer, size, format, args);
}

__attribute__((format(printf, 3, 4)))
static inline int ready_host_snprintf(char *buffer, size_t size, const char *format, ...)
{
    static int (*host)(char *, size_t, const char *, va_list);
    if (!host) host = (int (*)(char *, size_t, const char *, va_list))dlsym(RTLD_DEFAULT, "vsnprintf");
    va_list args;
    va_start(args, format);
    const int length = host(buffer, size, format, args);
    va_end(args);
    return length;
}
#endif

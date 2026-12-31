/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* glibc ABI entry points used by Mesa (RADV built with a static libstdc++,
 * libdrm and zlib), beyond what the NVIDIA libraries need. Included by
 * elf_glibc_abi.inc. Everything here either has a different layout or
 * convention on Darwin (ctype tables, regex_t, qsort_r, the fortified printf
 * family, barriers, tsearch nodes, _dl_find_object) or is a Linux system
 * call answered by LKL. */
#include <regex.h>
#include <search.h>
#include <xlocale.h>
#include <wctype.h>

/* --- fortified printf family (-D_FORTIFY_SOURCE): flag and object size
 * arguments come before the format; the checks themselves are skipped. */
__attribute__((used, visibility("hidden"))) int mesa_impl_printf_chk(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int mesa_impl_printf_chk(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 2);
    struct text t;
    return deliver_stream(stdout, &t, linux_format(&t, (const char *)r->x[1], &a));
}
__attribute__((used, visibility("hidden"))) int mesa_impl_fprintf_chk(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int mesa_impl_fprintf_chk(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 3);
    struct text t;
    return deliver_stream(host_stream((void *)r->x[0]), &t, linux_format(&t, (const char *)r->x[2], &a));
}
__attribute__((used, visibility("hidden"))) int mesa_impl_sprintf_chk(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int mesa_impl_sprintf_chk(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 4);
    struct text t;
    return deliver_bounded((char *)r->x[0], (size_t)r->x[2], &t, linux_format(&t, (const char *)r->x[3], &a));
}
__attribute__((used, visibility("hidden"))) int mesa_impl_snprintf_chk(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int mesa_impl_snprintf_chk(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 5);
    struct text t;
    return deliver_bounded((char *)r->x[0], (size_t)r->x[1], &t, linux_format(&t, (const char *)r->x[4], &a));
}
__attribute__((used, visibility("hidden"))) int mesa_impl_asprintf_chk(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int mesa_impl_asprintf_chk(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 3);
    struct text t;
    int length = linux_format(&t, (const char *)r->x[2], &a);
    if (length < 0) { free(t.data); *(char **)r->x[0] = NULL; return -1; }
    *(char **)r->x[0] = t.data;
    return length;
}
LINUX_VARIADIC_STUB(mesa_printf_chk, mesa_impl_printf_chk)
LINUX_VARIADIC_STUB(mesa_fprintf_chk, mesa_impl_fprintf_chk)
LINUX_VARIADIC_STUB(mesa_sprintf_chk, mesa_impl_sprintf_chk)
LINUX_VARIADIC_STUB(mesa_snprintf_chk, mesa_impl_snprintf_chk)
LINUX_VARIADIC_STUB(mesa_asprintf_chk, mesa_impl_asprintf_chk)
static int mesa_vfprintf_chk(void *stream, int flag, const char *format, const void *va)
{ (void)flag; return linux_vfprintf(stream, format, va); }
static int mesa_vasprintf_chk(char **output, int flag, const char *format, const void *va)
{ (void)flag; return linux_vasprintf(output, format, va); }
static int mesa_vsnprintf_chk(char *buffer, size_t size, int flag, size_t object, const char *format, const void *va)
{ (void)flag; (void)object; return linux_vsnprintf(buffer, size, format, va); }
static int mesa_vsprintf_chk(char *buffer, int flag, size_t object, const char *format, const void *va)
{ (void)flag; return linux_vsnprintf(buffer, object, format, va); }
/* syslog: Mesa logs through stderr as well; the message is dropped. */
static void mesa_openlog(const char *ident, int option, int facility) { (void)ident; (void)option; (void)facility; }
static void mesa_syslog(int priority, const char *format, ...) { (void)priority; (void)format; }

/* --- glibc ctype tables: [-128, 255], glibc bit layout ----------------- */
static const unsigned short *mesa_ctype_b;
static const int32_t *mesa_ctype_tolower, *mesa_ctype_toupper;
static void mesa_ctype_init(void)
{
    static unsigned short b[384];
    static int32_t lower[384], upper[384];
    if (mesa_ctype_b) return;
    for (int i = -128; i < 256; ++i) {
        const int c = i < 0 ? i + 256 : i; /* glibc: signed char indexes alias 128..255 */
        unsigned short v = 0;
        if (c < 128) {
            if (isupper(c)) v |= 0x100;
            if (islower(c)) v |= 0x200;
            if (isalpha(c)) v |= 0x400;
            if (isdigit(c)) v |= 0x800;
            if (isxdigit(c)) v |= 0x1000;
            if (isspace(c)) v |= 0x2000;
            if (isprint(c)) v |= 0x4000;
            if (isgraph(c)) v |= 0x8000;
            if (c == ' ' || c == '\t') v |= 0x1;
            if (iscntrl(c)) v |= 0x2;
            if (ispunct(c)) v |= 0x4;
            if (isalnum(c)) v |= 0x8;
        }
        b[i + 128] = v;
        lower[i + 128] = c < 128 ? tolower(c) : i;
        upper[i + 128] = c < 128 ? toupper(c) : i;
    }
    mesa_ctype_tolower = lower + 128;
    mesa_ctype_toupper = upper + 128;
    __atomic_store_n(&mesa_ctype_b, b + 128, __ATOMIC_RELEASE);
}
static const unsigned short **mesa_ctype_b_loc(void) { mesa_ctype_init(); return &mesa_ctype_b; }
static const int32_t **mesa_ctype_tolower_loc(void) { mesa_ctype_init(); return &mesa_ctype_tolower; }
static const int32_t **mesa_ctype_toupper_loc(void) { mesa_ctype_init(); return &mesa_ctype_toupper; }

/* --- process and C runtime ----------------------------------------------- */
static void mesa_assert_fail(const char *assertion, const char *file, unsigned line, const char *function)
{
    fprintf(stderr, "ELF_ASSERT %s:%u %s: %s\n", file, line, function ? function : "?", assertion);
    fflush(stderr);
    elf_abort_capture();
}
static void mesa_stack_chk_fail(void) { fputs("ELF_STACK_CHK_FAIL\n", stderr); elf_abort_capture(); }
static void mesa_pure_virtual(void) { fputs("ELF_PURE_VIRTUAL\n", stderr); elf_abort_capture(); }
static void mesa_cxa_finalize(void *dso) { (void)dso; }
static char mesa_libc_single_threaded; /* this process has threads */
static char *mesa_realpath_chk(const char *path, char *resolved, size_t size) { (void)size; return abi_realpath(path, resolved); }
static char *mesa_strcat_chk(char *dest, const char *src, size_t size) { (void)size; return strcat(dest, src); }
static long mesa_isoc23_strtol(const char *s, char **e, int base) { return strtol(s, e, base); }
static long long mesa_isoc23_strtoll(const char *s, char **e, int base) { return strtoll(s, e, base); }
static unsigned long mesa_isoc23_strtoul(const char *s, char **e, int base) { return strtoul(s, e, base); }
static unsigned long long mesa_isoc23_strtoull(const char *s, char **e, int base) { return strtoull(s, e, base); }
static ssize_t mesa_getrandom(void *buffer, size_t length, unsigned flags) { (void)flags; arc4random_buf(buffer, length); return (ssize_t)length; }
static void *mesa_memrchr(const void *s, int c, size_t n)
{
    const unsigned char *p = s;
    while (n--) if (p[n] == (unsigned char)c) return (void *)(p + n);
    return NULL;
}
static char *mesa_strchrnul(const char *s, int c)
{ while (*s && *s != (char)c) ++s; return (char *)s; }
static FILE *mesa_popen(const char *command, const char *mode) { (void)command; (void)mode; linux_errno = ENOSYS; return NULL; }
static int mesa_pclose(FILE *stream) { (void)stream; linux_errno = ECHILD; return -1; }
static int mesa_system(const char *command) { return command ? -1 : 0; }
static int mesa_setpriority(int which, unsigned who, int priority) { (void)which; (void)who; (void)priority; return 0; }
/* sync(2): the files of these libraries are LKL's, which has no disk to flush
 * (Gallium's ddebug dumps call it). */
static void mesa_sync(void) {}
static int mesa_inotify_init1(int flags) { (void)flags; linux_errno = ENOSYS; return -1; }
static int mesa_inotify_add_watch(int fd, const char *path, uint32_t mask) { (void)fd; (void)path; (void)mask; linux_errno = ENOSYS; return -1; }
static int mesa_inotify_rm_watch(int fd, int wd) { (void)fd; (void)wd; linux_errno = EINVAL; return -1; }
/* gettext: untranslated messages. */
static char *mesa_gettext(const char *message) { return (char *)message; }
static char *mesa_dgettext(const char *domain, const char *message) { (void)domain; return (char *)message; }
static char *mesa_dcgettext(const char *domain, const char *message, int category) { (void)domain; (void)category; return (char *)message; }
static char *mesa_bind_textdomain_codeset(const char *domain, const char *codeset) { (void)domain; return (char *)codeset; }

/* --- locale-qualified functions: Linux locale_t values here are the Darwin
 * locales shim_newlocale returned, so they pass straight through. */
static char *mesa_nl_langinfo_l(int item, locale_t locale)
{
    /* glibc item numbers differ; libstdc++ asks for codeset and a few
     * numeric/time strings. Answer the C locale's. */
    (void)locale;
    switch (item) {
    case 0x10000: return (char *)".";  /* RADIXCHAR / DECIMAL_POINT */
    case 0x10001: return (char *)"";   /* THOUSEP */
    case 14: return (char *)"UTF-8";   /* CODESET */
    default: return (char *)"";
    }
}
static int mesa_strcoll_l(const char *a, const char *b, locale_t l) { return strcoll_l(a, b, l); }
static size_t mesa_strxfrm_l(char *d, const char *s, size_t n, locale_t l) { return strxfrm_l(d, s, n, l); }
static size_t mesa_strftime_l(char *s, size_t n, const char *f, const struct tm *t, locale_t l) { return strftime_l(s, n, f, t, l); }
static float mesa_strtof_l(const char *s, char **e, locale_t l) { return strtof_l(s, e, l); }
static double mesa_strtod_l(const char *s, char **e, locale_t l) { return strtod_l(s, e, l); }
static wint_t mesa_towlower_l(wint_t c, locale_t l) { return towlower_l(c, l); }
static wint_t mesa_towupper_l(wint_t c, locale_t l) { return towupper_l(c, l); }
static int mesa_wcscoll_l(const wchar_t *a, const wchar_t *b, locale_t l) { return wcscoll_l(a, b, l); }
static size_t mesa_wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, locale_t l) { return wcsxfrm_l(d, s, n, l); }
static size_t mesa_wcsftime_l(wchar_t *s, size_t n, const wchar_t *f, const struct tm *t, locale_t l) { return wcsftime(s, n, f, t); (void)l; }

/* --- files: every path and descriptor belongs to LKL ---------------------- */
static int mesa_stat(const char *path, void *buffer) { return shim_xstat(0, path, buffer); }
static int mesa_fstat(int fd, void *buffer) { return shim_fxstat(0, fd, buffer); }
static int mesa_fstatat(int dir, const char *path, void *buffer, int flags) { return shim_fxstatat(0, dir, path, buffer, flags); }
static int mesa_lstat(const char *path, void *buffer) { return abi_lxstat(0, path, buffer); }
static ssize_t mesa_pread(int fd, void *buffer, size_t count, long offset) { return LKL4(pread64, fd, buffer, count, offset); }
static ssize_t mesa_pwrite(int fd, const void *buffer, size_t count, long offset) { return LKL4(pwrite64, fd, buffer, count, offset); }
static int mesa_rename(const char *from, const char *to) { return (int)LKL4(renameat, LKL_AT_FDCWD, from, LKL_AT_FDCWD, to); }
static int mesa_rmdir(const char *path)
{
    if (host_path(path)) return (int)host_result(rmdir(path));
    return (int)LKL3(unlinkat, LKL_AT_FDCWD, path, 0x200 /* AT_REMOVEDIR */);
}
struct linux_utimbuf { long actime, modtime; };
static int mesa_utime(const char *path, const struct linux_utimbuf *times)
{
    struct { long sec, nsec; } ts[2] = {{0, (1l << 30) - 1}, {0, (1l << 30) - 1}}; /* UTIME_NOW */
    if (times) { ts[0].sec = times->actime; ts[0].nsec = 0; ts[1].sec = times->modtime; ts[1].nsec = 0; }
    return (int)LKL4(utimensat, LKL_AT_FDCWD, path, ts, 0);
}
static int mesa_fcntl64(int fd, int command, unsigned long argument) { return shim_fcntl(fd, command, argument); }
static int mesa_dladdr(const void *address, Dl_info *info) { return shim_dladdr1(address, info, NULL, 0); }

/* --- unwinder lookup (glibc 2.35 _dl_find_object), used by C++ unwinding */
struct linux_dl_find_object {
    unsigned long long flags;
    void *map_start, *map_end;
    void *link_map;
    void *eh_frame;
    unsigned long long reserved[7];
};
static int mesa_dl_find_object(void *pc, struct linux_dl_find_object *result)
{
    const uintptr_t at = (uintptr_t)pc;
    for (unsigned i = 0; i < elf_range_count; ++i) {
        const struct mapped_elf_range *range = &elf_ranges[i];
        if (at < range->start || at >= range->end) continue;
        memset(result, 0, sizeof(*result));
        result->map_start = (void *)range->start;
        result->map_end = (void *)range->end;
        result->link_map = (void *)&range->map;
        for (unsigned p = 0; p < range->phnum; ++p)
            if (range->phdrs[p].p_type == PT_GNU_EH_FRAME)
                result->eh_frame = (void *)(range->map.l_addr + range->phdrs[p].p_vaddr);
        return 0;
    }
    return -1;
}

/* --- qsort_r: Linux passes the context last, Darwin first --------------- */
struct mesa_qsort_context { int (*compare)(const void *, const void *, void *); void *argument; };
static int mesa_qsort_trampoline(void *raw, const void *a, const void *b)
{
    const struct mesa_qsort_context *context = raw;
    return context->compare(a, b, context->argument);
}
static void mesa_qsort_r(void *base, size_t count, size_t size, int (*compare)(const void *, const void *, void *),
                         void *argument)
{
    struct mesa_qsort_context context = {compare, argument};
    qsort_r(base, count, size, &context, mesa_qsort_trampoline);
}

/* --- regex: the glibc regex_t (64 bytes) holds a Darwin regex_t pointer;
 * flag bits and regmatch_t offsets are converted. */
struct linux_regex { regex_t *native; uint64_t reserved[5]; size_t nsub; uint64_t flags; };
struct linux_regmatch { int start, end; };
static int mesa_regcomp(struct linux_regex *linux_re, const char *pattern, int flags)
{
    int host = (flags & 1 ? REG_EXTENDED : 0) | (flags & 2 ? REG_ICASE : 0) | (flags & 4 ? REG_NEWLINE : 0) |
               (flags & 8 ? REG_NOSUB : 0);
    regex_t *native = calloc(1, sizeof(*native));
    if (!native) return 12; /* REG_ESPACE */
    int status = regcomp(native, pattern, host);
    if (status) { free(native); return status; }
    memset(linux_re, 0, sizeof(*linux_re));
    linux_re->native = native;
    linux_re->nsub = native->re_nsub;
    return 0;
}
static int mesa_regexec(const struct linux_regex *linux_re, const char *string, size_t count,
                        struct linux_regmatch *matches, int flags)
{
    regmatch_t local[16];
    if (count > 16) count = 16;
    int status = regexec(linux_re->native, string, count, local, flags & 3);
    for (size_t i = 0; status == 0 && i < count && matches; ++i)
        matches[i] = (struct linux_regmatch){(int)local[i].rm_so, (int)local[i].rm_eo};
    return status;
}
static void mesa_regfree(struct linux_regex *linux_re)
{
    if (!linux_re->native) return;
    regfree(linux_re->native);
    free(linux_re->native);
    linux_re->native = NULL;
}

/* --- pthread barriers (absent on Darwin): the 32-byte glibc object holds a
 * pointer to a mutex/condition pair. */
struct mesa_barrier {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    unsigned count, waiting, departing;
    uint64_t cycle;
    bool retiring;
};
static int mesa_barrier_init(void **object, const void *attr, unsigned count)
{
    (void)attr;
    if (!object || !count) return EINVAL;
    struct mesa_barrier *b = calloc(1, sizeof(*b));
    if (!b) return ENOMEM;
    int status = pthread_mutex_init(&b->lock, NULL);
    if (status) { free(b); return status; }
    status = pthread_cond_init(&b->cond, NULL);
    if (status) { pthread_mutex_destroy(&b->lock); free(b); return status; }
    b->count = count;
    *object = b;
    return 0;
}
static int mesa_barrier_wait(void **object)
{
    struct mesa_barrier *b = object ? *object : NULL;
    if (!b) return EINVAL;
    int error = pthread_mutex_lock(&b->lock);
    if (error) return error;
    if (b->retiring) { pthread_mutex_unlock(&b->lock); return EINVAL; }
    const uint64_t cycle = b->cycle;
    int result = 0;
    if (++b->waiting == b->count) {
        b->departing += b->waiting - 1;
        b->waiting = 0;
        ++b->cycle;
        pthread_cond_broadcast(&b->cond);
        result = -1; /* PTHREAD_BARRIER_SERIAL_THREAD */
    } else {
        while (cycle == b->cycle && !result) result = pthread_cond_wait(&b->cond, &b->lock);
        if (cycle == b->cycle) --b->waiting;
        else if (!--b->departing && b->retiring) pthread_cond_broadcast(&b->cond);
    }
    pthread_mutex_unlock(&b->lock);
    return result;
}
static int mesa_barrier_destroy(void **object)
{
    struct mesa_barrier *b = object ? *object : NULL;
    if (!b) return EINVAL;
    int status = pthread_mutex_lock(&b->lock);
    if (status) return status;
    // The thread that completed the phase may destroy the barrier before
    // all broadcast recipients have re-acquired this mutex. Retain the
    // allocation through the final departure, including earlier phases.
    if (b->waiting || b->retiring) { pthread_mutex_unlock(&b->lock); return EBUSY; }
    b->retiring = true;
    while (b->departing && !status) status = pthread_cond_wait(&b->cond, &b->lock);
    if (status) b->retiring = false;
    pthread_mutex_unlock(&b->lock);
    if (status) return status;
    if ((status = pthread_cond_destroy(&b->cond))) return status;
    if ((status = pthread_mutex_destroy(&b->lock))) return status;
    *object = NULL;
    free(b);
    return 0;
}
static int mesa_pthread_cancel(pthread_t thread) { elf_cancel_request(thread); return 0; }
static int mesa_setcanceltype(int type, int *old) { (void)type; if (old) *old = 0; return 0; }
static int mesa_setschedparam(pthread_t thread, int policy, const void *param) { (void)thread; (void)policy; (void)param; return 0; }
static int mesa_getaffinity_np(pthread_t thread, size_t size, unsigned long *set)
{ (void)thread; return abi_sched_getaffinity(0, size, set) < 0 ? EINVAL : 0; }

/* --- tsearch family with glibc semantics (node's first member is the key;
 * tdestroy exists). An unbalanced tree is enough for the sizes involved. */
struct mesa_tnode { const void *key; struct mesa_tnode *left, *right; };
typedef int (*mesa_tcompare)(const void *, const void *);
static void *mesa_tsearch(const void *key, void **root, mesa_tcompare compare)
{
    struct mesa_tnode **at = (struct mesa_tnode **)root;
    while (*at) {
        const int order = compare(key, (*at)->key);
        if (!order) return *at;
        at = order < 0 ? &(*at)->left : &(*at)->right;
    }
    struct mesa_tnode *node = calloc(1, sizeof(*node));
    if (!node) return NULL;
    node->key = key;
    *at = node;
    return node;
}
static void *mesa_tfind(const void *key, void *const *root, mesa_tcompare compare)
{
    struct mesa_tnode *at = *(struct mesa_tnode *const *)root;
    while (at) {
        const int order = compare(key, at->key);
        if (!order) return at;
        at = order < 0 ? at->left : at->right;
    }
    return NULL;
}
static void *mesa_tdelete(const void *key, void **root, mesa_tcompare compare)
{
    struct mesa_tnode **at = (struct mesa_tnode **)root, *parent = NULL;
    while (*at) {
        const int order = compare(key, (*at)->key);
        if (!order) break;
        parent = *at;
        at = order < 0 ? &(*at)->left : &(*at)->right;
    }
    struct mesa_tnode *node = *at;
    if (!node) return NULL;
    if (!node->left) *at = node->right;
    else if (!node->right) *at = node->left;
    else {
        struct mesa_tnode **successor = &node->right;
        while ((*successor)->left) successor = &(*successor)->left;
        struct mesa_tnode *next = *successor;
        *successor = next->right;
        next->left = node->left;
        next->right = node->right;
        *at = next;
    }
    free(node);
    /* glibc returns the parent (or an unspecified non-NULL value at the root). */
    return parent ? (void *)parent : (void *)root;
}
static void mesa_tdestroy_node(struct mesa_tnode *node, void (*release)(void *))
{
    if (!node) return;
    mesa_tdestroy_node(node->left, release);
    mesa_tdestroy_node(node->right, release);
    if (release) release((void *)node->key);
    free(node);
}
static void mesa_tdestroy(void *root, void (*release)(void *)) { mesa_tdestroy_node(root, release); }

static void *glibc_abi_mesa_resolve(const char *name)
{
    static const struct { const char *name; void *target; } table[] = {
        {"__printf_chk", mesa_printf_chk}, {"__fprintf_chk", mesa_fprintf_chk},
        {"__sprintf_chk", mesa_sprintf_chk}, {"__snprintf_chk", mesa_snprintf_chk},
        {"__asprintf_chk", mesa_asprintf_chk}, {"__vfprintf_chk", (void *)&mesa_vfprintf_chk},
        {"__vasprintf_chk", (void *)&mesa_vasprintf_chk}, {"__vsnprintf_chk", (void *)&mesa_vsnprintf_chk},
        {"__vsprintf_chk", (void *)&mesa_vsprintf_chk},
        {"openlog", (void *)&mesa_openlog}, {"syslog", (void *)&mesa_syslog}, {"closelog", (void *)&mesa_cxa_finalize},
        {"__ctype_b_loc", (void *)&mesa_ctype_b_loc}, {"__ctype_tolower_loc", (void *)&mesa_ctype_tolower_loc},
        {"__ctype_toupper_loc", (void *)&mesa_ctype_toupper_loc},
        {"__assert_fail", (void *)&mesa_assert_fail}, {"__stack_chk_fail", (void *)&mesa_stack_chk_fail},
        {"__cxa_pure_virtual", (void *)&mesa_pure_virtual}, {"__cxa_finalize", (void *)&mesa_cxa_finalize},
        {"__libc_single_threaded", (void *)&mesa_libc_single_threaded},
        {"__realpath_chk", (void *)&mesa_realpath_chk}, {"__strcat_chk", (void *)&mesa_strcat_chk},
        {"__isoc23_strtol", (void *)&mesa_isoc23_strtol}, {"__isoc23_strtoll", (void *)&mesa_isoc23_strtoll},
        {"__isoc23_strtoul", (void *)&mesa_isoc23_strtoul}, {"__isoc23_strtoull", (void *)&mesa_isoc23_strtoull},
        {"getrandom", (void *)&mesa_getrandom}, {"memrchr", (void *)&mesa_memrchr},
        {"strchrnul", (void *)&mesa_strchrnul}, {"memccpy", (void *)&memccpy}, {"strndup", (void *)&strndup},
        {"open_memstream", (void *)&open_memstream},
        {"popen", (void *)&mesa_popen}, {"pclose", (void *)&mesa_pclose}, {"system", (void *)&mesa_system},
        {"setpriority", (void *)&mesa_setpriority}, {"sync", (void *)&mesa_sync},
        {"inotify_init1", (void *)&mesa_inotify_init1}, {"inotify_add_watch", (void *)&mesa_inotify_add_watch},
        {"inotify_rm_watch", (void *)&mesa_inotify_rm_watch},
        {"gettext", (void *)&mesa_gettext}, {"dgettext", (void *)&mesa_dgettext},
        {"dcgettext", (void *)&mesa_dcgettext}, {"bind_textdomain_codeset", (void *)&mesa_bind_textdomain_codeset},
        {"__nl_langinfo_l", (void *)&mesa_nl_langinfo_l}, {"nl_langinfo_l", (void *)&mesa_nl_langinfo_l},
        {"__strcoll_l", (void *)&mesa_strcoll_l}, {"__strxfrm_l", (void *)&mesa_strxfrm_l},
        {"__strftime_l", (void *)&mesa_strftime_l}, {"__strtof_l", (void *)&mesa_strtof_l},
        {"strtof_l", (void *)&mesa_strtof_l}, {"strtod_l", (void *)&mesa_strtod_l}, /* util/strtod.c */
        {"__towlower_l", (void *)&mesa_towlower_l}, {"__towupper_l", (void *)&mesa_towupper_l},
        {"__wcscoll_l", (void *)&mesa_wcscoll_l}, {"__wcsxfrm_l", (void *)&mesa_wcsxfrm_l},
        {"__wcsftime_l", (void *)&mesa_wcsftime_l},
        {"stat", (void *)&mesa_stat}, {"stat64", (void *)&mesa_stat},
        {"fstat", (void *)&mesa_fstat}, {"fstat64", (void *)&mesa_fstat},
        {"fstatat", (void *)&mesa_fstatat}, {"fstatat64", (void *)&mesa_fstatat},
        {"lstat", (void *)&mesa_lstat}, {"lstat64", (void *)&mesa_lstat},
        {"pread", (void *)&mesa_pread}, {"pread64", (void *)&mesa_pread},
        {"pwrite", (void *)&mesa_pwrite}, {"pwrite64", (void *)&mesa_pwrite},
        {"rename", (void *)&mesa_rename}, {"rmdir", (void *)&mesa_rmdir}, {"utime", (void *)&mesa_utime},
        {"fcntl64", (void *)&mesa_fcntl64}, {"dladdr", (void *)&mesa_dladdr},
        {"_dl_find_object", (void *)&mesa_dl_find_object},
        {"qsort_r", (void *)&mesa_qsort_r},
        {"regcomp", (void *)&mesa_regcomp}, {"regexec", (void *)&mesa_regexec}, {"regfree", (void *)&mesa_regfree},
        {"pthread_barrier_init", (void *)&mesa_barrier_init}, {"pthread_barrier_wait", (void *)&mesa_barrier_wait},
        {"pthread_barrier_destroy", (void *)&mesa_barrier_destroy},
        {"pthread_cancel", (void *)&mesa_pthread_cancel}, {"pthread_setcanceltype", (void *)&mesa_setcanceltype},
        {"pthread_setschedparam", (void *)&mesa_setschedparam},
        {"pthread_getaffinity_np", (void *)&mesa_getaffinity_np},
        {"tsearch", (void *)&mesa_tsearch}, {"tfind", (void *)&mesa_tfind}, {"tdelete", (void *)&mesa_tdelete},
        {"tdestroy", (void *)&mesa_tdestroy},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (strcmp(name, table[i].name) == 0) return table[i].target;
    return NULL;
}

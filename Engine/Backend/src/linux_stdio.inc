/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
/* Linux AArch64 variadic C library calls on Darwin arm64.
 *
 * Linux passes unnamed arguments like named ones: integers and pointers in
 * x0..x7, floating point in v0..v7, the rest on the stack. Darwin passes every
 * unnamed argument on the stack, and its va_list is a plain pointer while the
 * Linux one is a 32-byte structure. Binding glibc's printf family straight to
 * libSystem therefore reads the wrong arguments.
 *
 * Each Linux variadic entry point here is an assembly stub that stores
 * x0..x7 and d0..d7 and hands them, with the caller's stack arguments, to C.
 * The C side walks the format string: every conversion takes its argument
 * from the general or the floating-point sequence according to its type, and
 * is printed on its own with Darwin snprintf. The same walker reads a Linux
 * va_list for the v* variants. */

struct linux_call_regs { uint64_t x[8]; double d[8]; };

/* name: exported symbol; impl: C function taking (regs, stack). */
#define LINUX_VARIADIC_STUB(name, impl)                                      \
    __asm__(".section __TEXT,__text\n.p2align 2\n"                            \
            ".private_extern _" #name "\n_" #name ":\n"                       \
            "    sub sp, sp, #144\n"                                          \
            "    stp x29, x30, [sp, #128]\n"                                  \
            "    add x29, sp, #128\n"                                         \
            "    stp x0, x1, [sp, #0]\n    stp x2, x3, [sp, #16]\n"           \
            "    stp x4, x5, [sp, #32]\n    stp x6, x7, [sp, #48]\n"          \
            "    stp d0, d1, [sp, #64]\n    stp d2, d3, [sp, #80]\n"          \
            "    stp d4, d5, [sp, #96]\n    stp d6, d7, [sp, #112]\n"         \
            "    mov x0, sp\n    add x1, sp, #144\n"                          \
            "    bl _" #impl "\n"                                             \
            "    ldp x29, x30, [sp, #128]\n    add sp, sp, #144\n    ret\n"); \
    extern char name[];

struct linux_va { void *stack; void *gr_top; void *vr_top; int gr_offs; int vr_offs; };

struct arg_source {
    const struct linux_call_regs *regs; /* register mode */
    const uint64_t *stack;
    unsigned gp, fp;
    struct linux_va va;                 /* va_list mode when regs == NULL */
};

static struct arg_source args_from_regs(const struct linux_call_regs *regs,
                                        const uint64_t *stack, unsigned named)
{ return (struct arg_source){.regs = regs, .stack = stack, .gp = named}; }
static struct arg_source args_from_va(const void *linux_va)
{ struct arg_source s = {0}; memcpy(&s.va, linux_va, sizeof(s.va)); return s; }

static uint64_t next_gp(struct arg_source *s)
{
    uint64_t value;
    if (s->regs) {
        if (s->gp < 8) return s->regs->x[s->gp++];
        return *s->stack++;
    }
    if (s->va.gr_offs < 0) {
        memcpy(&value, (char *)s->va.gr_top + s->va.gr_offs, 8);
        s->va.gr_offs += 8;
    } else {
        memcpy(&value, s->va.stack, 8);
        s->va.stack = (char *)s->va.stack + 8;
    }
    return value;
}
static double next_fp(struct arg_source *s)
{
    double value;
    if (s->regs) {
        if (s->fp < 8) return s->regs->d[s->fp++];
        memcpy(&value, s->stack++, 8);
        return value;
    }
    if (s->va.vr_offs < 0) {
        memcpy(&value, (char *)s->va.vr_top + s->va.vr_offs, 8);
        s->va.vr_offs += 16;
    } else {
        memcpy(&value, s->va.stack, 8);
        s->va.stack = (char *)s->va.stack + 8;
    }
    return value;
}

struct text { char *data; size_t length, capacity; };
static int text_append(struct text *t, const char *bytes, size_t count)
{
    if (t->length + count + 1 > t->capacity) {
        size_t capacity = t->capacity ? t->capacity : 128;
        while (capacity < t->length + count + 1) capacity *= 2;
        char *data = realloc(t->data, capacity);
        if (!data) return -1;
        t->data = data;
        t->capacity = capacity;
    }
    memcpy(t->data + t->length, bytes, count);
    t->length += count;
    t->data[t->length] = 0;
    return 0;
}

/* Formats @format with Linux arguments into a new string; -1 on error. */
static int linux_format(struct text *out, const char *format, struct arg_source *args)
{
    *out = (struct text){0};
    if (text_append(out, "", 0)) return -1;
    for (const char *p = format; *p;) {
        if (*p != '%') {
            const char *next = strchr(p, '%');
            size_t count = next ? (size_t)(next - p) : strlen(p);
            if (text_append(out, p, count)) return -1;
            p += count;
            continue;
        }
        if (p[1] == '%') { if (text_append(out, "%", 1)) return -1; p += 2; continue; }
        char spec[64] = "%";
        size_t n = 1;
        const char *q = p + 1;
#define SPEC_PUT(c) do { if (n + 1 < sizeof(spec)) spec[n++] = (c); } while (0)
        while (*q && strchr("-+ #0'I", *q)) { if (*q != 'I' && *q != '\'') SPEC_PUT(*q); ++q; }
        if (*q == '*') {
            n += (size_t)snprintf(spec + n, sizeof(spec) - n, "%d", (int)next_gp(args));
            ++q;
        } else while (*q >= '0' && *q <= '9') SPEC_PUT(*q++);
        if (*q == '.') {
            SPEC_PUT('.');
            ++q;
            if (*q == '*') {
                int precision = (int)next_gp(args);
                if (precision >= 0)
                    n += (size_t)snprintf(spec + n, sizeof(spec) - n, "%d", precision);
                else n -= 1; /* a negative precision is taken as omitted */
                ++q;
            } else while (*q >= '0' && *q <= '9') SPEC_PUT(*q++);
        }
        enum { LEN_INT, LEN_CHAR, LEN_SHORT, LEN_LONG, LEN_LONGLONG, LEN_SIZE, LEN_LONGDOUBLE } length = LEN_INT;
        if (q[0] == 'h' && q[1] == 'h') { length = LEN_CHAR; q += 2; }
        else if (q[0] == 'h') { length = LEN_SHORT; ++q; }
        else if (q[0] == 'l' && q[1] == 'l') { length = LEN_LONGLONG; q += 2; }
        else if (q[0] == 'l') { length = LEN_LONG; ++q; }
        else if (*q == 'q') { length = LEN_LONGLONG; ++q; }
        else if (*q == 'L') { length = LEN_LONGDOUBLE; ++q; }
        else if (*q == 'j' || *q == 'z' || *q == 'Z' || *q == 't') { length = LEN_SIZE; ++q; }
        char conversion = *q;
        if (!conversion) break;
        p = q + 1;
        char piece[512];
        char *buffer = piece;
        int written = 0;
        switch (conversion) {
        case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': {
            uint64_t value = next_gp(args);
            bool is_signed = conversion == 'd' || conversion == 'i';
            if (length == LEN_INT || length == LEN_CHAR || length == LEN_SHORT) {
                if (length == LEN_CHAR) value = is_signed ? (uint64_t)(int64_t)(signed char)value : (unsigned char)value;
                else if (length == LEN_SHORT) value = is_signed ? (uint64_t)(int64_t)(short)value : (unsigned short)value;
                else value = is_signed ? (uint64_t)(int64_t)(int)value : (unsigned)value;
            }
            SPEC_PUT('l'); SPEC_PUT('l'); SPEC_PUT(conversion);
            spec[n] = 0;
            written = snprintf(piece, sizeof(piece), spec, (long long)value);
            break;
        }
        case 'c': {
            SPEC_PUT(length == LEN_LONG ? 'C' : 'c');
            spec[n] = 0;
            written = snprintf(piece, sizeof(piece), spec, (int)next_gp(args));
            break;
        }
        case 'C': case 'S': case 's': case 'p': {
            const void *value = (const void *)(uintptr_t)next_gp(args);
            char wide = conversion == 'S' || conversion == 'C' || length == LEN_LONG;
            SPEC_PUT(conversion == 'p' ? 'p' : wide ? 'S' : 's');
            spec[n] = 0;
            if (!value && conversion != 'p') value = wide ? (const void *)L"(null)" : "(null)";
            written = snprintf(NULL, 0, spec, value);
            if (written >= (int)sizeof(piece) && !(buffer = malloc((size_t)written + 1))) return -1;
            written = snprintf(buffer, (size_t)written + 1, spec, value);
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            /* Linux long double is IEEE binary128 in a q register; only its
             * double-precision part is recoverable here. */
            double value = next_fp(args);
            SPEC_PUT(conversion);
            spec[n] = 0;
            written = snprintf(piece, sizeof(piece), spec, value);
            break;
        }
        case 'n': {
            void *target = (void *)(uintptr_t)next_gp(args);
            if (target) {
                if (length == LEN_LONG || length == LEN_LONGLONG || length == LEN_SIZE)
                    *(long long *)target = (long long)out->length;
                else *(int *)target = (int)out->length;
            }
            continue;
        }
        case 'm': {
            SPEC_PUT('s');
            spec[n] = 0;
            written = snprintf(piece, sizeof(piece), spec, strerror(linux_errno));
            break;
        }
        default:
            fprintf(stderr, "ELF_PRINTF_UNSUPPORTED conversion=%c format=%s\n", conversion, format);
            return -1;
        }
#undef SPEC_PUT
        if (written < 0) { if (buffer != piece) free(buffer); return -1; }
        size_t count = (size_t)written < sizeof(piece) || buffer != piece ? (size_t)written : sizeof(piece) - 1;
        int status = text_append(out, buffer, count);
        if (buffer != piece) free(buffer);
        if (status) return -1;
    }
    return (int)out->length;
}

static int deliver_bounded(char *buffer, size_t size, struct text *t, int length)
{
    if (length < 0) { free(t->data); linux_errno = EINVAL; return -1; }
    if (size) {
        size_t copy = (size_t)length < size ? (size_t)length : size - 1;
        memcpy(buffer, t->data, copy);
        buffer[copy] = 0;
    }
    free(t->data);
    return length;
}
static int deliver_stream(FILE *stream, struct text *t, int length)
{
    if (length < 0) { free(t->data); linux_errno = EINVAL; return -1; }
    size_t done = fwrite(t->data, 1, (size_t)length, stream ? stream : stderr);
    free(t->data);
    return done == (size_t)length ? length : -1;
}

/* Linux FILE* values the loader handed out are Darwin streams, except the
 * stdin/stdout/stderr variables, which hold a pointer to one. */
static FILE *host_stream(void *stream)
{
    if (stream == (void *)&linux_stderr) return linux_stderr;
    if (stream == (void *)&linux_stdout) return linux_stdout;
    return stream;
}

__attribute__((used, visibility("hidden"))) int linux_impl_printf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_printf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 1);
    struct text t;
    return deliver_stream(stdout, &t, linux_format(&t, (const char *)r->x[0], &a));
}
__attribute__((used, visibility("hidden"))) int linux_impl_fprintf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_fprintf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 2);
    struct text t;
    return deliver_stream(host_stream((void *)r->x[0]), &t, linux_format(&t, (const char *)r->x[1], &a));
}
__attribute__((used, visibility("hidden"))) int linux_impl_sprintf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_sprintf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 2);
    struct text t;
    return deliver_bounded((char *)r->x[0], SIZE_MAX, &t, linux_format(&t, (const char *)r->x[1], &a));
}
__attribute__((used, visibility("hidden"))) int linux_impl_snprintf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_snprintf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 3);
    struct text t;
    return deliver_bounded((char *)r->x[0], (size_t)r->x[1], &t, linux_format(&t, (const char *)r->x[2], &a));
}
__attribute__((used, visibility("hidden"))) int linux_impl_asprintf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_asprintf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 2);
    struct text t;
    int length = linux_format(&t, (const char *)r->x[1], &a);
    if (length < 0) { free(t.data); *(char **)r->x[0] = NULL; return -1; }
    *(char **)r->x[0] = t.data;
    return length;
}
__attribute__((used, visibility("hidden"))) int linux_impl_errorf(const struct linux_call_regs *r, const uint64_t *stack);
__attribute__((used, visibility("hidden"))) int linux_impl_errorf(const struct linux_call_regs *r, const uint64_t *stack)
{
    struct arg_source a = args_from_regs(r, stack, 1);
    struct text t;
    fputs("ELF_ERRORF ", stderr);
    return deliver_stream(stderr, &t, linux_format(&t, (const char *)r->x[0], &a));
}
LINUX_VARIADIC_STUB(linux_printf, linux_impl_printf)
LINUX_VARIADIC_STUB(linux_fprintf, linux_impl_fprintf)
LINUX_VARIADIC_STUB(linux_sprintf, linux_impl_sprintf)
LINUX_VARIADIC_STUB(linux_snprintf, linux_impl_snprintf)
LINUX_VARIADIC_STUB(linux_asprintf, linux_impl_asprintf)
LINUX_VARIADIC_STUB(linux_errorf, linux_impl_errorf)

/* va_list variants: the Linux va_list arrives as a pointer to its copy. */
static int linux_vfprintf(void *stream, const char *format, const void *va)
{
    struct arg_source a = args_from_va(va);
    struct text t;
    return deliver_stream(host_stream(stream), &t, linux_format(&t, format, &a));
}
static int linux_vprintf(const char *format, const void *va)
{ return linux_vfprintf(stdout, format, va); }
static int linux_vsnprintf(char *buffer, size_t size, const char *format, const void *va)
{
    struct arg_source a = args_from_va(va);
    struct text t;
    return deliver_bounded(buffer, size, &t, linux_format(&t, format, &a));
}
static int linux_vsprintf(char *buffer, const char *format, const void *va)
{ return linux_vsnprintf(buffer, SIZE_MAX, format, va); }
static int linux_vasprintf(char **output, const char *format, const void *va)
{
    struct arg_source a = args_from_va(va);
    struct text t;
    int length = linux_format(&t, format, &a);
    if (length < 0) { free(t.data); *output = NULL; return -1; }
    *output = t.data;
    return length;
}

static void *linux_stdio_resolve(const char *name)
{
    static const struct { const char *name; void *target; } table[] = {
        {"printf", linux_printf}, {"fprintf", linux_fprintf},
        {"sprintf", linux_sprintf}, {"snprintf", linux_snprintf},
        {"asprintf", linux_asprintf}, {"ErrorF", linux_errorf},
        {"vprintf", (void *)&linux_vprintf}, {"vfprintf", (void *)&linux_vfprintf},
        {"vsprintf", (void *)&linux_vsprintf}, {"vsnprintf", (void *)&linux_vsnprintf},
        {"vasprintf", (void *)&linux_vasprintf},
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i)
        if (strcmp(name, table[i].name) == 0) return table[i].target;
    return NULL;
}

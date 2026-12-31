// SPDX-License-Identifier: GPL-3.0-only
// Classic Linux seccomp BPF for the AArch64 task ABI. The input is the
// original svc frame, before conversion to LKD's internal syscall numbers.
// Only the verified, forward-only subset used here can be installed.
#include "Seccomp.h"
#include "task.h"
#include "sig/sig_priv.h"
#include <lkd/syscall_nr.h>

#define AARCH64_AUDIT_ARCH 0xc00000b7U
#define KILL_PROCESS 0x80000000U
#define KILL_THREAD  0x00000000U
#define TRAP         0x00030000U
#define ERRNO_ACTION 0x00050000U
#define ALLOW        0x7fff0000U
#define ACTION_MASK  0xffff0000U
#define SYNC_THREADS 1U
#define MAX_PROGRAM 4096
#define MAX_PATH 32768

struct seccomp_data {
    int32_t nr;
    uint32_t arch;
    uint64_t pc;
    uint64_t args[6];
};
struct program {
    uint16_t length;
    uint64_t instructions;
};
struct instruction {
    uint16_t code;
    uint8_t yes, no;
    uint32_t k;
};
_Static_assert(sizeof(struct seccomp_data) == 64 && sizeof(struct program) == 16 &&
               sizeof(struct instruction) == 8, "Linux seccomp ABI");
struct ready_filter {
    _Atomic unsigned refs;
    unsigned count, length, cost;
    struct ready_filter *parent;
    struct instruction code[];
};

void ready_seccomp_inherit(struct lkd_proc *child, const struct lkd_proc *parent)
{
    struct ready_filter *filter = atomic_load(&parent->filter);
    if (filter) atomic_fetch_add(&filter->refs, 1);
    atomic_store(&child->filter, filter);
}

void ready_seccomp_release(struct lkd_proc *p)
{
    struct ready_filter *f = atomic_load(&p->filter);
    while (f && atomic_fetch_sub(&f->refs, 1) == 1) {
        struct ready_filter *parent = f->parent;
        free(f);
        f = parent;
    }
}

unsigned ready_seccomp_count(const struct lkd_proc *p)
{
    const struct ready_filter *f = atomic_load(&p->filter);
    return f ? f->count : 0;
}

enum {
    IMM = 0x00, LD_WORD = 0x20, ADD = 0x04, SUB = 0x14, MUL = 0x24,
    DIV = 0x34, OR = 0x44, AND = 0x54, LSH = 0x64, RSH = 0x74,
    NEG = 0x84, XOR = 0xa4, JA = 0x05, JEQ = 0x15, JGT = 0x25,
    JGE = 0x35, JSET = 0x45, RET = 0x06
};

static int verify(const struct ready_filter *f)
{
    for (unsigned i = 0; i < f->length; ++i) {
        const struct instruction op = f->code[i];
        const unsigned remaining = f->length - i - 1;
        switch (op.code) {
        case LD_WORD:
            if ((op.k & 3) || op.k >= sizeof(struct seccomp_data)) return 0;
            break;
        case IMM: case ADD: case SUB: case MUL: case OR: case AND: case NEG: case XOR:
            break;
        case DIV:
            if (!op.k) return 0;
            break;
        case LSH: case RSH:
            if (op.k >= 32) return 0;
            break;
        case JA:
            if (op.k >= remaining) return 0;
            break;
        case JEQ: case JGT: case JGE: case JSET:
            if (op.yes >= remaining || op.no >= remaining) return 0;
            break;
        case RET:
            switch (op.k & ACTION_MASK) {
            case KILL_PROCESS: case KILL_THREAD: case TRAP: case ERRNO_ACTION: case ALLOW:
                break;
            default:
                return 0;
            }
            break;
        default: return 0;
        }
    }
    return f->code[f->length - 1].code == RET;
}

static uint32_t run(const struct ready_filter *f, const struct seccomp_data *data)
{
    uint32_t a = 0;
    for (unsigned i = 0; i < f->length; ++i) {
        const struct instruction op = f->code[i];
        switch (op.code) {
        case IMM: a = op.k; break;
        case LD_WORD: memcpy(&a, (const char *)data + op.k, sizeof a); break;
        case ADD: a += op.k; break;
        case SUB: a -= op.k; break;
        case MUL: a *= op.k; break;
        case DIV: a /= op.k; break;
        case OR: a |= op.k; break;
        case AND: a &= op.k; break;
        case NEG: a = 0U - a; break;
        case XOR: a ^= op.k; break;
        case LSH: a <<= op.k; break;
        case RSH: a >>= op.k; break;
        case JA: i += op.k; break;
        case JEQ: i += a == op.k ? op.yes : op.no; break;
        case JGT: i += a > op.k ? op.yes : op.no; break;
        case JGE: i += a >= op.k ? op.yes : op.no; break;
        case JSET: i += (a & op.k) ? op.yes : op.no; break;
        case RET: return op.k;
        default: return KILL_PROCESS;
        }
    }
    return KILL_PROCESS;
}

int ready_seccomp_install(lkd_task *t, unsigned flags, uint64_t program)
{
    if (flags & ~SYNC_THREADS) return -LX_EINVAL;
    struct program spec;
    if (lkd_user_read(program, &spec, sizeof spec)) return -LX_EFAULT;
    if (!spec.length || spec.length > MAX_PROGRAM) return -LX_EINVAL;
    struct lkd_proc *p = t->proc;
    if (!p->no_new_privs) return -LX_EACCES;
    size_t bytes = sizeof(struct instruction) * spec.length;
    struct ready_filter *f = calloc(1, sizeof *f + bytes);
    if (!f) return -LX_ENOMEM;
    f->length = spec.length;
    if (lkd_user_read(spec.instructions, f->code, bytes)) {
        free(f);
        return -LX_EFAULT;
    }
    if (!verify(f)) {
        free(f);
        return -LX_EINVAL;
    }
    // A group has one immutable chain. Appending is atomic for all threads.
    // Per-thread divergent policies are not supported.
    pthread_mutex_lock(&p->lock);
    f->parent = atomic_load(&p->filter);
    f->cost = f->length + (f->parent ? f->parent->cost + 4 : 0);
    f->count = 1 + (f->parent ? f->parent->count : 0);
    if (f->cost > MAX_PATH || (!(flags & SYNC_THREADS) && p->nthreads != 1)) {
        int error = f->cost > MAX_PATH ? -LX_ENOMEM : -LX_EINVAL;
        pthread_mutex_unlock(&p->lock);
        free(f);
        return error;
    }
    atomic_init(&f->refs, 1);
    atomic_store(&p->filter, f);
    pthread_mutex_unlock(&p->lock);
    return 0;
}

LKD_SYSCALL(seccomp)
{
    if (LKD_ARGUI(0) != 1) return -LX_EINVAL;
    return ready_seccomp_install(t, LKD_ARGUI(1), LKD_ARGP(2));
}

void ready_seccomp_register(void)
{
    LKD_REGISTER(seccomp);
}

int ready_seccomp_check(lkd_task *t, uint64_t nr, uint64_t pc, const uint64_t args[6], int64_t *result)
{
    const struct ready_filter *f = atomic_load(&t->proc->filter);
    if (!f) return 0;
    struct seccomp_data data = { .nr = (int32_t)nr, .arch = AARCH64_AUDIT_ARCH, .pc = pc };
    memcpy(data.args, args, sizeof data.args);
    uint32_t action = ALLOW;
    for (; f; f = f->parent) {
        uint32_t value = run(f, &data);
        if ((int32_t)(value & ACTION_MASK) < (int32_t)(action & ACTION_MASK)) action = value;
    }
    uint32_t value = action & 0xffffU;
    *result = -LX_ENOSYS;
    switch (action & ACTION_MASK) {
    case ALLOW:
        return 0;
    case ERRNO_ACTION:
        *result = -(int64_t)(value > 4095 ? 4095 : value);
        break;
    case TRAP: {
        struct lx_siginfo info = { .si_signo = LX_SIGSYS, .si_code = LX_SYS_SECCOMP, .si_errno = (int)value };
        info.u.sys.call_addr = pc;
        info.u.sys.syscall = data.nr;
        info.u.sys.arch = data.arch;
        *result = (int64_t)args[0];
        sig_send_task_full(t, LX_SIGSYS, &info, 1, 1);
        break;
    }
    default:
        // LKD implements a group fatal signal, including for the older KILL action.
        lkd_sig_force_exit(t, LX_SIGSYS);
        break;
    }
    return 1;
}

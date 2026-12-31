/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "RangeGrant.h"
#include <stddef.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A private mailbox in the child's exception-port table. RPC_ALERT is never
 * raised by the kernel for this process and no handler is installed. */
#define SLOT EXC_MASK_RPC_ALERT
#define RECEIVE_MS 3000

typedef struct { mach_msg_header_t head; uint64_t nonce; } Ask;
typedef struct { Ask ask; mach_msg_audit_trailer_t trailer; } AskIn;
/* On the wire: the header, one right per run, then the record. */
typedef struct { uint64_t nonce, bytes, run[RK_RUNS]; } GrantRecord;
typedef struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t entry[RK_RUNS];
    GrantRecord space;
} Grant;
static size_t record_at(unsigned count)
{
    return (offsetof(Grant, entry) + count * sizeof(mach_msg_port_descriptor_t) + 7) & ~(size_t)7;
}
static size_t grant_bytes(unsigned count)
{
    return record_at(count) + offsetof(GrantRecord, run) + count * sizeof(uint64_t);
}
typedef struct { Grant grant; mach_msg_trailer_t trailer; } GrantIn;

static void nap(void)
{
    nanosleep(&(struct timespec){0, 1000000}, NULL);
}

static uint64_t now_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
}

int rk_grants_open(mach_port_t *receive)
{
    *receive = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, receive)) return ENOMEM;
    if (mach_port_insert_right(mach_task_self(), *receive, *receive, MACH_MSG_TYPE_MAKE_SEND)) {
        rk_grants_close(receive);
        return ENOMEM;
    }
    return 0;
}

int rk_grants_inherit(posix_spawnattr_t *attr, mach_port_t receive)
{
    return posix_spawnattr_setexceptionports_np(attr, SLOT, receive, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
}

void rk_grants_close(mach_port_t *receive)
{
    if (*receive == MACH_PORT_NULL) return;
    /* Drop the owner's send right first, then the port with its queue. */
    (void)mach_port_deallocate(mach_task_self(), *receive);
    (void)mach_port_mod_refs(mach_task_self(), *receive, MACH_PORT_RIGHT_RECEIVE, -1);
    *receive = MACH_PORT_NULL;
}

/* vm_region_submap_info_64 names the object, but XNU's vm_map_region_walk()
 * reports SM_EMPTY and no references for a physically contiguous one, which is
 * what a PCI BAR is. VM_REGION_TOP_INFO counts both kinds. The two identities
 * must agree: a shadow chain, or a range replaced in between, is refused. */
static bool observe(uint64_t address, uint64_t bytes, unsigned *references, uint64_t *object)
{
    uint64_t at = address;
    *references = 0;
    *object = 0;
    while (at < address + bytes) {
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info;
        mach_vm_address_t start;
        mach_vm_size_t size;
        for (;;) {
            mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
            start = at;
            if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                                       (vm_region_recurse_info_t)&info, &count) || start > at ||
                count < VM_REGION_SUBMAP_INFO_V2_COUNT_64) return false;
            if (!info.is_submap) break;
            ++depth;
        }
        vm_region_top_info_data_t top;
        mach_msg_type_number_t count = VM_REGION_TOP_INFO_COUNT;
        mach_vm_address_t again = at;
        mach_vm_size_t length;
        mach_port_t unused = MACH_PORT_NULL;
        if (mach_vm_region(mach_task_self(), &again, &length, VM_REGION_TOP_INFO, (vm_region_info_t)&top,
                           &count, &unused) || again > at) return false;
        /* One range, one object, one permission. Never a private copy. */
        if (!info.object_id_full || (*object && *object != info.object_id_full) ||
            top.obj_id != (uint32_t)info.object_id_full ||
            top.share_mode == SM_COW || top.share_mode == SM_EMPTY) return false;
        *object = info.object_id_full;
        if (top.ref_count > *references) *references = top.ref_count;
        at = start + size;
    }
    return true;
}

bool rk_object_at(uint64_t address, uint64_t bytes, uint64_t *object, uint64_t *offset)
{
    for (uint64_t at = address; at < address + bytes;) {
        natural_t depth = 64; /* leaf entries, through any submap */
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        mach_vm_address_t start = at;
        mach_vm_size_t size;
        if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                                   (vm_region_recurse_info_t)&info, &count) || start > at || info.is_submap ||
            !info.object_id_full) return false;
        const uint64_t here = info.offset + (at - start);
        if (at == address) {
            *object = info.object_id_full;
            *offset = here;
        } else if (info.object_id_full != *object || here != *offset + (at - address)) return false;
        at = start + size;
    }
    return bytes != 0;
}

static int make_entry(uint64_t address, uint64_t bytes, bool writable, mach_port_t *entry)
{
    memory_object_size_t size = bytes;
    vm_prot_t protection = VM_PROT_READ | (writable ? VM_PROT_WRITE : 0);
    *entry = MACH_PORT_NULL;
    if (mach_make_memory_entry_64(mach_task_self(), &size, address, protection, entry, MACH_PORT_NULL))
        return EACCES;
    if (size == bytes) return 0;
    (void)mach_port_deallocate(mach_task_self(), *entry);
    *entry = MACH_PORT_NULL;
    return EIO;
}

int rk_range_open(RKRange *range, const void *address, uint64_t bytes)
{
    *range = (RKRange){.address = (uintptr_t)address, .bytes = bytes};
    if (!address || !bytes || (range->address | bytes) & (RK_RANGE_PAGE - 1) ||
        bytes > UINT64_MAX - range->address) return EINVAL;
    /* The first entry can split the map entry and make the object shared.
     * Do that now, so it is part of the baseline and not of a grant. */
    mach_port_t entry;
    int rc = make_entry(range->address, bytes, false, &entry);
    if (rc) return rc;
    (void)mach_port_deallocate(mach_task_self(), entry);
    if (!observe(range->address, bytes, &range->baseline, &range->object) || !range->baseline) return ENOTSUP;
    range->state = RK_RANGE_READY;
    return 0;
}

/* A pager or a physically contiguous object stands for something that a new
 * anonymous object cannot replace. */
static bool ordinary(const RKRange *range)
{
    for (uint64_t at = range->address; at < range->address + range->bytes;) {
        natural_t depth = 64; /* leaf entries, through any submap */
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        mach_vm_address_t start = at;
        mach_vm_size_t size;
        if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth,
                                   (vm_region_recurse_info_t)&info, &count) || start > at || info.is_submap ||
            info.external_pager || info.share_mode == SM_EMPTY) return false;
        at = start + size;
    }
    return true;
}

int rk_range_replace(RKRange *range)
{
    if (range->state == RK_RANGE_CLOSED) return EPERM;
    if (!ordinary(range)) return ENOTSUP;
    const RKRange old = *range;
    /* A named object of its own, made while the old one still exists: the two
     * identities cannot be equal, and it never merges with a neighbour. */
    memory_object_size_t size = old.bytes;
    mach_port_t fresh = MACH_PORT_NULL;
    if (mach_make_memory_entry_64(mach_task_self(), &size, 0, MAP_MEM_NAMED_CREATE | VM_PROT_READ | VM_PROT_WRITE,
                                  &fresh, MACH_PORT_NULL) || size != old.bytes) {
        if (fresh) (void)mach_port_deallocate(mach_task_self(), fresh);
        return ENOMEM;
    }
    mach_vm_address_t address = old.address;
    kern_return_t kr = mach_vm_map(mach_task_self(), &address, old.bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                   fresh, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                                   VM_INHERIT_NONE);
    (void)mach_port_deallocate(mach_task_self(), fresh);
    if (kr) return ENOMEM;
    int rc = rk_range_open(range, (void *)(uintptr_t)old.address, old.bytes);
    if (!rc && range->object == old.object) rc = EIO;
    range->granted = old.granted;
    range->retired = old.retired + old.outstanding;
    if (rc) range->state = RK_RANGE_UNCERTAIN;
    return rc;
}

unsigned rk_range_references(const RKRange *range)
{
    unsigned references;
    uint64_t object;
    if (!observe(range->address, range->bytes, &references, &object) || object != range->object) return 0;
    return references;
}

static bool runs_valid(const RKRun *runs, unsigned count)
{
    if (!count || count > RK_RUNS) return false;
    for (unsigned i = 0; i < count; ++i)
        if (!runs[i].address || !runs[i].bytes || ((runs[i].address | runs[i].bytes) & (RK_RANGE_PAGE - 1))) return false;
    return true;
}

int rk_memory_lend(uint64_t address, uint64_t bytes, mach_port_t receive, const audit_token_t *peer,
                   uint64_t nonce, bool writable)
{
    return rk_runs_lend(&(RKRun){address, bytes}, 1, receive, peer, nonce, writable);
}

int rk_runs_lend(const RKRun *runs, unsigned count, mach_port_t receive, const audit_token_t *peer,
                 uint64_t nonce, bool writable)
{
    mach_port_t reply;
    if (!runs_valid(runs, count)) return EPERM;
    int rc = rk_request_take(receive, peer, nonce, &reply);
    return rc ? rc : rk_runs_answer(runs, count, &reply, nonce, writable);
}

int rk_request_take(mach_port_t receive, const audit_token_t *peer, uint64_t nonce, mach_port_t *reply)
{
    *reply = MACH_PORT_NULL;
    if (!peer || !nonce) return EPERM;
    AskIn in;
    const mach_msg_option_t options = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    if (mach_msg(&in.ask.head, options, 0, sizeof(in), receive, RECEIVE_MS, MACH_PORT_NULL)) return ETIMEDOUT;
    if (in.ask.head.msgh_size == sizeof(Ask) && !(in.ask.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        MACH_MSGH_BITS_REMOTE(in.ask.head.msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE &&
        !memcmp(&in.trailer.msgh_audit, peer, sizeof(*peer)) && in.ask.nonce == nonce &&
        in.ask.head.msgh_remote_port != MACH_PORT_NULL) {
        *reply = in.ask.head.msgh_remote_port;
        return 0;
    }
    /* A stale or foreign request gets nothing, not even an answer. */
    mach_msg_destroy(&in.ask.head);
    return EACCES;
}

void rk_request_refuse(mach_port_t *reply)
{
    if (*reply != MACH_PORT_NULL) (void)mach_port_deallocate(mach_task_self(), *reply);
    *reply = MACH_PORT_NULL;
}

int rk_runs_answer(const RKRun *runs, unsigned count, mach_port_t *reply, uint64_t nonce, bool writable)
{
    uint64_t total = 0;
    if (!runs_valid(runs, count)) { rk_request_refuse(reply); return EPERM; }
    for (unsigned i = 0; i < count; ++i) total += runs[i].bytes;
    Grant out = {.head = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                          .msgh_remote_port = *reply}};
    GrantRecord record = {.nonce = nonce, .bytes = total};
    unsigned used = 0;
    int rc = 0;
    for (unsigned i = 0; i < count && !rc; ++i) {
        /* One entry stops where the owner's own map entry does. */
        for (uint64_t done = 0; done < runs[i].bytes && !rc;) {
            mach_port_t entry = MACH_PORT_NULL;
            memory_object_size_t size = runs[i].bytes - done;
            if (used == RK_RUNS) { rc = E2BIG; break; }
            if (mach_make_memory_entry_64(mach_task_self(), &size, runs[i].address + done,
                                          VM_PROT_READ | (writable ? VM_PROT_WRITE : 0), &entry, MACH_PORT_NULL) ||
                !size || size > runs[i].bytes - done || (size & (RK_RANGE_PAGE - 1))) rc = EIO;
            if (entry != MACH_PORT_NULL)
                out.entry[used] = (mach_msg_port_descriptor_t){.name = entry, .disposition = MACH_MSG_TYPE_MOVE_SEND,
                                                               .type = MACH_MSG_PORT_DESCRIPTOR};
            record.run[used] = size;
            if (entry != MACH_PORT_NULL) ++used;
            done += size;
        }
    }
    if (rc) {
        for (unsigned i = 0; i < used; ++i) (void)mach_port_deallocate(mach_task_self(), out.entry[i].name);
        rk_request_refuse(reply);
        return rc;
    }
    *reply = MACH_PORT_NULL; /* moves with the message */
    out.body.msgh_descriptor_count = used;
    out.head.msgh_size = (mach_msg_size_t)grant_bytes(used);
    memcpy((char *)&out + record_at(used), &record, grant_bytes(used) - record_at(used));
    if (mach_msg(&out.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, out.head.msgh_size, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)) {
        mach_msg_destroy(&out.head);
        return EPIPE;
    }
    return 0;
}

void rk_grants_flush(mach_port_t receive)
{
    AskIn in;
    while (!mach_msg(&in.ask.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_LARGE, 0, sizeof(in), receive, 0,
                     MACH_PORT_NULL)) mach_msg_destroy(&in.ask.head);
}

bool rk_object_references(const void *address, uint64_t object, unsigned *references)
{
    vm_region_top_info_data_t top;
    mach_msg_type_number_t n = VM_REGION_TOP_INFO_COUNT;
    mach_vm_address_t at = (uintptr_t)address;
    mach_vm_size_t size;
    mach_port_t unused;
    if (mach_vm_region(mach_task_self(), &at, &size, VM_REGION_TOP_INFO, (vm_region_info_t)&top, &n, &unused) ||
        at > (uintptr_t)address || top.obj_id != (uint32_t)object || top.share_mode == SM_COW) return false;
    *references = top.ref_count;
    return true;
}

static bool count_outside(const void *address, uint64_t object, unsigned *outside)
{
    unsigned all, own = 0;
    mach_vm_size_t size;
    if (!rk_object_references(address, object, &all)) return false;
    for (mach_vm_address_t at = 0;; at += size) {
        natural_t depth = 64;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (mach_vm_region_recurse(mach_task_self(), &at, &size, &depth, (vm_region_recurse_info_t)&info, &n)) break;
        if (!info.is_submap && info.object_id_full == object) ++own;
    }
    if (!own || own > all) return false;
    *outside = all - own;
    return true;
}

bool rk_outside_references(const void *address, uint64_t object, unsigned *outside)
{
    /* Another thread can map or unmap during the walk. Two equal counts. */
    unsigned last = 0, now;
    bool known = false;
    for (unsigned i = 0; i < 50; ++i) {
        if (!count_outside(address, object, &now)) known = false;
        else if (known && now == last) { *outside = now; return true; }
        else { last = now; known = true; }
        nap();
    }
    return false;
}

int rk_range_lend(RKRange *range, mach_port_t receive, const audit_token_t *peer,
                  uint64_t nonce, bool writable)
{
    mach_port_t reply;
    if (range->state != RK_RANGE_READY) return EPERM;
    int rc = rk_request_take(receive, peer, nonce, &reply);
    return rc ? rc : rk_range_answer(range, &reply, nonce, writable);
}

int rk_range_answer(RKRange *range, mach_port_t *reply, uint64_t nonce, bool writable)
{
    if (range->state != RK_RANGE_READY) { rk_request_refuse(reply); return EPERM; }
    if (!range->common && !range->outstanding && rk_range_references(range) != range->baseline) {
        range->state = RK_RANGE_UNCERTAIN;
        rk_request_refuse(reply);
        return EBUSY;
    }
    int rc = rk_runs_answer(&(RKRun){range->address, range->bytes}, 1, reply, nonce, writable);
    if (rc) return rc;
    ++range->outstanding;
    ++range->granted;
    return 0;
}

void rk_range_retire(RKRange *range)
{
    if (!range->outstanding) {
        range->state = RK_RANGE_UNCERTAIN;
        return;
    }
    --range->outstanding;
    ++range->retired;
}

bool rk_range_bounded(const RKRange *range)
{
    const unsigned now = rk_range_references(range);
    return now && now <= range->baseline + range->outstanding;
}

bool rk_range_settled(RKRange *range, unsigned milliseconds)
{
    if (range->state != RK_RANGE_READY || range->outstanding) return false;
    /* Paging can hold a transient reference. It can only delay success. */
    for (const uint64_t deadline = now_ms() + milliseconds;;) {
        if (rk_range_references(range) == range->baseline) return true;
        if (now_ms() >= deadline) break;
        nap();
    }
    range->state = RK_RANGE_UNCERTAIN;
    return false;
}

int rk_peer_halt(pid_t child, unsigned milliseconds)
{
    if (child <= 1 || kill(child, SIGSTOP)) return child <= 1 ? EINVAL : errno;
    for (const uint64_t deadline = now_ms() + milliseconds;;) {
        siginfo_t info = {0};
        /* WNOWAIT keeps an exit status for rk_peer_destroy(). */
        if (waitid(P_PID, (id_t)child, &info, WSTOPPED | WEXITED | WNOHANG | WNOWAIT) && errno != EINTR) return errno;
        if (info.si_pid == child) return info.si_code == CLD_STOPPED ? 0 : ESRCH;
        if (now_ms() >= deadline) return ETIMEDOUT;
        usleep(50);
    }
}

int rk_peer_resume(pid_t child)
{
    return child <= 1 ? EINVAL : kill(child, SIGCONT) ? errno : 0;
}

int rk_peer_destroy(pid_t child, int *status)
{
    if (child <= 1) return EINVAL;
    if (kill(child, SIGKILL) && errno != ESRCH) return errno;
    for (;;) {
        int value = 0;
        pid_t done = waitpid(child, &value, 0);
        if (done < 0 && errno == EINTR) continue;
        if (done != child) return done < 0 ? errno : ECHILD;
        if (WIFSTOPPED(value)) continue;
        if (status) *status = value;
        return 0;
    }
}

int rk_member_signal(const audit_token_t *peer, int number)
{
    audit_token_t token = *peer;
    return proc_signal_with_audittoken(&token, number);
}

int rk_member_halt(const audit_token_t *peer, unsigned milliseconds)
{
    const int rc = rk_member_signal(peer, SIGSTOP);
    if (rc) return rc;
    const pid_t pid = rk_member_pid(peer);
    for (const uint64_t deadline = now_ms() + milliseconds;;) {
        struct proc_bsdinfo info;
        if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != (int)sizeof(info)) return ESRCH;
        if (info.pbi_status == 4 /* SSTOP */) {
            char path[PROC_PIDPATHINFO_MAXSIZE]; /* still the same process */
            audit_token_t token = *peer;
            return proc_pidpath_audittoken(&token, path, sizeof(path)) > 0 ? 0 : ESRCH;
        }
        if (info.pbi_status == 5 /* SZOMB */) return ESRCH;
        if (now_ms() >= deadline) return ETIMEDOUT;
        usleep(50);
    }
}

mach_port_t rk_grants_copy(void)
{
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count = EXC_TYPES_COUNT;
    return task_get_exception_ports(mach_task_self(), SLOT, masks, &count, ports, behaviors, flavors) || count != 1
        ? MACH_PORT_NULL : ports[0];
}

typedef struct { mach_msg_header_t head; mach_msg_body_t body; mach_msg_port_descriptor_t right; uint64_t nonce; } Right;

int rk_right_answer(mach_port_t *reply, uint64_t nonce, mach_port_t right)
{
    Right out = {.head = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
                          .msgh_size = sizeof(out), .msgh_remote_port = *reply},
                 .body = {1}, .nonce = nonce,
                 .right = {.name = right, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
    *reply = MACH_PORT_NULL;
    if (!mach_msg(&out.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(out), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)) return 0;
    mach_msg_destroy(&out.head);
    return EPIPE;
}

int rk_right_receive(mach_port_t *reply, uint64_t nonce, mach_port_t *right)
{
    struct { Right in; mach_msg_trailer_t trailer; } got = {0};
    *right = MACH_PORT_NULL;
    const kern_return_t kr = mach_msg(&got.in.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(got), *reply, RECEIVE_MS,
                                      MACH_PORT_NULL);
    (void)mach_port_mod_refs(mach_task_self(), *reply, MACH_PORT_RIGHT_RECEIVE, -1);
    *reply = MACH_PORT_NULL;
    if (kr) return ETIMEDOUT;
    if (!(got.in.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) || got.in.head.msgh_size != sizeof(Right) ||
        got.in.body.msgh_descriptor_count != 1 || got.in.right.type != MACH_MSG_PORT_DESCRIPTOR ||
        got.in.right.disposition != MACH_MSG_TYPE_MOVE_SEND || got.in.nonce != nonce || got.in.right.name == MACH_PORT_NULL) {
        mach_msg_destroy(&got.in.head);
        return EPROTO;
    }
    *right = got.in.right.name;
    return 0;
}

mach_port_t rk_grants_adopt(void)
{
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count = EXC_TYPES_COUNT;
    if (task_get_exception_ports(mach_task_self(), SLOT, masks, &count, ports, behaviors, flavors) || count != 1)
        return MACH_PORT_NULL;
    if (task_set_exception_ports(mach_task_self(), SLOT, MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE)) {
        (void)mach_port_deallocate(mach_task_self(), ports[0]);
        return MACH_PORT_NULL;
    }
    return ports[0];
}

int rk_view_request(mach_port_t grants, uint64_t nonce, mach_port_t *reply)
{
    *reply = MACH_PORT_NULL;
    if (grants == MACH_PORT_NULL || !nonce) return EINVAL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, reply)) return ENOMEM;
    Ask ask = {{.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                .msgh_size = sizeof(ask), .msgh_remote_port = grants, .msgh_local_port = *reply}, nonce};
    if (!mach_msg(&ask.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(ask), 0, MACH_PORT_NULL,
                  RECEIVE_MS, MACH_PORT_NULL)) return 0;
    (void)mach_port_mod_refs(mach_task_self(), *reply, MACH_PORT_RIGHT_RECEIVE, -1);
    *reply = MACH_PORT_NULL;
    return EPIPE;
}

static int receive_view(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void **view, bool fixed);
int rk_view_receive(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void **view)
{
    return receive_view(reply, nonce, bytes, writable, view, false);
}

int rk_view_receive_at(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void *at)
{
    void *view = at;
    return !at ? EINVAL : receive_view(reply, nonce, bytes, writable, &view, true);
}

static int receive_view(mach_port_t *reply, uint64_t nonce, uint64_t bytes, bool writable, void **view, bool fixed)
{
    const mach_vm_address_t wanted = (uintptr_t)*view;
    *view = NULL;
    GrantIn in = {0};
    kern_return_t kr = mach_msg(&in.grant.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(in), *reply,
                                RECEIVE_MS, MACH_PORT_NULL);
    (void)mach_port_mod_refs(mach_task_self(), *reply, MACH_PORT_RIGHT_RECEIVE, -1);
    *reply = MACH_PORT_NULL;
    if (kr) return ETIMEDOUT;
    GrantRecord record = {0};
    const unsigned runs = in.grant.body.msgh_descriptor_count;
    const bool whole = (in.grant.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) && runs && runs <= RK_RUNS &&
                       in.grant.head.msgh_size == grant_bytes(runs);
    if (whole) memcpy(&record, (const char *)&in.grant + record_at(runs), grant_bytes(runs) - record_at(runs));
    if (!whole || record.nonce != nonce || record.bytes != bytes) {
        mach_msg_destroy(&in.grant.head);
        return EPROTO;
    }
    /* Hold one contiguous place, then put every run in it. */
    const vm_prot_t protection = VM_PROT_READ | (writable ? VM_PROT_WRITE : 0);
    mach_vm_address_t address = wanted;
    kr = mach_vm_map(mach_task_self(), &address, bytes, fixed ? 0 : 65535, fixed ? VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE : VM_FLAGS_ANYWHERE,
                     MACH_PORT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE);
    const bool placed = !kr;
    uint64_t done = 0;
    for (unsigned i = 0; i < runs; ++i) {
        const mach_port_t entry = in.grant.entry[i].name;
        const uint64_t run = record.run[i];
        if (!kr && run) {
            mach_vm_address_t at = address + done;
            if (entry == MACH_PORT_NULL || run > bytes - done || (run & (RK_RANGE_PAGE - 1))) kr = KERN_INVALID_ARGUMENT;
            else kr = mach_vm_map(mach_task_self(), &at, run, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, entry, 0, FALSE,
                                  protection, protection, VM_INHERIT_NONE);
            done += run;
        }
        /* Keep the view, not a right that another process could map again. */
        if (entry != MACH_PORT_NULL) (void)mach_port_deallocate(mach_task_self(), entry);
    }
    if (!kr && done != bytes) kr = KERN_INVALID_ARGUMENT;
    if (kr) {
        /* A fixed place stays held, without access, as the caller had it. */
        if (placed && fixed)
            (void)mach_vm_map(mach_task_self(), &address, bytes, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, MACH_PORT_NULL, 0, FALSE,
                              VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE);
        else if (placed) (void)mach_vm_deallocate(mach_task_self(), address, bytes);
        return ENOMEM;
    }
    *view = (void *)(uintptr_t)address;
    return 0;
}

int rk_view_drop(void *view, uint64_t bytes)
{
    return mach_vm_deallocate(mach_task_self(), (uintptr_t)view, bytes) ? EINVAL : 0;
}

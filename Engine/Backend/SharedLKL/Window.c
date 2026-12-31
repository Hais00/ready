/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Window.h"
#include <libproc.h>
#include <mach/mach_vm.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void count(RKWindow *w, const RKHeld *h, int by)
{
    if (h->state == RK_HELD_FREE) w->free += (unsigned)by;
    if (h->state != RK_HELD_BACK) return;
    w->back += (unsigned)by;
    w->back_bytes += (uint64_t)(int64_t)by * h->bytes;
    if (h->ended) w->ended += (unsigned)by;
}

static RKHeld **place(RKWindow *w, const RKHeld *h)
{
    RKHeld **at = &w->held;
    while (*at && *at != h) at = &(*at)->next;
    return at;
}

void rk_held_set(RKWindow *w, RKHeld *h, RKHeldState state, bool ended)
{
    RKHeld **at = place(w, h);
    if (*at) count(w, h, -1);
    else { h->next = NULL; *at = h; }
    h->state = state;
    h->ended = ended;
    if (state == RK_HELD_BACK && !h->since) h->since = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    count(w, h, 1);
    w->oldest = 0;
    for (const RKHeld *o = w->held; o; o = o->next)
        if (o->state == RK_HELD_BACK && (!w->oldest || o->since < w->oldest)) w->oldest = o->since;
    pthread_cond_broadcast(&w->changed);
}

void rk_held_drop(RKWindow *w, RKHeld *h)
{
    RKHeld **at = place(w, h);
    if (!*at) return;
    count(w, h, -1);
    *at = h->next;
    pthread_cond_broadcast(&w->changed);
}

void rk_window_move(RKWindow *w, bool begins)
{
    pthread_mutex_lock(&w->lock);
    if (begins) ++w->moving;
    else --w->moving;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->lock);
}

static bool add(RKViews *v, uint64_t address, uint64_t bytes, uint64_t offset)
{
    if (v->count == v->room) {
        const unsigned room = v->room ? 2 * v->room : 64;
        RKView *more = realloc(v->at, room * sizeof(*more));
        if (!more) return false;
        v->at = more;
        v->room = room;
    }
    v->at[v->count++] = (RKView){address, bytes, offset};
    return true;
}

/* The range at an address or after it. */
static bool own_range(uint64_t at, uint64_t *object, RKView *out)
{
    natural_t depth = 64;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;
    mach_vm_address_t start = at;
    mach_vm_size_t size;
    if (mach_vm_region_recurse(mach_task_self(), &start, &size, &depth, (vm_region_recurse_info_t)&info, &n)) return false;
    *object = info.is_submap ? 0 : info.object_id_full;
    *out = (RKView){start, size, info.offset};
    return true;
}

static bool peer_range(pid_t pid, uint64_t at, uint32_t *object, RKView *out)
{
    struct proc_regioninfo info;
    if (proc_pidinfo(pid, PROC_PIDREGIONINFO, at, &info, sizeof(info)) != (int)sizeof(info)) return false;
    *object = info.pri_flags & PROC_REGION_SUBMAP ? 0 : info.pri_obj_id;
    *out = (RKView){info.pri_address, info.pri_size, info.pri_offset};
    return true;
}

bool rk_proof_look(RKProof *p, uint64_t shown, const audit_token_t *peers, unsigned count)
{
    if (!shown || count > RK_PEERS) return false;
    p->object = shown;
    p->peers = count;
    p->own.count = 0;
    uint64_t object;
    uint32_t name;
    RKView v;
    for (uint64_t at = 0; own_range(at, &object, &v); at = v.address + v.bytes)
        if (object == p->object && !add(&p->own, v.address, v.bytes, v.offset)) return false;
    for (unsigned i = 0; i < count; ++i) {
        RKViews *views = &p->peer[i];
        views->count = 0;
        p->who[i] = peers[i];
        const pid_t pid = rk_member_pid(&peers[i]);
        for (uint64_t at = 0; peer_range(pid, at, &name, &v) && v.address + v.bytes > at; at = v.address + v.bytes)
            if (name == (uint32_t)p->object && !add(views, v.address, v.bytes, v.offset)) return false;
    }
    return true;
}

static bool same(const RKView *a, const RKView *b)
{
    return a->address == b->address && a->bytes == b->bytes && a->offset == b->offset;
}

/* Forgets every range that is no longer as it was seen. Returns how many are left. */
static unsigned still_there(RKProof *p)
{
    uint64_t object;
    uint32_t name;
    RKView now;
    unsigned kept = 0, all = 0;
    for (unsigned n = 0; n < p->own.count; ++n)
        if (own_range(p->own.at[n].address, &object, &now) && object == p->object && same(&now, &p->own.at[n]))
            p->own.at[kept++] = now;
    all = p->own.count = kept;
    for (unsigned i = 0; i < p->peers; ++i) {
        RKViews *v = &p->peer[i];
        kept = 0;
        for (unsigned n = 0; n < v->count; ++n)
            if (peer_range(rk_member_pid(&p->who[i]), v->at[n].address, &name, &now) && name == (uint32_t)p->object && same(&now, &v->at[n]))
                v->at[kept++] = now;
        all += v->count = kept;
    }
    return all;
}

static bool mapped(const RKProof *p, const RKHeld *h)
{
    for (unsigned r = 0; r < h->count; ++r)
        for (unsigned i = 0; i < p->peers; ++i)
            for (unsigned n = 0; n < p->peer[i].count; ++n) {
                const RKView *v = &p->peer[i].at[n];
                if (v->offset < h->runs[r].address + h->runs[r].bytes && h->runs[r].address < v->offset + v->bytes) return true;
            }
    return false;
}

bool rk_proof_settle(RKProof *p, RKWindow *w)
{
    p->freed = p->halted = p->halted_us = 0;
    p->bytes = 0;
    if (!w->object || w->object != p->object || w->moving) return false;
    bool asked[RK_PEERS] = {false}, proved = true;
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < p->peers && proved; ++i) {
        if (!p->peer[i].count) continue;
        asked[i] = true;
        ++p->halted;
        proved = !rk_member_halt(&p->who[i], 100);
    }
    /* A call that was already in the kernel can end after the halt. Look more than
     * once, always for the same ranges before and after the number. */
    const unsigned seen = proved ? still_there(p) : 0;
    for (unsigned round = 0; round < 3 && proved; ++round) {
        unsigned all;
        proved = rk_object_references(w->alias, w->object, &all) && all == seen + w->constant && still_there(p) == seen;
    }
    for (unsigned i = 0; i < p->peers; ++i) if (asked[i]) (void)rk_member_signal(&p->who[i], SIGCONT);
    p->halted_us = p->halted ? (unsigned)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000) : 0;
    if (!proved) return false;
    for (RKHeld *h = w->held, *next; h; h = next) {
        next = h->next;
        if ((h->state != RK_HELD_BACK && !(h->state == RK_HELD_IDLE && w->pressed)) || mapped(p, h)) continue;
        rk_held_set(w, h, RK_HELD_FREE, h->ended);
        ++p->freed;
        p->bytes += h->bytes;
    }
    w->pressed = false;
    return true;
}

void rk_proof_end(RKProof *p)
{
    free(p->own.at);
    for (unsigned i = 0; i < RK_PEERS; ++i) free(p->peer[i].at);
    *p = (RKProof){0};
}

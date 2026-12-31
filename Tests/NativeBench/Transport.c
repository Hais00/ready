// SPDX-License-Identifier: GPL-3.0-only
// The wire client against a fake renderer: socket on descriptor 3, the request
// ring, the event stream and real Mach messages. No GPU. The client holds one
// session per process, so every scenario runs in a child of its own.
#include "ReadyNativeTransport.h"
#include "ReadyNativeShare.h"
#include "ReadyNativeTrack.h"
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "Transport.c:%d: %s (%s)\n", __LINE__, #x, RNMError()); \
    fflush(NULL); _exit(1); } } while (0)

enum { kWire = 0x314d4e52, kRingMagic = 0x31524e52, kEventMagic = 0x31454e52 };
enum { kRingSize = 32 << 20, kRingPrefix = 128 };
#define CAPS_MAGIC UINT64_C(0x524e4d0000000000)
enum { kCompleted = 1, kFailed, kPacket, kPresentFailed, kUnshared, kCreated, kWritten };
enum { kPoolBytes = 1 << 20, kPoolSlice = 64 << 10 };

typedef struct { uint32_t magic, op; uint64_t bytes, args[8]; } Request;
typedef struct { uint32_t magic, status; uint64_t value, bytes; } Reply;
typedef struct { uint32_t magic, kind; uint64_t serial, value, extra, length; } Event;
typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t entry;
    uint64_t nonce, id, length;
} BlockMessage;

// One accepted op 66 and the outcome the renderer will report for it.
typedef struct { uint64_t number, handle, words[2]; uint32_t length; bool fail; } Outcome;
enum { kHeldOutcomes = 64 };

// How the next shared buffer's block is delivered.
enum Delivery { kDeliver, kWithNoise, kLate, kNever };

static struct Fake {
    uint64_t capabilities;
    bool declineEvents, declineShare;
    int socket;
    _Atomic int events;             // the test thread closes it: TSan sees no order here either
    uint8_t *ring;
    uint64_t consumed;
    bool async;
    mach_port_t peer;
    uint64_t nonce, nextHandle, nextShare;
    // The test thread looks at these. TSan sees no ordering through a socket.
    uint8_t *_Atomic pool;          // one pool block for standalone buffers
    _Atomic uint64_t poolShare, lastShare;
    uint64_t poolUsed;
    _Atomic enum Delivery delivery;
    _Atomic unsigned count[80], posted[80], replied[80];
    char order[256];
    _Atomic uint64_t serial, ticket, serialBytes;
    _Atomic bool autoComplete;
    _Atomic unsigned stallMS;       // delay before the next record is taken
    _Atomic unsigned slowSubmissions, socketSubmissions;
    pthread_mutex_t eventLock;
    pthread_t thread;
    // Creations wait here: until `gather` of them are in, or forever.
    Outcome held[kHeldOutcomes];
    unsigned holding;
    _Atomic unsigned gather;
    pthread_mutex_t heldLock;
    _Atomic unsigned created, socketCreations;
    _Atomic uint64_t creation;
    _Atomic bool keepCreations;
} fake = { .nextHandle = 100, .nextShare = 1, .socket = -1, .events = -1, .eventLock = PTHREAD_MUTEX_INITIALIZER,
           .heldLock = PTHREAD_MUTEX_INITIALIZER };

static void sleepMS(unsigned ms) { usleep(ms * 1000); }

// The tracker: only the pins matter to the transport.
static const void *_Atomic pinnedAt;
static _Atomic size_t pinnedBytes;
static _Atomic unsigned pins, unpins;
void RNTPin(const void *address, size_t length) { pinnedAt = address; pinnedBytes = length; atomic_fetch_add(&pins, 1); }
void RNTUnpin(const void *address, size_t length)
{
    CHECK(address == pinnedAt && length == pinnedBytes);
    atomic_fetch_add(&unpins, 1);
}
static _Atomic uint64_t unsharedID, unsharedMapped;
static _Atomic uint64_t writtenBuffer, writtenOffset, writtenLength;

static bool readAll(int fd, void *memory, size_t n)
{
    uint8_t *p = memory;
    while (n) {
        ssize_t got = recv(fd, p, n, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        p += got;
        n -= (size_t)got;
    }
    return true;
}

static bool writeAll(int fd, const void *memory, size_t n)
{
    const uint8_t *p = memory;
    while (n) {
        ssize_t put = send(fd, p, n, 0);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        p += put;
        n -= (size_t)put;
    }
    return true;
}

static void sendEvent(uint32_t kind, uint64_t serial, uint64_t value, const void *payload, uint64_t length)
{
    Event event = {kEventMagic, kind, serial, value, 0, length};
    pthread_mutex_lock(&fake.eventLock);
    writeAll(fake.events, &event, sizeof(event));
    if (length) writeAll(fake.events, payload, (size_t)length);
    pthread_mutex_unlock(&fake.eventLock);
}

static void reply(uint64_t value, const void *payload, size_t length)
{
    Reply r = {kWire, 0, value, length};
    writeAll(fake.socket, &r, sizeof(r));
    if (length) writeAll(fake.socket, payload, length);
}

static void sendDescriptor(int descriptor)
{
    uint8_t ready = descriptor >= 0;
    struct iovec data = {&ready, 1};
    union { struct cmsghdr align; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1};
    if (ready) {
        msg.msg_control = control.bytes;
        msg.msg_controllen = sizeof(control.bytes);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_len = CMSG_LEN(sizeof(int));
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(c), &descriptor, sizeof(int));
    }
    CHECK(sendmsg(fake.socket, &msg, 0) == 1);
}

enum Flaw { kSound, kWrongNonce, kWrongID, kShort, kOddLength, kNoDescriptor, kLong };

static void sendBlock(uint8_t *memory, uint64_t id, uint64_t length, enum Flaw flaw)
{
    memory_object_size_t size = length;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(mach_task_self(), &size, (mach_vm_address_t)memory,
        VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_VM_SHARE, &entry, MACH_PORT_NULL) == KERN_SUCCESS && size >= length);
    struct { BlockMessage m; uint64_t extra; } out = {0};
    out.m.header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    out.m.header.msgh_size = sizeof(out.m);
    out.m.header.msgh_remote_port = fake.peer;
    out.m.body.msgh_descriptor_count = 1;
    out.m.entry = (mach_msg_port_descriptor_t){.name = entry, .disposition = MACH_MSG_TYPE_COPY_SEND,
                                               .type = MACH_MSG_PORT_DESCRIPTOR};
    out.m.nonce = fake.nonce + (flaw == kWrongNonce);
    out.m.id = id;
    out.m.length = length + (flaw == kOddLength);
    if (flaw == kWrongID) out.m.header.msgh_id = 7;
    if (flaw == kShort) out.m.header.msgh_size = sizeof(out.m) - 8;
    if (flaw == kLong) out.m.header.msgh_size = sizeof(out);
    if (flaw == kNoDescriptor) out.m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    CHECK(mach_msg(&out.m.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, out.m.header.msgh_size, 0, 0, 1000, 0)
          == MACH_MSG_SUCCESS);
    mach_port_deallocate(mach_task_self(), entry);
}

static uint8_t *allocate(size_t size)
{
    mach_vm_address_t at = 0;
    CHECK(mach_vm_map(mach_task_self(), &at, size, 0xffff, VM_FLAGS_ANYWHERE, 0, 0, 0,
                      VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    return (uint8_t *)at;
}

static uint8_t *latePointer;
static uint64_t lateID;
static void *sendLate(void *unused)
{
    sleepMS(150);
    sendBlock(latePointer, lateID, kPoolSlice, kSound);
    return unused;
}

// Places a standalone buffer: {share id, offset}. Delivery flaws make a block of their own.
static void placeBuffer(uint64_t length, uint64_t *share, uint64_t *offset)
{
    *share = *offset = 0;
    if (!fake.peer) return;
    if (fake.delivery == kDeliver) {
        const uint64_t slice = (length + kPoolSlice - 1) / kPoolSlice * kPoolSlice;
        if (fake.poolUsed + slice > kPoolBytes) return;
        if (!fake.pool) {
            fake.pool = allocate(kPoolBytes);
            fake.poolShare = fake.nextShare++;
            sendBlock(fake.pool, fake.poolShare, kPoolBytes, kSound);
        }
        *share = fake.poolShare;
        *offset = fake.poolUsed;
        fake.poolUsed += slice;
    } else {
        uint8_t *memory = allocate(kPoolSlice);
        memory[0] = 0x5a;
        *share = fake.nextShare++;
        if (fake.delivery == kWithNoise) {
            for (enum Flaw flaw = kWrongNonce; flaw <= kLong; ++flaw) sendBlock(memory, *share, kPoolSlice, flaw);
            sendBlock(memory, *share, kPoolSlice, kSound);
            uint8_t *other = allocate(kPoolSlice);   // A duplicate id must not replace the first.
            other[0] = 0x11;
            sendBlock(other, *share, kPoolSlice, kSound);
        } else if (fake.delivery == kLate) {
            latePointer = memory;
            lateID = *share;
            pthread_t thread;
            pthread_create(&thread, NULL, sendLate, NULL);
            pthread_detach(thread);
        }
    }
    fake.lastShare = *share;
}

// What a creation answers follows from what it asked, so that a thread can
// tell its own outcome from another's.
static uint64_t digest(const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < n; ++i) hash = (hash ^ p[i]) * UINT64_C(1099511628211);
    return hash;
}

static void report(const Outcome *o)
{
    if (o->fail) sendEvent(kCreated, o->number, 0, "no such function", 16);
    else sendEvent(kCreated, o->number, o->handle, o->words, o->length);
}

// The last to arrive is answered first. heldLock is held.
static void reportHeld(void)
{
    while (fake.holding) report(&fake.held[--fake.holding]);
}

static void create(const Request *q, const uint8_t *payload)
{
    const uint64_t *a = q->args, *inner = (const uint64_t *)payload;
    CHECK(fake.async && a[0] == atomic_load(&fake.creation) + 1 && q->bytes >= 64);
    atomic_store(&fake.creation, a[0]);
    const uint8_t *body = payload + 64;
    const size_t n = q->bytes - 64;
    Outcome o = {.number = a[0], .handle = fake.nextHandle++};
    uint64_t hash = 0;
    const uint8_t *name = body;     // Past the fixed state, where there is one.
    switch (a[1]) {
    case 9:
        CHECK(inner[0] == 7 && n);
        hash = digest(body, n);
        o.words[0] = hash;
        o.words[1] = (uint32_t)~hash;
        o.length = 16;
        break;
    case 10:
        CHECK(inner[0] == 7 && inner[1] == 8 && inner[2] && n > inner[2] && inner[3] == 80);
        hash = digest(body, n);
        o.words[0] = hash;
        o.length = 8;
        break;
    case 20:
    case 32: {
        const size_t state = a[1] == 20 ? sizeof(RNMRenderOptions) : sizeof(RNMRenderTargets);
        CHECK(inner[0] == 7 && inner[1] == 8 && inner[2] && n > state + inner[2]);
        name = body + state;
        hash = digest(name, n - state);
        o.words[0] = hash;
        o.length = 8;
        break;
    }
    case 21:
        CHECK(inner[0] == 0x30000 && inner[1] == 1 && n);
        hash = digest(body, n);
        break;
    default:
        CHECK(false);
    }
    o.fail = (size_t)(body + n - name) >= 3 && !memcmp(name, "bad", 3);
    pthread_mutex_lock(&fake.heldLock);
    CHECK(fake.holding < kHeldOutcomes);
    fake.held[fake.holding++] = o;
    atomic_fetch_add(&fake.created, 1);
    if (!fake.keepCreations && fake.holding >= (fake.gather ? fake.gather : 1)) reportHeld();
    pthread_mutex_unlock(&fake.heldLock);
}

static void handle(const Request *q, const uint8_t *payload, int mode)
{
    const uint32_t op = q->op;
    const uint64_t *a = q->args;
    atomic_fetch_add(&fake.count[op], 1);
    atomic_fetch_add(mode == 2 ? &fake.posted[op] : &fake.replied[op], 1);
    size_t used = strlen(fake.order);
    if (used + 8 < sizeof(fake.order) && op != 12) snprintf(fake.order + used, 8, "%u ", op);
    if (mode == 2) {
        const bool async = fake.async && (op == 7 || op == 65 || op == 66 || op == 67 || op == 68 ||
                                          (op == 12 && a[1] == 2));
        CHECK(async || op == 4 || op == 11 || op == 56 || (op == 12 && a[1] == 1));
    }
    switch (op) {
    case 1: {
        uint8_t info[280] = {0};
        memcpy(info + 24, "Fake device", 12);
        reply(fake.capabilities, info, sizeof(info));
        return;
    }
    case 16: reply(2, NULL, 0); return;
    case 59: {
        if (fake.declineEvents) { sendDescriptor(-1); return; }
        int pair[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        int on = 1;
        setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
        fake.events = pair[0];
        fake.async = true;
        sendDescriptor(pair[1]);
        close(pair[1]);
        return;
    }
    case 60: {
        char name[128] = {0};
        CHECK(q->bytes >= 1 && q->bytes <= 127);
        memcpy(name, payload, q->bytes);
        CHECK(!strncmp(name, "app.ready.native.", 17));
        if (fake.declineShare) { reply(0, NULL, 0); return; }
        CHECK(bootstrap_look_up(bootstrap_port, name, &fake.peer) == KERN_SUCCESS);
        fake.nonce = a[0];
        reply(1, NULL, 0);
        return;
    }
    case 3: {
        const uint64_t id = fake.nextHandle++;
        if (!fake.async) { reply(id, NULL, 0); return; }
        uint64_t out[3] = {0, 0, id << 20};
        placeBuffer(a[0], &out[0], &out[1]);
        reply(id, out, sizeof(out));
        return;
    }
    case 25: reply(fake.nextHandle++, NULL, 0); return;
    case 26: {
        uint64_t out[2] = {a[1] + 100 + (a[0] == 1 ? ((const uint64_t *)payload)[0] : 0), 256};
        reply(0, out, sizeof(out));
        return;
    }
    case 27: {
        const uint64_t id = fake.nextHandle++;
        uint64_t out[5] = {a[1], a[2], 0, 0, id << 20};
        if (fake.async && fake.pool) { out[2] = fake.poolShare; out[3] = a[1]; }
        reply(id, out, fake.async ? 40 : 16);
        return;
    }
    case 28: {
        const uint64_t id = fake.nextHandle++;
        uint64_t out[3] = {a[1], 4096, id | UINT64_C(7) << 32};
        reply(id, out, fake.async ? 24 : 16);
        return;
    }
    case 6: case 19: case 29: case 30: {
        const uint64_t id = fake.nextHandle++;
        uint64_t bits = id | UINT64_C(7) << 32;
        reply(id, &bits, fake.async ? 8 : 0);
        return;
    }
    case 22: reply(1, NULL, 0); return;
    case 31: reply(256, NULL, 0); return;
    case 67: if (mode != 2) reply(a[0] == 999 ? 0 : (a[0] << 24) | 0x800000, NULL, 0); return;
    case 68: {
        const RNMRefreshRecord *records = (const void *)payload;
        CHECK(a[0] && q->bytes == a[0] * sizeof(*records));
        for (uint64_t i = 0; i < a[0]; ++i)
            CHECK(records[i].source == i && records[i].destination == i + 1 && records[i].sourceOffset == 4 * i &&
                  records[i].destinationOffset == 8 * i && records[i].length == 12);
        if (mode != 2) reply(0, NULL, 0);
        return;
    }
    case 8: {
        uint32_t pixel[4] = {1, 2, 3, 4};
        reply(0, pixel, a[3] * a[4] * 4);
        return;
    }
    case 24: reply(a[1] == 1 ? a[0] << 20 : a[0] | UINT64_C(7) << 32, NULL, 0); return;
    case 66:
        if (mode != 2) reply(0, NULL, 0);
        if (mode == 0) atomic_fetch_add(&fake.socketCreations, 1);
        create(q, payload);
        return;
    case 9: case 10: case 20: case 21: case 32: reply(fake.nextHandle++, NULL, 0); return;
    case 14: reply(UINT64_C(3) << 32 | 4, NULL, 0); return;
    case 15: reply(5, NULL, 0); return;
    case 54: reply(6, NULL, 0); return;
    case 12:
        if (a[1] != 2) { if (mode != 2) reply(1234, NULL, 0); return; }
        // Wire order is serial order, whatever the number of submitting threads.
        CHECK(a[2] == atomic_load(&fake.serial) + 1);
        CHECK(q->bytes >= a[0] * sizeof(RNMCommand));
        // The payload after the command names its serial's caller and repeats a byte.
        if (q->bytes > a[0] * sizeof(RNMCommand)) {
            const uint8_t *data = payload + a[0] * sizeof(RNMCommand);
            const size_t n = q->bytes - a[0] * sizeof(RNMCommand);
            const RNMCommand *command = (const RNMCommand *)payload;
            CHECK(data[0] == (uint8_t)command->args[0] && data[n - 1] == (uint8_t)command->args[0]);
        }
        atomic_fetch_add(&fake.serialBytes, q->bytes);
        atomic_store(&fake.serial, a[2]);
        if (mode != 2) reply(0, NULL, 0);
        if (mode == 0) atomic_fetch_add(&fake.socketSubmissions, 1);
        if (atomic_load(&fake.autoComplete)) {
            if (a[2] % 7 == 0) sendEvent(kFailed, a[2], 0, "planned failure", 15);
            else sendEvent(kCompleted, a[2], a[2] * 10, NULL, 0);
        }
        return;
    case 65:
        CHECK(a[3] == atomic_load(&fake.ticket) + 1);
        atomic_store(&fake.ticket, a[3]);
        if (mode != 2) reply(0, NULL, 0);
        if (atomic_load(&fake.autoComplete)) {
            // Larger than the client's read buffer, to take the direct path too.
            static uint8_t packet[200000];
            const size_t n = a[3] % 2 ? sizeof(packet) : 33;
            memset(packet, (int)a[3], n);
            if (a[3] % 5 == 0) sendEvent(kPresentFailed, a[3], 0, "no encoder", 10);
            else sendEvent(kPacket, a[3], 5, packet, n);
        }
        return;
    default:
        if (mode != 2) reply(0, NULL, 0);
    }
}

static void *serve(void *unused)
{
    uint8_t *payload = malloc(64 << 20);
    for (;;) {
        Request q;
        if (!readAll(fake.socket, &q, 16)) break;
        int mode = 0;
        if (q.magic == kRingMagic) {
            const bool posted = q.op != 0;
            const uint64_t length = q.bytes;
            const unsigned stall = atomic_exchange(&fake.stallMS, 0);
            if (stall) sleepMS(stall);
            CHECK(fake.ring && length >= sizeof(q) && length <= kRingSize);
            _Atomic uint64_t *produced = (void *)(fake.ring + 64), *consumed = (void *)fake.ring;
            CHECK(atomic_load_explicit(produced, memory_order_acquire) >= fake.consumed + length);
            uint8_t *data = fake.ring + kRingPrefix;
            for (uint64_t done = 0; done < length;) {
                const uint64_t at = (fake.consumed + done) % kRingSize;
                uint64_t n = length - done;
                if (n > kRingSize - at) n = kRingSize - at;
                uint8_t *to = done < sizeof(q) ? (uint8_t *)&q + done : payload + done - sizeof(q);
                if (done < sizeof(q) && n > sizeof(q) - done) n = sizeof(q) - done;
                memcpy(to, data + at, n);
                done += n;
            }
            fake.consumed += length;
            atomic_store_explicit(consumed, fake.consumed, memory_order_release);
            CHECK(q.magic == kWire && q.bytes == length - sizeof(q));
            mode = posted ? 2 : 1;
        } else {
            if (q.magic != kWire || !readAll(fake.socket, (uint8_t *)&q + 16, sizeof(q) - 16)) break;
            if (q.op == 57) {
                char name[32];
                snprintf(name, sizeof(name), "/rnt-%d", getpid());
                int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
                CHECK(fd >= 0 && !shm_unlink(name) && !ftruncate(fd, kRingPrefix + kRingSize));
                fake.ring = mmap(NULL, kRingPrefix + kRingSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                CHECK(fake.ring != MAP_FAILED);
                atomic_fetch_add(&fake.count[57], 1);
                strcat(fake.order, "57 ");
                sendDescriptor(fd);
                close(fd);
                continue;
            }
            CHECK(q.bytes <= 64 << 20 && readAll(fake.socket, payload, q.bytes));
        }
        CHECK(q.op < 80);
        handle(&q, payload, mode);
    }
    free(payload);
    return unused;
}

// --- The client side -------------------------------------------------------

static struct Seen {
    pthread_mutex_t lock;
    uint64_t completed, failed, packets, packetFailures, closed;
    uint64_t lastSerial, lastTicket, firstFailure;
    bool orderBroken;
} seen = {.lock = PTHREAD_MUTEX_INITIALIZER};
static int context;

static void onCompleted(void *c, uint64_t serial, const char *error, uint64_t ns)
{
    pthread_mutex_lock(&seen.lock);
    seen.orderBroken |= c != &context || serial != seen.lastSerial + 1 || seen.closed;
    seen.lastSerial = serial;
    if (error) {
        ++seen.failed;
        if (!seen.firstFailure) seen.firstFailure = serial;
    } else {
        ++seen.completed;
        seen.orderBroken |= ns != serial * 10;
    }
    pthread_mutex_unlock(&seen.lock);
}

static void onPacket(void *c, uint64_t ticket, void *bytes, size_t length, uint64_t ns, const char *error)
{
    pthread_mutex_lock(&seen.lock);
    seen.orderBroken |= c != &context || ticket != seen.lastTicket + 1 || seen.closed;
    seen.lastTicket = ticket;
    if (error) {
        ++seen.packetFailures;
        seen.orderBroken |= bytes != NULL || length != 0;
    } else {
        ++seen.packets;
        const uint8_t *p = bytes;
        seen.orderBroken |= !p || length != (ticket % 2 ? 200000 : 33) || ns != 5 ||
            p[0] != (uint8_t)ticket || p[length - 1] != (uint8_t)ticket;
    }
    free(bytes);
    pthread_mutex_unlock(&seen.lock);
}

static void onClosed(void *c)
{
    pthread_mutex_lock(&seen.lock);
    seen.orderBroken |= c != &context;
    ++seen.closed;
    pthread_mutex_unlock(&seen.lock);
}

static uint64_t total(const uint64_t *field)
{
    pthread_mutex_lock(&seen.lock);
    uint64_t value = *field;
    pthread_mutex_unlock(&seen.lock);
    return value;
}

#define AWAIT(x) do { for (int i_ = 0; !(x); ++i_) { CHECK(i_ < 10000); sleepMS(1); } } while (0)
static uint64_t outcomes(void) { return total(&seen.completed) + total(&seen.failed); }
static bool ordered(void)
{
    pthread_mutex_lock(&seen.lock);
    bool ok = !seen.orderBroken;
    pthread_mutex_unlock(&seen.lock);
    return ok;
}

static void onUnshared(void *c, uint64_t share)
{
    CHECK(c == &context);
    unsharedMapped = RNSLength(share);   // Told before the mapping goes.
    unsharedID = share;
}

static void onWritten(void *c, uint64_t buffer, uint64_t offset, uint64_t length)
{
    CHECK(c == &context);
    writtenOffset = offset;
    writtenLength = length;
    writtenBuffer = buffer;
}

static void start(uint64_t capabilities)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    if (pair[0] == 3) pair[0] = fcntl(3, F_DUPFD, 10);
    CHECK(dup2(pair[1], 3) == 3);
    if (pair[1] != 3) close(pair[1]);
    int on = 1;
    setsockopt(pair[0], SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
    fake.socket = pair[0];
    fake.capabilities = capabilities;
    CHECK(!setenv("READY_NATIVE_GPU_FD", "3", 1));
    CHECK(!pthread_create(&fake.thread, NULL, serve, NULL));
    CHECK(RNMConnect() && RNMConnected() && RNMPyrowave());
    CHECK(!strcmp(RNMDeviceName(), "Fake device"));
    static const RNMEvents events = {onCompleted, onPacket, onClosed, onUnshared, onWritten};
    RNMSetEvents(&events, &context);
}

static uint64_t submit(uint8_t tag, size_t bytes)
{
    uint8_t *data = malloc(bytes ? bytes : 1);
    memset(data, tag, bytes);
    RNMCommand command = {.op = RNMBeginBlit, .args = {tag}};
    uint64_t serial = RNMSubmitAsync(&command, 1, data, bytes);
    free(data);
    return serial;
}

static void die(void)
{
    shutdown(fake.events, SHUT_RDWR);
    shutdown(fake.socket, SHUT_RDWR);
    pthread_join(fake.thread, NULL);
    close(fake.events);
    close(fake.socket);
}

// --- Scenarios -------------------------------------------------------------

static const uint64_t kToday = CAPS_MAGIC | 3, kAll = CAPS_MAGIC | 15, kCompiles = CAPS_MAGIC | 31;
static const uint64_t kTwins = CAPS_MAGIC | 127;

static void twins(void)
{
    setenv("READY_NATIVE_TWIN", "1", 1);
    start(kTwins);
    CHECK(RNMTwinSupported());
    uint64_t a = RNMCreateBuffer(4096, 0), share = 0;
    void *base = NULL;
    size_t length = 0;
    CHECK(a && RNMBufferBlock(a, &share, &base, &length) && share == fake.poolShare && length == kPoolBytes);
    CHECK(base == RNMBufferContents(a));
    CHECK(!RNMBufferBlock(12345, &share, &base, &length));
    // Synchronous for an address, posted otherwise. Zero is a refusal.
    CHECK(RNMTwin(a) == ((a << 24) | 0x800000) && fake.replied[67] == 1);
    CHECK(!RNMTwin(999) && RNMConnected());
    CHECK(RNMTwinPosted(a));
    AWAIT(fake.posted[67] == 1);
    // One op per 65536 records, posted, in order with the work behind it.
    enum { kRecords = 70000 };
    static RNMRefreshRecord records[kRecords];
    for (uint64_t i = 0; i < kRecords; ++i) records[i] = (RNMRefreshRecord){i, i + 1, 4 * i, 8 * i, 12};
    for (uint64_t i = 65536; i < kRecords; ++i)
        records[i] = (RNMRefreshRecord){i - 65536, i - 65535, 4 * (i - 65536), 8 * (i - 65536), 12};
    CHECK(RNMRefresh(records, kRecords) && submit(1, 16) == 1);
    AWAIT(fake.posted[68] == 2 && fake.serial == 1);
    // The reply of a texture read is written by the kernel: pinned.
    uint32_t pixels[4] = {0};
    CHECK(RNMReadTexture(a, 0, 0, 2, 2, pixels, 8) && pixels[3] == 4);
    CHECK(pins == unpins && pins && pinnedAt == pixels && pinnedBytes == 16);
    // In no order with completions: what the GPU writes of a twinned buffer.
    const uint64_t written = 512;
    sendEvent(kWritten, a, 256, &written, sizeof(written));
    AWAIT(writtenBuffer == a);
    CHECK(writtenOffset == 256 && writtenLength == 512 && RNMConnected());
    RNMRelease(a);
    sendEvent(kUnshared, fake.poolShare, 0, NULL, 0);
    AWAIT(unsharedID == fake.poolShare && !RNSLength(fake.poolShare));
    CHECK(unsharedMapped == kPoolBytes);
    die();
}

static void twinsOff(void)
{
    setenv("READY_NATIVE_TWIN", "0", 1);
    start(kTwins);
    CHECK(RNMAsyncSupported() && !RNMTwinSupported());
    CHECK(!RNMTwin(101) && !RNMTwinPosted(101) && !fake.count[67]);
    die();
}

static void twinsNotAsked(void)
{
    unsetenv("READY_NATIVE_TWIN");
    start(kTwins);
    CHECK(RNMAsyncSupported() && !RNMTwinSupported() && !fake.count[67]);
    die();
}

static void twinsNotOffered(void)
{
    setenv("READY_NATIVE_TWIN", "1", 1);
    start(kAll);
    CHECK(!RNMTwinSupported() && !RNMTwinPosted(101) && !fake.count[67]);
    die();
}

static void caches(void)
{
    RNMHeapInfo info;
    RNMHeapTexture d = {64, 64, 80, 1, 2, 2, 1, 1}, e = {128, 64, 80, 1, 2, 2, 1, 1};
    for (int i = 0; i < 50; ++i) {
        CHECK(RNMSupportsBC());
        CHECK(RNMHeapBufferSize(64, 0, &info) && info.first == 164 && info.second == 256);
        CHECK(RNMHeapBufferSize(65, 0, &info) && info.first == 165);
        CHECK(RNMHeapTextureSize(&d, &info) && info.first == 164);
        CHECK(RNMHeapTextureSize(&e, &info) && info.first == 228);
        CHECK(RNMLinearAlignment(80, false) == 256 && RNMLinearAlignment(80, true) == 256);
    }
    CHECK(fake.count[22] == 1 && fake.count[26] == 4 && fake.count[31] == 2);
}

// The session of today, on the wire and in behaviour.
static void expectLegacy(void)
{
    CHECK(!RNMAsyncSupported() && RNMDeferredSupported());
    uint64_t buffer = RNMCreateBuffer(4096, 0), heap = RNMCreateHeap(1 << 20, 0, 0);
    CHECK(buffer && heap && !RNMBufferContents(buffer));
    CHECK(RNMBufferGPUAddress(buffer) == buffer << 20 && fake.count[24] == 1);
    RNMHeapInfo info;
    CHECK(RNMHeapBuffer(heap, 0, 512, 0, &info) && info.second == 512);
    RNMHeapTexture d = {4, 4, 80, 1, 2, 2, 1, 1};
    CHECK(RNMHeapNewTexture(heap, 4096, &d, &info) && info.first == 4096);
    CHECK(RNMCreateTexture(4, 4, 80, 1, 2));
    RNMCommand command = {.op = RNMBeginBlit};
    uint64_t ns = 0;
    CHECK(RNMSubmit(&command, 1, NULL, 0, &ns) && ns == 1234);
    CHECK(RNMSubmitDeferred(&command, 1, NULL, 0));
    CHECK(!RNMSubmitAsync(&command, 1, NULL, 0) && !RNMPresentAsync(1, 16, 16));
    uint32_t pixel = 0;
    CHECK(RNMWriteTexture(buffer, 0, 0, 1, 1, &pixel, 4));
    RNMRelease(buffer);
    CHECK(RNMSupportsBC());
    CHECK(!fake.posted[7] && !fake.count[60] && !fake.count[65]);
}

static void legacy(void)
{
    start(kToday);
    expectLegacy();
    CHECK(!fake.count[59]);
    CHECK(!strcmp(fake.order, "1 16 57 3 25 24 27 28 6 7 11 22 "));
    caches();
    die();
}

static void asyncDisabled(void)
{
    setenv("READY_NATIVE_ASYNC", "0", 1);
    start(kAll);
    expectLegacy();
    CHECK(!fake.count[59]);
    die();
}

static void eventsDeclined(void)
{
    fake.declineEvents = true;
    start(kAll);
    expectLegacy();
    CHECK(fake.count[59] == 1);
    die();
}

static void withoutShare(void)
{
    CHECK(RNMAsyncSupported() && fake.count[59] == 1);
    uint64_t buffer = RNMCreateBuffer(4096, 0);
    CHECK(buffer && !RNMBufferContents(buffer) && RNMBufferGPUAddress(buffer) == buffer << 20 && !fake.count[24]);
    CHECK(submit(1, 16) == 1);
    AWAIT(fake.serial == 1);
    sendEvent(kCompleted, 1, 10, NULL, 0);
    AWAIT(outcomes() == 1);
}

static void shareDisabled(void)
{
    setenv("READY_NATIVE_SHARE", "0", 1);
    start(kAll);
    withoutShare();
    CHECK(!fake.count[60]);
    die();
}

static void shareDeclined(void)
{
    fake.declineShare = true;
    start(kAll);
    CHECK(fake.count[60] == 1);
    withoutShare();
    die();
}

static void objects(void)
{
    char folder[] = "/tmp/rnt-profile-XXXXXX";
    CHECK(mkdtemp(folder));
    setenv("READY_NATIVE_PROFILE_DIR", folder, 1);
    start(kAll);
    CHECK(RNMAsyncSupported() && fake.count[59] == 1 && fake.count[60] == 1);

    uint64_t a = RNMCreateBuffer(4096, 0), b = RNMCreateBuffer(100000, 0);
    uint8_t *pa = RNMBufferContents(a), *pb = RNMBufferContents(b);
    CHECK(pa && pb == pa + kPoolSlice);
    // Visible both ways, through two mappings of the same pages.
    memset(pa, 0xa7, 4096);
    CHECK(fake.pool[0] == 0xa7 && fake.pool[4095] == 0xa7);
    fake.pool[kPoolSlice + 99999] = 0x3c;
    CHECK(pb[99999] == 0x3c);

    uint64_t heap = RNMCreateHeap(1 << 20, 0, 0);
    RNMHeapInfo info;
    uint64_t hb = RNMHeapBuffer(heap, 512 << 10, 4096, 0, &info);
    CHECK(hb && info.first == 512 << 10 && info.second == 4096);
    CHECK((uint8_t *)RNMBufferContents(hb) == pa + (512 << 10) && RNMBufferGPUAddress(hb) == hb << 20);
    RNMHeapTexture d = {4, 4, 80, 1, 2, 2, 1, 1};
    uint64_t ht = RNMHeapNewTexture(heap, 4096, &d, &info);
    CHECK(ht && info.first == 4096 && info.second == 4096);
    RNMSampler sampler = {0};
    uint64_t made[] = {ht, RNMCreateTexture(4, 4, 80, 1, 2), RNMCreateTextureEx(4, 4, 80, 1, 2, 2, 1, 1),
                       RNMTextureView(ht, 80, 2, 0, 1, 0, 1, UINT64_MAX), RNMTextureOverBuffer(a, 0, 256, &d),
                       RNMCreateSampler(&sampler)};
    for (size_t i = 0; i < sizeof(made) / sizeof(*made); ++i)
        CHECK(made[i] && RNMResourceID(made[i]) == (made[i] | UINT64_C(7) << 32));
    CHECK(RNMBufferGPUAddress(a) == a << 20);
    CHECK(!fake.count[24]);
    // An object the table does not know is still asked for.
    CHECK(RNMResourceID(heap) == (heap | UINT64_C(7) << 32) && fake.count[24] == 1);
    caches();

    // Enough handles to grow every shard, then release most of them.
    enum { kMany = 20000 };
    static uint64_t many[kMany];
    for (int i = 0; i < kMany; ++i) CHECK((many[i] = RNMCreateTexture(4, 4, 80, 1, 2)));
    for (int i = 0; i < kMany; ++i) if (i % 3) RNMRelease(many[i]);
    AWAIT(fake.count[11] == kMany - (kMany + 2) / 3);
    const unsigned asked = fake.count[24];
    for (int i = 0; i < kMany; i += 3) CHECK(RNMResourceID(many[i]) == (many[i] | UINT64_C(7) << 32));
    CHECK(fake.count[24] == asked);
    CHECK(RNMResourceID(many[1]) && fake.count[24] == asked + 1);

    // Release forgets the buffer. UNSHARED unmaps the block.
    RNMRelease(a);
    RNMRelease(b);
    RNMRelease(hb);
    CHECK(!RNMBufferContents(a) && !RNMBufferContents(hb));
    CHECK(RNSLength(fake.poolShare) == kPoolBytes);
    sendEvent(kUnshared, fake.poolShare, 0, NULL, 0);
    AWAIT(!RNSLength(fake.poolShare));

    fake.autoComplete = true;
    CHECK(submit(2, 16) == 1);
    AWAIT(outcomes() == 1);
    // Rows 20 (the async request) and 28 (its delivery) reach the profile.
    sleepMS(60);
    CHECK(submit(3, 16) == 2);
    AWAIT(outcomes() == 2);
    fflush(NULL);
    DIR *dir = opendir(folder);
    struct dirent *entry;
    bool request = false, delivery = false;
    while ((entry = readdir(dir))) {
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", folder, entry->d_name);
        FILE *f = entry->d_name[0] == '.' ? NULL : fopen(path, "rb");
        if (!f) continue;
        uint64_t row[8];
        while (fread(row, sizeof(row), 1, f) == 1) {
            request |= row[0] == 20 && row[3] == 12;
            delivery |= row[0] == 28 && row[3] == kCompleted && row[4] == 1 && row[5] == 10;
        }
        fclose(f);
        unlink(path);
    }
    closedir(dir);
    rmdir(folder);
    CHECK(request && delivery && ordered());
    die();
}

static void delivery(void)
{
    start(kAll);
    fake.delivery = kWithNoise;
    uint64_t a = RNMCreateBuffer(64, 0);
    uint8_t *p = RNMBufferContents(a);
    CHECK(a && p && p[0] == 0x5a && RNSLength(fake.lastShare) == kPoolSlice);
    fake.delivery = kLate;
    a = RNMCreateBuffer(64, 0);
    p = RNMBufferContents(a);
    CHECK(a && p && p[0] == 0x5a);
    // A block that never arrives fails the allocation and gives the handle back.
    fake.delivery = kNever;
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const clock_t used = clock();
    CHECK(!RNMCreateBuffer(64, 0));
    const uint64_t waited = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began;
    CHECK(waited > 2900000000u && waited < 6000000000u);
    CHECK(clock() - used < CLOCKS_PER_SEC);
    AWAIT(fake.count[11] == 1);
    CHECK(RNMConnected());
    die();
}

static void submissions(void)
{
    start(kAll);
    fake.autoComplete = true;
    enum { kCount = 3000 };
    for (int i = 1; i <= kCount; ++i) {
        CHECK(submit((uint8_t)i, (size_t)(i % 97) * 13) == (uint64_t)i);
        if (i % 10 == 0) CHECK(RNMPresentAsync(5, 640, 360) == (uint64_t)i / 10);
        if (i % 100 == 0) CHECK(RNMBufferGPUAddress(1) == 1 << 20);   // A reply between posted records.
    }
    AWAIT(outcomes() == kCount && total(&seen.packets) + total(&seen.packetFailures) == kCount / 10);
    CHECK(total(&seen.failed) == kCount / 7 && total(&seen.packetFailures) == kCount / 50);
    CHECK(fake.posted[12] == kCount && fake.posted[65] == kCount / 10 && !fake.replied[12] && !fake.replied[65]);
    uint32_t pixel = 0;
    CHECK(RNMWriteTexture(5, 0, 0, 1, 1, &pixel, 4));
    AWAIT(fake.posted[7] == 1);
    // Too large for the ring: through the socket, with a reply, still in order.
    CHECK(submit(9, 33 << 20) == kCount + 1);
    CHECK(submit(10, 8) == kCount + 2);
    AWAIT(outcomes() == kCount + 2);
    CHECK(fake.socketSubmissions == 1 && fake.replied[12] == 1 && ordered() && !total(&seen.closed));
    die();
}

enum { kThreads = 8, kEach = 600 };
static _Atomic unsigned char given[kThreads * kEach + 1];
static void *submitMany(void *argument)
{
    const uint8_t tag = (uint8_t)(uintptr_t)argument;
    uint64_t last = 0;
    for (int i = 0; i < kEach; ++i) {
        uint64_t serial = submit(tag, 1 + (size_t)((i * 131 + tag) % 4000));
        CHECK(serial > last && serial <= kThreads * kEach && !atomic_fetch_add(&given[serial], 1));
        last = serial;
        if (i % 64 == 0) {
            uint64_t buffer = RNMCreateBuffer(64, 0);
            CHECK(buffer && RNMBufferGPUAddress(buffer) == buffer << 20);
            RNMRelease(buffer);
        }
    }
    return NULL;
}

static void threads(void)
{
    start(kAll);
    fake.autoComplete = true;
    pthread_t thread[kThreads];
    for (int i = 0; i < kThreads; ++i) pthread_create(&thread[i], NULL, submitMany, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < kThreads; ++i) pthread_join(thread[i], NULL);
    AWAIT(outcomes() == kThreads * kEach);
    CHECK(fake.serial == kThreads * kEach && ordered());
    die();
}

static void ringFull(void)
{
    start(kAll);
    fake.autoComplete = true;
    // About four times the ring: it fills and wraps while the renderer is slow.
    for (int i = 1; i <= 130; ++i) {
        if (i % 40 == 1) fake.stallMS = 30;
        CHECK(submit((uint8_t)i, (1 << 20) + (size_t)i * 77) == (uint64_t)i);
    }
    AWAIT(outcomes() == 130);
    CHECK(fake.posted[12] == 130 && !fake.socketSubmissions && fake.serialBytes > 3u * kRingSize);
    // A stall beyond the bounded wait takes the socket, in order.
    fake.stallMS = 700;
    for (int i = 131; i <= 170; ++i) CHECK(submit((uint8_t)i, 1 << 20) == (uint64_t)i);
    AWAIT(outcomes() == 170);
    CHECK(fake.socketSubmissions >= 1 && ordered());
    die();
}

static void death(void)
{
    start(kAll);
    uint64_t buffer = RNMCreateBuffer(64, 0);
    uint8_t *p = RNMBufferContents(buffer);
    for (int i = 1; i <= 20; ++i) CHECK(submit((uint8_t)i, 8) == (uint64_t)i);
    for (int i = 1; i <= 5; ++i) CHECK(RNMPresentAsync(5, 16, 16) == (uint64_t)i);
    AWAIT(fake.ticket == 5);
    for (int i = 1; i <= 7; ++i) sendEvent(kCompleted, (uint64_t)i, (uint64_t)i * 10, NULL, 0);
    static uint8_t packet[200000];
    memset(packet, 1, sizeof(packet));
    sendEvent(kPacket, 1, 5, packet, sizeof(packet));
    die();
    AWAIT(total(&seen.closed));
    sleepMS(20);
    CHECK(seen.completed == 7 && seen.failed == 13 && seen.firstFailure == 8);
    CHECK(seen.packets == 1 && seen.packetFailures == 4 && seen.closed == 1 && ordered());
    CHECK(!RNMConnected() && !RNMAsyncSupported() && !submit(1, 8) && !RNMPresentAsync(5, 16, 16));
    CHECK(seen.failed == 13 && seen.closed == 1);
    // The game still holds the pointer.
    p[0] = 1;
    CHECK(RNMBufferContents(buffer) == p);
    RNMRelease(buffer);
}

// Death found by a sender first, while other threads keep submitting.
static _Atomic uint64_t accepted;
static void *submitUntilDead(void *unused)
{
    for (;;) {
        uint64_t serial = submit(1, 256);
        if (!serial) return unused;
        uint64_t top = atomic_load(&accepted);
        while (top < serial && !atomic_compare_exchange_weak(&accepted, &top, serial)) {}
        if (serial % 64 == 0) (void)RNMBufferGPUAddress(999999);
    }
}

static void deathUnderLoad(void)
{
    start(kAll);
    pthread_t thread[4];
    for (int i = 0; i < 4; ++i) pthread_create(&thread[i], NULL, submitUntilDead, NULL);
    AWAIT(fake.serial > 500);
    die();
    for (int i = 0; i < 4; ++i) pthread_join(thread[i], NULL);
    AWAIT(total(&seen.closed));
    // Exactly one failure for every serial a caller was given, none for others.
    CHECK(total(&seen.failed) == atomic_load(&accepted) && seen.closed == 1 && ordered());
}

static int malformedCase;
static void malformed(void)
{
    start(kAll);
    for (int i = 1; i <= 3; ++i) CHECK(submit((uint8_t)i, 8) == (uint64_t)i);
    CHECK(RNMPresentAsync(5, 16, 16) == 1);
    AWAIT(fake.ticket == 1);
    Event event = {kEventMagic, kCompleted, 1, 10, 0, 0};
    switch (malformedCase) {
    case 0: event.magic ^= 1; break;
    case 1: event.serial = 2; break;                                       // skips one
    case 2: event.kind = 9; break;
    case 3: event.extra = 1; break;
    case 4: event.length = 4; break;                                       // completion with payload
    case 5: event.kind = kPacket; event.length = (16u << 20) + 1; break;
    case 6: event.kind = kFailed; event.length = 1024; break;
    case 7: event.kind = kPacket; event.length = 0; break;
    case 8: event.kind = kPacket; event.serial = 2; event.length = 1; break;   // never issued
    case 9: event.kind = kUnshared; event.length = 1; break;
    case 10: event.length = UINT64_MAX; break;
    default: break;
    }
    // The stream stays open: the client has to end the session by itself.
    if (malformedCase == 11) {                                             // cut inside a record
        CHECK(writeAll(fake.events, &event, 17));
        shutdown(fake.events, SHUT_WR);
    } else CHECK(writeAll(fake.events, &event, sizeof(event)));
    AWAIT(total(&seen.closed));
    CHECK(!RNMConnected() && seen.failed == 3 && !seen.completed && seen.packetFailures == 1);
    CHECK(seen.closed == 1 && ordered());
    die();
}

// --- Creations (op 66) -----------------------------------------------------

// Create one object of the kind and check that the answers are its own. They
// come from the table: the fake would answer ops 14, 15 and 54 otherwise.
static uint64_t createChecked(unsigned kind, const char *name)
{
    const size_t n = strlen(name);
    char names[128];
    snprintf(names, sizeof(names), "%sf", name);
    static const RNMRenderTargets targets;
    uint64_t handle;
    if (kind == 0) {
        handle = RNMCreateCompute(7, name);
        if (!handle) return 0;
        const uint64_t hash = digest(name, n);
        uint32_t width = 0, threads = 0;
        const bool known = RNMComputeLimits(handle, &width, &threads);
        const uint32_t writes = RNMComputeWriteMask(handle);
        if (!RNMConnected()) return 0;
        CHECK(known && width == (uint32_t)hash && threads == (uint32_t)(hash >> 32));
        CHECK(writes == (uint32_t)~hash);
    } else if (kind < 4) {
        handle = kind == 1 ? RNMCreateRender(7, name, 8, "f", 80, 0)
            : kind == 2 ? RNMCreateRenderEx(7, name, 8, "f", 80, 0, &targets.base)
            : RNMCreateRenderTargets(7, name, 8, "f", 80, 0, 0, false, &targets);
        if (!handle) return 0;
        const uint64_t writes = RNMRenderWriteMasks(handle);
        if (!RNMConnected()) return 0;
        CHECK(writes == digest(names, n + 1));
    } else handle = RNMCreateLibraryFromSource(name, n, 0x30000, true);
    return handle;
}

typedef struct { unsigned kind, index, rounds; uint64_t handle; char reason[64]; } Creator;

static void *createOne(void *argument)
{
    Creator *c = argument;
    char name[64];
    snprintf(name, sizeof(name), "%s%u", c->index == 3 ? "bad" : "kernel", c->index);
    c->handle = createChecked(c->kind, name);
    if (!c->handle) snprintf(c->reason, sizeof(c->reason), "%s", RNMError());
    return NULL;
}

// Outcomes in reverse order, while submissions go on beside the waiting threads.
static void creations(void)
{
    start(kCompiles);
    fake.autoComplete = true;
    fake.gather = 9;    // One more than the threads: nothing is answered yet.
    Creator creator[8] = {0};
    pthread_t thread[8];
    for (unsigned i = 0; i < 8; ++i) {
        creator[i] = (Creator){.kind = i % 5, .index = i};
        pthread_create(&thread[i], NULL, createOne, &creator[i]);
    }
    AWAIT(fake.created == 8);
    // Every creation is waiting, and the session works.
    for (int i = 1; i <= 50; ++i) CHECK(submit((uint8_t)i, 100) == (uint64_t)i);
    AWAIT(outcomes() == 50);
    CHECK(RNMBufferGPUAddress(1) == 1 << 20);
    pthread_mutex_lock(&fake.heldLock);
    CHECK(fake.holding == 8);
    reportHeld();
    pthread_mutex_unlock(&fake.heldLock);
    for (unsigned i = 0; i < 8; ++i) {
        pthread_join(thread[i], NULL);
        if (i == 3) CHECK(!creator[i].handle && !strcmp(creator[i].reason, "no such function"));
        else CHECK(creator[i].handle >= 100);
        for (unsigned j = 0; j < i; ++j) CHECK(!creator[i].handle || creator[i].handle != creator[j].handle);
    }
    // A failed creation costs only itself.
    fake.gather = 0;
    CHECK(!RNMCreateCompute(7, "bad") && !strcmp(RNMError(), "no such function") && RNMConnected());
    const uint64_t handle = createChecked(0, "after");
    CHECK(handle && !fake.count[9] && !fake.count[14] && !fake.count[15] && !fake.count[54]);
    CHECK(fake.posted[66] == 10 && !fake.replied[66]);
    // Release forgets the answers: the renderer is asked again.
    RNMRelease(handle);
    CHECK(RNMComputeWriteMask(handle) == 5 && fake.count[15] == 1 && ordered());
    die();
}

// A renderer without op 66 keeps the calls of today.
static void creationsInOrder(void)
{
    start(kAll);
    CHECK(RNMAsyncSupported());
    const uint64_t a = RNMCreateCompute(7, "k"), b = RNMCreateRender(7, "v", 8, "f", 80, 0);
    uint32_t width = 0, threads = 0;
    CHECK(a && b && RNMComputeLimits(a, &width, &threads) && width == 4 && threads == 3);
    CHECK(RNMComputeWriteMask(a) == 5 && RNMRenderWriteMasks(b) == 6);
    CHECK(RNMCreateLibraryFromSource("x", 1, 0x30000, true));
    CHECK(fake.count[9] == 1 && fake.count[10] == 1 && fake.count[21] == 1 && !fake.count[66]);
    die();
}

static void *createMany(void *argument)
{
    Creator *c = argument;
    for (unsigned i = 0; i < c->rounds; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "%s%u_%u", i % 11 == 5 ? "bad" : "kernel", c->index, i);
        const uint64_t handle = createChecked((i + c->index) % 5, name);
        if (i % 11 == 5) CHECK(!handle && !strcmp(RNMError(), "no such function"));
        else CHECK(handle);
        if (handle && i % 3 == 0) RNMRelease(handle);
    }
    return NULL;
}

static _Atomic bool answering;
static void *answerNow(void *unused)
{
    while (atomic_load(&answering)) {
        usleep(200);
        pthread_mutex_lock(&fake.heldLock);
        reportHeld();
        pthread_mutex_unlock(&fake.heldLock);
    }
    return unused;
}

// Eight threads creating and submitting, outcomes in whatever order.
static void creationThreads(void)
{
    start(kCompiles);
    fake.autoComplete = true;
    fake.gather = kHeldOutcomes;
    atomic_store(&answering, true);
    pthread_t answerer, thread[8], submitter[2];
    pthread_create(&answerer, NULL, answerNow, NULL);
    Creator creator[8];
    for (unsigned i = 0; i < 8; ++i) {
        creator[i] = (Creator){.index = i, .rounds = 250};
        pthread_create(&thread[i], NULL, createMany, &creator[i]);
    }
    for (int i = 0; i < 2; ++i) pthread_create(&submitter[i], NULL, submitMany, (void *)(uintptr_t)(i + 1));
    for (unsigned i = 0; i < 8; ++i) pthread_join(thread[i], NULL);
    for (int i = 0; i < 2; ++i) pthread_join(submitter[i], NULL);
    atomic_store(&answering, false);
    pthread_join(answerer, NULL);
    AWAIT(outcomes() == 2 * kEach);
    CHECK(fake.created == 8 * 250 && fake.creation == 8 * 250 && ordered() && !total(&seen.closed));
    die();
}

// A ring that stays full sends a creation through the socket, with a reply that
// says nothing: the outcome is still the event.
static void creationRingFull(void)
{
    start(kCompiles);
    fake.autoComplete = true;
    fake.stallMS = 700;
    size_t length = 8u << 20;
    char *source = calloc(1, length);
    memset(source, 'x', length);
    for (int i = 1; i <= 31; ++i) CHECK(submit((uint8_t)i, 1 << 20) == (uint64_t)i);
    CHECK(RNMCreateLibraryFromSource(source, length, 0x30000, true));
    CHECK(fake.socketCreations == 1 && fake.replied[66] == 1);
    // And through the ring, the largest source there is.
    CHECK(RNMCreateLibraryFromSource(source, length, 0x30000, true) && fake.posted[66] == 1);
    AWAIT(outcomes() == 31);
    free(source);
    CHECK(ordered());
    die();
}

static void creationDeath(void)
{
    start(kCompiles);
    fake.keepCreations = true;
    Creator creator[8] = {0};
    pthread_t thread[8];
    for (unsigned i = 0; i < 8; ++i) {
        creator[i] = (Creator){.kind = i % 5, .index = i};
        pthread_create(&thread[i], NULL, createOne, &creator[i]);
    }
    AWAIT(fake.created == 8);
    die();
    for (unsigned i = 0; i < 8; ++i) {
        pthread_join(thread[i], NULL);
        CHECK(!creator[i].handle && !strcmp(creator[i].reason, "Native GPU session interrupted"));
    }
    CHECK(!RNMCreateCompute(7, "late") && !RNMConnected());
}

static void *createUntilDead(void *unused)
{
    for (unsigned i = 0; createChecked(i % 5, "kernel"); ++i) {}
    return unused;
}

static void creationDeathUnderLoad(void)
{
    start(kCompiles);
    fake.gather = 3;
    pthread_t thread[8];
    for (int i = 0; i < 8; ++i) pthread_create(&thread[i], NULL, createUntilDead, NULL);
    AWAIT(fake.created > 500);
    die();
    for (int i = 0; i < 8; ++i) pthread_join(thread[i], NULL);
    AWAIT(total(&seen.closed));
}

static void malformedCreation(void)
{
    start(kCompiles);
    fake.keepCreations = true;
    Creator creator = {.kind = 0, .index = 1};
    pthread_t thread;
    pthread_create(&thread, NULL, createOne, &creator);
    AWAIT(fake.created == 1);
    Event event = {kEventMagic, kCreated, 1, 200, 0, 16};
    switch (malformedCase) {
    case 0: event.serial = 2; break;                    // never issued
    case 1: event.serial = 0; break;
    case 2: event.length = 8; break;                    // not what a compute pipeline answers
    case 3: event.value = 0; event.length = 1024; break;
    default: break;
    }
    static const uint8_t payload[1024];
    CHECK(writeAll(fake.events, &event, sizeof(event)));
    CHECK(writeAll(fake.events, payload, (size_t)event.length));
    pthread_join(thread, NULL);
    CHECK(!creator.handle && !strcmp(creator.reason, "Native GPU session interrupted"));
    AWAIT(total(&seen.closed));
    CHECK(!RNMConnected());
    die();
}

static int run(const char *name, void (*scenario)(void))
{
    fflush(NULL);
    pid_t child = fork();
    if (!child) {
        alarm(40);
        scenario();
        fflush(NULL);
        _exit(0);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "FAILED %s (status 0x%x)\n", name, status);
        return 1;
    }
    return 0;
}

int main(void)
{
    static const struct { const char *name; void (*scenario)(void); } all[] = {
        {"legacy", legacy}, {"async disabled", asyncDisabled}, {"events declined", eventsDeclined},
        {"share disabled", shareDisabled}, {"share declined", shareDeclined}, {"objects", objects},
        {"block delivery", delivery}, {"submissions", submissions}, {"threads", threads},
        {"ring full", ringFull}, {"renderer death", death}, {"death under load", deathUnderLoad},
        {"twins not asked for", twinsNotAsked},
        {"twins", twins}, {"twins off", twinsOff}, {"twins not offered", twinsNotOffered},
        {"creations", creations}, {"creations in order", creationsInOrder},
        {"creation threads", creationThreads}, {"creation through a full ring", creationRingFull},
        {"death while creating", creationDeath}, {"death under creations", creationDeathUnderLoad},
    };
    int failures = 0, count = (int)(sizeof(all) / sizeof(*all));
    for (int i = 0; i < count; ++i) failures += run(all[i].name, all[i].scenario);
    for (malformedCase = 0; malformedCase < 12; ++malformedCase, ++count)
        failures += run("malformed events", malformed);
    for (malformedCase = 0; malformedCase < 4; ++malformedCase, ++count)
        failures += run("malformed creation", malformedCreation);
    printf("transport: %d of %d scenarios passed\n", count - failures, count);
    return failures != 0;
}

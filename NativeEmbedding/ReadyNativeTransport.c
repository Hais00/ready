// SPDX-License-Identifier: GPL-3.0-only
// One private socket supplied by ReadySessionHost, or the renderer's library in
// this process. The renderer is not addressable through a path or network service.
// Handles are session-local.
#include "ReadyNativeTransport.h"
#include "ReadyNativeLocal.h"
#include "ReadyNativeShare.h"
#include "ReadyNativeTrack.h"
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/un.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#define RNP_COMPONENT "transport"
#include "ReadyNativeProfile.h"

enum { kWire = 0x314d4e52, kBulk = 64u << 20 };
enum { kDevice=1, kLibrary, kBuffer, kWrite, kRead, kTexture, kWriteTexture,
       kReadTexture, kCompute, kRender, kRelease, kSubmit, kFunctions, kLimits, kWriteMask, kRoute, kPresent, kPacket, kSampler, kRenderEx, kSource, kTextureCaps, kSpecialize, kArgument,
       kHeap, kHeapQuery, kHeapBuffer, kHeapTexture, kHeapAliasTexture=53, kRenderMasks=54, kReadDirty=55,
       kEventSetup=59, kShareSetup=60, kPresentAsync=65, kCreateAsync=66, kTwin=67, kRefresh=68 };
typedef struct { uint32_t magic, op; uint64_t bytes, args[8]; } Request;
typedef struct { uint32_t magic, status; uint64_t value, bytes; } Reply;

// The socket orders both ring notifications and ordinary requests. Positions
// are monotonic byte counts. Keep shared cursors on separate cache lines.
enum { kRingSetup = 57, kRingMagic = 0x31524e52, kRingSize = 32u << 20, kRingPrefix = 128 };
#define kCapabilityMagic UINT64_C(0x524e4d0000000000)
#define kRingCapability UINT64_C(1)
#define kDeferredCapability UINT64_C(2)
#define kAsyncCapability UINT64_C(4)
#define kShareCapability UINT64_C(8)
#define kCreateCapability UINT64_C(16)
#define kHeapRoomCapability UINT64_C(32)
#define kTwinCapability UINT64_C(64)
// A full ring drains far sooner than a socket round trip behind it would.
enum { kRingWaitUS = 250000 };
typedef struct { uint32_t magic, posted; uint64_t bytes; } RingNotice;
typedef struct {
    _Atomic uint64_t consumed;
    uint8_t pad[56];
    _Atomic uint64_t produced;
    uint8_t pad2[56];
    uint8_t data[];
} RingMemory;
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2 && offsetof(RingMemory,data) == kRingPrefix &&
    offsetof(RingMemory,produced) == 64 && sizeof(RingNotice) == 16, "shared ring ABI");
typedef struct {
    uint64_t registry, memory;
    uint32_t threads, subgroup;
    char name[256];
} Info;

_Static_assert(sizeof(Request) == 80 && sizeof(Reply) == 24 && sizeof(RNMCommand) == 88, "wire format");
static _Atomic int channel = -1;
static Info device;
static uint64_t route;
static bool deferredSupported, heapRoomSupported;
static RingMemory *ring;
static uint64_t produced;
static pthread_mutex_t sendLock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t issuedReplies;
static pthread_mutex_t replyLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t replyReady = PTHREAD_COND_INITIALIZER;
static uint64_t replyTurn;
static size_t activeExchanges;
static _Thread_local char message[1024];

// The renderer of this process. The choice is made once: a session that failed to
// open or was closed never becomes one over the socket.
enum { kUnselected, kWireBackend, kLocalOpening, kLocalReady, kLocalClosed };
static _Atomic unsigned backend = kUnselected;
static RNMLocalRenderer local;          // Written before kLocalReady.
static _Atomic unsigned localCalls;     // Calls into it that are running.
static pthread_mutex_t localPostLock = PTHREAD_MUTEX_INITIALIZER;   // Numbers and order of posts.
static pthread_mutex_t localEventLock = PTHREAD_MUTEX_INITIALIZER;  // The three below.
static uint64_t localCompletedSerial, localPresentedTicket;
static _Atomic bool localLost;
static _Thread_local bool inLocalEvent;

// Set during negotiation, before the channel is published.
static bool asynchronousSession, sharingSession, creationSession, twinSession;
// Written under sendLock. The reader bounds every event by them.
static _Atomic uint64_t issuedSerial, issuedTicket, issuedCreation;
static int eventSocket = -1, eventWake[2] = {-1, -1};
static dispatch_semaphore_t readerStart;
static RNMEvents handlers;
static void *handlerContext;
static atomic_bool handlersInstalled;

// A thread waiting for the outcome of its op 66, on its own stack. It is listed
// from before the send until the reader has answered it.
typedef struct Creation {
    struct Creation *next;
    uint64_t number, handle, answer[2];
    uint32_t op;
    bool done;
    pthread_cond_t ready;
    char reason[1024];
} Creation;
static pthread_mutex_t creationLock = PTHREAD_MUTEX_INITIALIZER;
static Creation *creations;

// A number assigned in wire order. It stays zero when nothing was sent.
typedef struct { _Atomic uint64_t *issued; unsigned argument; uint64_t number; Creation *waiter; } Sequence;

static bool fail(const char *error)
{
    snprintf(message, sizeof(message), "%s", error);
    return false;
}

static void listCreation(Creation *creation)
{
    pthread_mutex_lock(&creationLock);
    creation->next = creations;
    creations = creation;
    pthread_mutex_unlock(&creationLock);
}

// The link that holds the request, or the one at the end. creationLock is held.
static Creation **findCreation(uint64_t number)
{
    Creation **at = &creations;
    while (*at && (*at)->number != number) at = &(*at)->next;
    return at;
}

// Unlinks and wakes. creationLock is held, so the waiter cannot leave yet.
static void answerCreation(Creation **at)
{
    Creation *creation = *at;
    *at = creation->next;
    creation->done = true;
    pthread_cond_signal(&creation->ready);
}

static bool transfer(int fd, void *memory, size_t count, bool writing)
{
    uint8_t *p = memory;
    while (count) {
        ssize_t n = writing ? send(fd, p, count, 0) : recv(fd, p, count, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        count -= (size_t)n;
    }
    return true;
}

static void unmapRing(void)
{
    if (ring) {
        munmap(ring, kRingPrefix + kRingSize);
        ring = NULL;
    }
}

static int retainChannel(void)
{
    pthread_mutex_lock(&replyLock);
    int fd = atomic_load(&channel);
    if (fd >= 0) ++activeExchanges;
    pthread_mutex_unlock(&replyLock);
    return fd;
}

static bool waitReplyTurn(int fd, uint64_t ticket)
{
    pthread_mutex_lock(&replyLock);
    while (atomic_load(&channel) == fd && replyTurn != ticket)
        pthread_cond_wait(&replyReady, &replyLock);
    bool live = atomic_load(&channel) == fd;
    pthread_mutex_unlock(&replyLock);
    return live;
}

static void finishExchange(int fd, bool broken, bool replied)
{
    pthread_mutex_lock(&replyLock);
    bool stopped = broken && atomic_load(&channel) == fd;
    if (stopped) {
        atomic_store(&channel, -1);
        shutdown(fd, SHUT_RDWR);
        // Wake the reader without discarding events it has not read yet.
        if (asynchronousSession) (void)write(eventWake[1], "", 1);
    }
    if (replied && !broken) ++replyTurn;
    if (stopped || replied) pthread_cond_broadcast(&replyReady);
    if (--activeExchanges == 0 && atomic_load(&channel) < 0) close(fd);
    pthread_mutex_unlock(&replyLock);
    if (stopped) {
        pthread_mutex_lock(&sendLock);
        unmapRing();
        pthread_mutex_unlock(&sendLock);
    }
}

static void ringCopy(uint64_t position, const void *input, size_t bytes)
{
    if (!bytes) return;
    size_t index = (size_t)position & (kRingSize - 1);
    size_t first = kRingSize - index;
    if (first > bytes) first = bytes;
    memcpy(ring->data + index, input, first);
    if (first < bytes) memcpy(ring->data, (const uint8_t *)input + first, bytes - first);
}

static bool ringFits(uint64_t bytes)
{
    if (!ring || bytes > kRingSize || bytes > UINT64_MAX - produced) return false;
    uint64_t consumed = atomic_load_explicit(&ring->consumed, memory_order_acquire);
    return consumed <= produced && produced - consumed <= kRingSize - bytes;
}

// The renderer frees space as it takes records, so a full ring only means
// waiting. The caller holds sendLock: wire order is submission order.
static bool awaitRing(int fd, uint64_t bytes)
{
    if (!ring || bytes > kRingSize) return false;
    for (unsigned waited = 0, delay = 20; waited < kRingWaitUS; waited += delay) {
        if (atomic_load(&channel) != fd) return false;
        usleep(delay);
        if (ringFits(bytes)) return true;
        if (delay < 1000) delay *= 2;
    }
    return false;
}

static bool sendRing(int fd, Request req, const void *input, size_t size, const void *tail,
                     size_t extra, bool posted)
{
    const size_t total = sizeof(req) + size + extra;
    ringCopy(produced, &req, sizeof(req));
    ringCopy(produced + sizeof(req), input, size);
    ringCopy(produced + sizeof(req) + size, tail, extra);
    produced += total;
    atomic_store_explicit(&ring->produced, produced, memory_order_release);
    RingNotice notice = {.magic=kRingMagic, .posted=posted, .bytes=total};
    return transfer(fd, &notice, sizeof(notice), true);
}

static bool receiveReply(int fd, void *output, size_t capacity, uint64_t *value, size_t *written,
                         bool *broken)
{
    Reply reply;
    if (!transfer(fd, &reply, sizeof(reply), false) || reply.magic != kWire || reply.status > 1)
        goto interrupted;
    if (reply.status) {
        if (!reply.bytes || reply.bytes >= sizeof(message) ||
            !transfer(fd, message, reply.bytes, false)) goto interrupted;
        message[reply.bytes] = 0;
        return false;
    }
    if (reply.bytes > capacity || (!written && reply.bytes != capacity)) goto interrupted;
    // The kernel writes the caller's memory, which may be a tracked buffer.
    const size_t pinned = twinSession ? (size_t)reply.bytes : 0;
    if (pinned) RNTPin(output, pinned);
    const bool received = transfer(fd, output, reply.bytes, false);
    if (pinned) RNTUnpin(output, pinned);
    if (!received) goto interrupted;
    if (written) *written = (size_t)reply.bytes;
    if (value) *value = reply.value;
    return true;
interrupted:
    *broken = true;
    return fail("Native GPU session interrupted");
}

static bool sendSocket(int fd, Request req, const void *input, size_t size, const void *tail, size_t extra)
{
    return transfer(fd, &req, sizeof(req), true) && transfer(fd, (void *)input, size, true) &&
        transfer(fd, (void *)tail, extra, true);
}

// ---- In process -----------------------------------------------------------

static bool localReady(void)
{
    return atomic_load(&backend) == kLocalReady && !atomic_load(&localLost);
}

// Between these the renderer's table is usable: uninstall waits for it.
static bool enterLocal(void)
{
    // An event runs on a thread the renderer needs to answer anything.
    if (inLocalEvent) return fail("Metal request from inside a renderer event");
    atomic_fetch_add(&localCalls, 1);
    if (localReady()) return true;
    atomic_fetch_sub(&localCalls, 1);
    return fail("Native GPU session unavailable");
}

static void leaveLocal(void) { atomic_fetch_sub(&localCalls, 1); }

static bool askLocal(const Request *req, const RNMLocalPiece pieces[2], void *output, size_t capacity,
                     uint64_t *value, size_t *written)
{
    if (!enterLocal()) return false;
    const uint64_t start = RNPNow();
    uint64_t result = 0;
    size_t received = 0;
    const bool ok = !local.ask(local.session,req->op,req->args,pieces,output,capacity,&result,&received,message);
    leaveLocal();
    if (start) RNPRecord(20,start,RNPNow(),req->op,req->bytes,1,0);
    if (!ok) return false;
    if (received > capacity || (!written && received != capacity)) return fail("Invalid Metal reply length");
    if (written) *written = received;
    if (value) *value = result;
    return true;
}

// The number is given under the lock that orders the posts, so both have one
// order. It is published first: the event may overtake this thread. The renderer
// gives lent pieces back, accepted or not. The caller has entered.
static bool postEntered(Request *req, const RNMLocalPiece pieces[2], Sequence *sequence)
{
    const uint64_t start = RNPNow();
    pthread_mutex_lock(&localPostLock);
    const uint64_t locked = start ? RNPNow() : 0;
    if (atomic_load(&localLost)) {
        // No number is given after the end: nobody would answer it.
        pthread_mutex_unlock(&localPostLock);
        for (unsigned i = 0; i < 2; ++i)
            if (pieces[i].release) pieces[i].release(pieces[i].owner);
        return fail("Native GPU session unavailable");
    }
    if (sequence) {
        sequence->number = atomic_load(sequence->issued) + 1;
        req->args[sequence->argument] = sequence->number;
        atomic_store(sequence->issued, sequence->number);
    }
    const bool ok = !local.post(local.session,req->op,req->args,pieces,message);
    if (!ok && sequence) {
        // It was not queued, so no event may be expected for it.
        atomic_store(sequence->issued, sequence->number - 1);
        sequence->number = 0;
    }
    pthread_mutex_unlock(&localPostLock);
    if (start && locked) RNPRecord(20,start,RNPNow(),req->op,req->bytes,2,locked - start);
    return ok;
}

static bool postLocal(Request *req, const RNMLocalPiece pieces[2], Sequence *sequence)
{
    if (!enterLocal()) return false;
    const bool ok = postEntered(req,pieces,sequence);
    leaveLocal();
    return ok;
}

static bool exchangeSequenced(Request req, const void *input, size_t size, const void *tail, size_t extra,
                              void *output, size_t capacity, uint64_t *value, size_t *written,
                              Sequence *sequence, bool unanswered)
{
    req.magic = kWire;
    const size_t limit = req.op == kLibrary ? (256u << 20) : kBulk;
    if (size > limit || extra > limit - size || (size && !input) || (extra && !tail) ||
        (capacity && !output) || capacity > kBulk) return fail("Invalid Metal transfer size");
    req.bytes = size + extra;
    const bool frame = asynchronousSession && (req.op == kWriteTexture || req.op == kPresentAsync ||
                                               req.op == kCreateAsync || req.op == kRefresh ||
                                               (req.op == kSubmit && req.args[1] == 2));
    const bool postable = frame || (unanswered && asynchronousSession) || req.op == kWrite || req.op == 56 ||
                          req.op == kRelease || (req.op == kSubmit && req.args[1] == 1);
    if (atomic_load(&backend) >= kLocalOpening) {
        const RNMLocalPiece pieces[2] = {{.bytes=input,.length=size},{.bytes=tail,.length=extra}};
        return postable ? postLocal(&req,pieces,sequence) : askLocal(&req,pieces,output,capacity,value,written);
    }
    uint64_t start = RNPNow();
    pthread_mutex_lock(&sendLock);
    uint64_t locked = start ? RNPNow() : 0;
    int fd = retainChannel();
    if (fd < 0) {
        pthread_mutex_unlock(&sendLock);
        return fail("Native GPU session unavailable");
    }
    bool shared = ringFits(sizeof(req) + req.bytes) || (frame && awaitRing(fd, sizeof(req) + req.bytes));
    bool posted = shared && postable;
    if (sequence) {
        // Published before sending: the event may overtake this thread.
        sequence->number = atomic_load(sequence->issued) + 1;
        req.args[sequence->argument] = sequence->number;
        atomic_store(sequence->issued, sequence->number);
        if (sequence->waiter) {
            sequence->waiter->number = sequence->number;
            listCreation(sequence->waiter);
        }
    }
    bool sent = shared ? sendRing(fd,req,input,size,tail,extra,posted)
                       : sendSocket(fd,req,input,size,tail,extra);
    uint64_t ticket = sent && !posted ? issuedReplies++ : 0;
    if (!sent && sequence) {
        // The renderer never saw it, so no event may be expected for it.
        atomic_store(sequence->issued, sequence->number - 1);
        if (sequence->waiter) {
            pthread_mutex_lock(&creationLock);
            Creation **at = findCreation(sequence->number);
            if (*at) *at = (*at)->next;
            pthread_mutex_unlock(&creationLock);
        }
        sequence->number = 0;
    }
    pthread_mutex_unlock(&sendLock);

    // Keep writes serialized on the stream. Replies follow the same order,
    // but their reader must run while other callers are blocked in send().
    bool broken = !sent;
    bool replied = sent && !posted && waitReplyTurn(fd,ticket);
    bool ok = sent && (posted || (replied && receiveReply(fd,output,capacity,value,written,&broken)));
    finishExchange(fd,broken,replied);
    if (start && locked) RNPRecord(20,start,RNPNow(),req.op,req.bytes,posted ? 2 : shared,locked-start);
    return broken || (sent && !posted && !replied) ? fail("Native GPU session interrupted") : ok;
}

static bool exchange(Request req, const void *input, size_t size, const void *tail, size_t extra,
                     void *output, size_t capacity, uint64_t *value, size_t *written)
{
    return exchangeSequenced(req,input,size,tail,extra,output,capacity,value,written,NULL,false);
}

static bool bootstrapExchange(int fd, Request req, void *output, size_t size, uint64_t *value)
{
    req.magic = kWire;
    bool broken = false;
    return sendSocket(fd,req,NULL,0,NULL,0) && receiveReply(fd,output,size,value,NULL,&broken);
}

// One status byte with at most one descriptor. A clean refusal leaves
// *descriptor at -1. False means the stream can no longer be trusted.
static bool requestDescriptor(int fd, uint32_t op, int *descriptor)
{
    *descriptor = -1;
    Request req = {.magic=kWire, .op=op};
    if (!sendSocket(fd,req,NULL,0,NULL,0)) return false;
    uint8_t ready = 0;
    struct iovec data = {.iov_base=&ready,.iov_len=1};
    union { struct cmsghdr align; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_iov=&data,.msg_iovlen=1,.msg_control=control.bytes,
                        .msg_controllen=sizeof(control.bytes)};
    ssize_t got;
    do { got = recvmsg(fd,&msg,0); } while (got < 0 && errno == EINTR);
    if (got != 1) return false;
    int received = -1;
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len == CMSG_LEN(sizeof(int))) memcpy(&received,CMSG_DATA(cmsg),sizeof(received));
    if (received < 0) return ready == 0 && !(msg.msg_flags & MSG_CTRUNC) && !cmsg;
    if (ready == 1 && !(msg.msg_flags & MSG_CTRUNC) && fcntl(received,F_SETFD,FD_CLOEXEC) == 0)
        *descriptor = received;
    else close(received);
    return true;
}

// The descriptor is created by the renderer. Darwin POSIX shared memory
// permits only the initial ftruncate, so the guest cannot shrink this object.
static bool setupRing(int fd)
{
    int memory;
    if (!requestDescriptor(fd,kRingSetup,&memory)) return false;
    if (memory < 0) return true;
    void *mapping = mmap(NULL,kRingPrefix + kRingSize,PROT_READ | PROT_WRITE,MAP_SHARED,memory,0);
    if (mapping != MAP_FAILED) {
        ring = mapping;
        produced = 0;
    }
    close(memory);
    return true;
}

// Events: the renderer's only way to report asynchronous work.
enum { kEventMagic = 0x31454e52, kEventPacketLimit = 16u << 20, kEventBuffer = 64u << 10 };
enum { kCompleted = 1, kFailed, kPacketEvent, kPresentFailed, kUnshared, kCreated, kWritten };
enum { kEventDeliveryRow = 28 };
typedef struct { uint32_t magic, kind; uint64_t serial, value, extra, length; } Event;
_Static_assert(sizeof(Event) == 40, "event wire format");
typedef struct { size_t head, tail; uint8_t bytes[kEventBuffer]; } EventStream;

static ssize_t eventReceive(void *memory, size_t count)
{
    for (;;) {
        ssize_t got = recv(eventSocket,memory,count,MSG_DONTWAIT);
        if (got >= 0) return got;
        if (errno == EINTR) continue;
        // Once the session is gone, end after what has already arrived.
        if (errno != EAGAIN || atomic_load(&channel) < 0) return -1;
        struct pollfd waits[2] = {{.fd=eventSocket,.events=POLLIN},{.fd=eventWake[0],.events=POLLIN}};
        if (poll(waits,2,-1) < 0 && errno != EINTR) return -1;
    }
}

// Several small records cost one call. A large payload goes straight to its block.
static bool eventRead(EventStream *stream, void *memory, size_t count)
{
    uint8_t *out = memory;
    while (count) {
        size_t have = stream->tail - stream->head;
        if (have) {
            if (have > count) have = count;
            memcpy(out,stream->bytes + stream->head,have);
            stream->head += have;
            out += have;
            count -= have;
            continue;
        }
        const bool direct = count >= sizeof(stream->bytes);
        ssize_t got = eventReceive(direct ? out : stream->bytes, direct ? count : sizeof(stream->bytes));
        if (got <= 0) return false;
        if (direct) {
            out += got;
            count -= (size_t)got;
        } else {
            stream->head = 0;
            stream->tail = (size_t)got;
        }
    }
    return true;
}

// Takes ownership of packet.
static void deliver(uint32_t kind, uint64_t serial, uint64_t value, void *packet, size_t length,
                    const char *error)
{
    const bool installed = atomic_load(&handlersInstalled);
    uint64_t start = RNPNow();
    if (kind == kCompleted || kind == kFailed) {
        if (installed && handlers.completed) handlers.completed(handlerContext,serial,error,value);
    } else if (kind == kPacketEvent || kind == kPresentFailed) {
        if (installed && handlers.packet)
            handlers.packet(handlerContext,serial,packet,packet ? length : 0,value,error);
        else free(packet);
    }
    if (start) RNPRecord(kEventDeliveryRow,start,RNPNow(),kind,serial,value,length);
}

// Outcomes of op 66 come in any order, each once, to the thread that asked.
static bool readCreation(EventStream *stream, const Event *event)
{
    if (!creationSession || !event->serial) return false;
    pthread_mutex_lock(&creationLock);
    const Creation *asked = *findCreation(event->serial);
    const uint32_t op = asked ? asked->op : 0;
    pthread_mutex_unlock(&creationLock);
    if (!op) return false;
    uint64_t start = RNPNow();
    // Read aside: the waiter's memory is touched only under the lock.
    uint64_t answer[2] = {0};
    char reason[1024];
    reason[0] = 0;
    if (event->value) {
        const size_t expected = op == kCompute ? sizeof(answer) : op == kSource ? 0 : sizeof(*answer);
        if (event->length != expected || !eventRead(stream,answer,expected)) return false;
    } else {
        if (event->length >= sizeof(reason) || !eventRead(stream,reason,(size_t)event->length)) return false;
        reason[event->length] = 0;
    }
    pthread_mutex_lock(&creationLock);
    Creation **at = findCreation(event->serial);
    if (*at) {
        (*at)->handle = event->value;
        memcpy((*at)->answer,answer,sizeof(answer));
        memcpy((*at)->reason,reason,sizeof(reason));
        answerCreation(at);
    }
    pthread_mutex_unlock(&creationLock);
    if (start) RNPRecord(kEventDeliveryRow,start,RNPNow(),kCreated,event->serial,event->value,event->length);
    return true;
}

// One record. False ends the session: the stream closed or broke a rule.
static bool readEvent(EventStream *stream, uint64_t *completed, uint64_t *presented)
{
    Event event;
    if (!eventRead(stream,&event,sizeof(event)) || event.magic != kEventMagic || event.extra) return false;
    if (event.kind == kUnshared) {
        if (!sharingSession || !event.serial || event.length) return false;
        uint64_t start = RNPNow();
        if (atomic_load(&handlersInstalled) && handlers.unshared) handlers.unshared(handlerContext,event.serial);
        RNSForget(event.serial);
        if (start) RNPRecord(kEventDeliveryRow,start,RNPNow(),event.kind,event.serial,0,0);
        return true;
    }
    if (event.kind == kCreated) return readCreation(stream,&event);
    if (event.kind == kWritten) {
        uint64_t length;
        if (!twinSession || !event.serial || event.length != sizeof(length) ||
            !eventRead(stream,&length,sizeof(length))) return false;
        if (atomic_load(&handlersInstalled) && handlers.written)
            handlers.written(handlerContext,event.serial,event.value,length);
        return true;
    }
    if (event.kind == kCompleted || event.kind == kFailed) {
        if (event.serial != *completed + 1 || event.serial > atomic_load(&issuedSerial)) return false;
    } else if (event.kind == kPacketEvent || event.kind == kPresentFailed) {
        if (event.serial != *presented + 1 || event.serial > atomic_load(&issuedTicket)) return false;
    } else return false;

    char reason[1024];
    const char *error = NULL;
    uint8_t *packet = NULL;
    if (event.kind == kPacketEvent) {
        if (!event.length || event.length > kEventPacketLimit) return false;
        packet = malloc((size_t)event.length);
        if (!packet || !eventRead(stream,packet,(size_t)event.length)) {
            free(packet);
            return false;
        }
    } else if (event.kind == kCompleted) {
        if (event.length) return false;
    } else {
        if (event.length >= sizeof(reason) || !eventRead(stream,reason,(size_t)event.length)) return false;
        reason[event.length] = 0;
        error = event.length ? reason : "Native GPU work failed";
    }
    if (event.kind == kCompleted || event.kind == kFailed) *completed = event.serial;
    else *presented = event.serial;
    deliver(event.kind,event.serial,event.value,packet,(size_t)event.length,error);
    return true;
}

static void *readEvents(void *unused)
{
    (void)unused;
    pthread_setname_np("app.ready.native.events");
    dispatch_semaphore_wait(readerStart,DISPATCH_TIME_FOREVER);
    if (eventSocket < 0) return NULL;   // Negotiation did not get that far.
    EventStream stream;
    stream.head = stream.tail = 0;
    uint64_t completed = 0, presented = 0;
    while (readEvent(&stream,&completed,&presented)) {}

    int fd = retainChannel();
    if (fd >= 0) finishExchange(fd,true,false);
    // A sender that already holds a number has finished, or taken it back,
    // once the lock is ours. No later one can get a number.
    pthread_mutex_lock(&sendLock);
    const uint64_t serials = atomic_load(&issuedSerial), tickets = atomic_load(&issuedTicket);
    pthread_mutex_unlock(&sendLock);
    static const char gone[] = "Native GPU session interrupted";
    while (completed < serials) deliver(kFailed,++completed,0,NULL,0,gone);
    while (presented < tickets) deliver(kPresentFailed,++presented,0,NULL,0,gone);
    pthread_mutex_lock(&creationLock);
    while (creations) {
        creations->handle = 0;
        snprintf(creations->reason,sizeof(creations->reason),"%s",gone);
        answerCreation(&creations);
    }
    pthread_mutex_unlock(&creationLock);
    if (atomic_load(&handlersInstalled) && handlers.closed) handlers.closed(handlerContext);
    close(eventSocket);
    return NULL;
}

// Everything that can fail here fails before the renderer is asked to switch.
static bool startReader(void)
{
    if (pipe(eventWake)) return false;
    pthread_attr_t attributes;
    pthread_t thread;
    readerStart = dispatch_semaphore_create(0);
    bool ok = fcntl(eventWake[0],F_SETFD,FD_CLOEXEC) == 0 && fcntl(eventWake[1],F_SETFD,FD_CLOEXEC) == 0 &&
        readerStart && !pthread_attr_init(&attributes);
    if (ok) {
        pthread_attr_setdetachstate(&attributes,PTHREAD_CREATE_DETACHED);
        pthread_attr_set_qos_class_np(&attributes,QOS_CLASS_USER_INTERACTIVE,0);
        ok = !pthread_create(&thread,&attributes,readEvents,NULL);
        pthread_attr_destroy(&attributes);
    }
    if (!ok) {
        close(eventWake[0]);
        close(eventWake[1]);
    }
    return ok;
}

static bool enabled(const char *name)
{
    const char *setting = getenv(name);
    return !setting || strcmp(setting,"0");
}

// The optional upgrades of a ring session. A refusal keeps the session as it
// was before the step, false only reports a broken channel.
static bool negotiate(int fd, uint64_t capabilities)
{
    if (!ring || (capabilities & ~UINT64_C(0xff)) != kCapabilityMagic || !(capabilities & kAsyncCapability) ||
        !enabled("READY_NATIVE_ASYNC") || !startReader()) return true;
    int events = -1;
    bool ok = requestDescriptor(fd,kEventSetup,&events);
    if (ok && events >= 0 && (capabilities & kShareCapability) && enabled("READY_NATIVE_SHARE")) {
        char name[128];
        uint64_t nonce, connected = 0;
        if (RNSPrepare(name,&nonce)) {
            const size_t length = strlen(name);
            Request req = {.magic=kWire, .op=kShareSetup, .bytes=length, .args={nonce}};
            bool broken = !sendSocket(fd,req,name,length,NULL,0);
            sharingSession = !broken && receiveReply(fd,NULL,0,&connected,NULL,&broken) && connected == 1;
            if (!sharingSession) RNSClose();
            ok = !broken;
        }
    }
    if (ok && events >= 0) {
        asynchronousSession = true;
        creationSession = (capabilities & kCreateCapability) != 0;
        eventSocket = events;
    } else if (events >= 0) close(events);
    // The reader starts once the channel is published, or ends at once.
    if (!asynchronousSession) dispatch_semaphore_signal(readerStart);
    return ok;
}

static bool wantsTwins(void)
{
    // Only on request: what a shader writes through an address stays in the twin.
    return getenv("READY_NATIVE_TWIN") && enabled("READY_NATIVE_TWIN");
}

static bool connectLocked(void)
{
    if (atomic_load(&channel) >= 0) return true;
    if (atomic_load(&backend) != kUnselected) return false;
    const char *entry = getenv("READY_NATIVE_GPU_FD");
    if (!entry || strcmp(entry, "3")) return false;
    atomic_store(&backend, kWireBackend);
    unsetenv("READY_NATIVE_GPU_FD");
    struct sockaddr_un address = {0};
    socklen_t len = sizeof(address);
    int kind = 0, on = 1;
    socklen_t kindLen = sizeof(kind);
    if (getpeername(3, (struct sockaddr *)&address, &len) || address.sun_family != AF_UNIX ||
        getsockopt(3, SOL_SOCKET, SO_TYPE, &kind, &kindLen) || kind != SOCK_STREAM) return false;
    if (fcntl(3, F_SETFD, FD_CLOEXEC) < 0) { close(3); return false; }
    int fd = fcntl(3, F_DUPFD_CLOEXEC, 4);
    close(3);
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) { close(fd); return false; }
    struct timeval deadline = {90,0};
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline))) {
        close(fd);
        return false;
    }
    uint64_t caps = 0;
    const char *ringSetting = getenv("READY_NATIVE_RING");
    if (!bootstrapExchange(fd,(Request){.op=kDevice},&device,sizeof(device),&caps) ||
        !bootstrapExchange(fd,(Request){.op=kRoute},NULL,0,&route) || route > 2 ||
        ((caps & ~UINT64_C(0xff)) == kCapabilityMagic && (caps & kRingCapability) &&
         (!ringSetting || strcmp(ringSetting,"0")) && !setupRing(fd)) ||
        !negotiate(fd,caps)) {
        unmapRing();
        close(fd);
        return false;
    }
    device.name[255] = 0;
    twinSession = asynchronousSession && sharingSession && (caps & kTwinCapability) && wantsTwins();
    deferredSupported = (caps & ~UINT64_C(0xff)) == kCapabilityMagic && (caps & kDeferredCapability);
    heapRoomSupported = (caps & ~UINT64_C(0xff)) == kCapabilityMagic && (caps & kHeapRoomCapability);
    atomic_store(&channel, fd);
    if (asynchronousSession) dispatch_semaphore_signal(readerStart);
    uint64_t now = RNPNow();
    if (now) RNPRecord(22,now,now,ring != NULL,asynchronousSession,sharingSession,0);
    return true;
}

// ---- Events in process. Each runs on the renderer's thread that has the news. ----

static void localEnded(void *unused, const char *reason);
static void endOutOfOrder(void *unused)
{
    localEnded(unused,"The Metal renderer answered out of order");
}

// Whether an outcome is the next one. Any other ends the session, as one read from
// a socket does: what it skipped may never come, and whoever waits would wait for
// ever. On a thread of its own, as the renderer may still have to take posts that
// hold the lock this needs. localEventLock is held.
static bool nextOutcome(uint64_t number, uint64_t *last)
{
    if (atomic_load(&localLost)) return false;  // Every number was answered.
    if (number == *last + 1) {
        *last = number;
        return true;
    }
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),NULL,endOutOfOrder);
    return false;
}

static void localCompleted(void *unused, uint64_t serial, const char *error, uint64_t gpuNS)
{
    (void)unused;
    inLocalEvent = true;
    pthread_mutex_lock(&localEventLock);
    if (nextOutcome(serial,&localCompletedSerial))
        deliver(error ? kFailed : kCompleted,serial,gpuNS,NULL,0,error);
    pthread_mutex_unlock(&localEventLock);
    inLocalEvent = false;
}

static void localPacket(void *unused, uint64_t ticket, void *bytes, size_t length, uint64_t gpuNS,
                        const char *error)
{
    (void)unused;
    inLocalEvent = true;
    pthread_mutex_lock(&localEventLock);
    if (nextOutcome(ticket,&localPresentedTicket))
        deliver(bytes ? kPacketEvent : kPresentFailed,ticket,gpuNS,bytes,length,
                bytes ? NULL : error ? error : "Native GPU work failed");
    else free(bytes);
    pthread_mutex_unlock(&localEventLock);
    inLocalEvent = false;
}

static void localWritten(void *unused, uint64_t buffer, uint64_t offset, uint64_t length)
{
    (void)unused;
    inLocalEvent = true;
    if (atomic_load(&handlersInstalled) && handlers.written) handlers.written(handlerContext,buffer,offset,length);
    inLocalEvent = false;
}

static void localShared(void *unused, uint64_t share, void *base, size_t length)
{
    (void)unused;
    // Without it the reply that names the block fails, in adoptBuffer.
    RNSAdopt(share,base,length);
}

static void localUnshared(void *unused, uint64_t share)
{
    (void)unused;
    inLocalEvent = true;
    const uint64_t start = RNPNow();
    // The tracker lets go of the pages, which its owner is about to reuse.
    if (atomic_load(&handlersInstalled) && handlers.unshared) handlers.unshared(handlerContext,share);
    RNSForget(share);
    if (start) RNPRecord(kEventDeliveryRow,start,RNPNow(),kUnshared,share,0,0);
    inLocalEvent = false;
}

static void localEnded(void *unused, const char *reason)
{
    (void)unused;
    inLocalEvent = true;
    // Whoever holds a number has it, or gave it back. No later one can get a number.
    pthread_mutex_lock(&localPostLock);
    const bool first = !atomic_exchange(&localLost, true);
    const uint64_t serials = atomic_load(&issuedSerial), tickets = atomic_load(&issuedTicket);
    pthread_mutex_unlock(&localPostLock);
    pthread_mutex_lock(&localEventLock);
    while (first && localCompletedSerial < serials)
        deliver(kFailed,++localCompletedSerial,0,NULL,0,reason);
    while (first && localPresentedTicket < tickets)
        deliver(kPresentFailed,++localPresentedTicket,0,NULL,0,reason);
    pthread_mutex_unlock(&localEventLock);
    if (first && atomic_load(&handlersInstalled) && handlers.closed) handlers.closed(handlerContext);
    inLocalEvent = false;
}

static bool installLocal(const RNMLocalRenderer *renderer)
{
    unsigned state = kUnselected;
    if (!renderer || !renderer->ask || !renderer->post ||
        (!atomic_compare_exchange_strong(&backend, &state, kLocalOpening) && state != kLocalOpening)) return false;
    const RNMLocalPiece none[2] = {{0}};
    const uint64_t args[8] = {0};
    Info info;
    uint64_t caps = 0, output = 0;
    size_t written = 0, nothing = 0;
    if (renderer->ask(renderer->session,kDevice,args,none,&info,sizeof(info),&caps,&written,message) ||
        written != sizeof(info) || (caps & ~UINT64_C(0xff)) != kCapabilityMagic ||
        !(caps & kAsyncCapability) || !(caps & kShareCapability) ||
        renderer->ask(renderer->session,kRoute,args,none,NULL,0,&output,&nothing,message) || output > 2) {
        atomic_store(&backend, kLocalClosed);
        return false;
    }
    local = *renderer;
    device = info;
    device.name[sizeof(device.name) - 1] = 0;
    route = output;
    // As over a ring, but that a creation needs no event: its thread makes it.
    asynchronousSession = sharingSession = true;
    twinSession = (caps & kTwinCapability) && wantsTwins();
    deferredSupported = (caps & kDeferredCapability) != 0;
    heapRoomSupported = (caps & kHeapRoomCapability) != 0;
    atomic_store(&backend, kLocalReady);
    const uint64_t now = RNPNow();
    if (now) RNPRecord(22,now,now,2,1,1,0);
    return true;
}

static bool uninstallLocal(void *session)
{
    if (inLocalEvent || atomic_load(&backend) != kLocalReady || local.session != session) return false;
    atomic_store(&backend, kLocalClosed);
    // A running call ends by itself: the renderer answers all that is queued.
    while (atomic_load(&localCalls)) usleep(100);
    return true;
}

const ReadyNativeLocalHost *RNMLocalHost(void)
{
    static const RNMLocalEvents events = {NULL,localCompleted,localPacket,localWritten,localShared,localUnshared,
                                          localEnded};
    static const ReadyNativeLocalHost host = {ReadyNativeLocalVersion,sizeof(host),&events,installLocal,
                                              uninstallLocal};
    return &host;
}

bool RNMLocalSelected(void)
{
    const unsigned state = atomic_load(&backend);
    if (state != kUnselected) return state >= kLocalOpening;
    const char *value = getenv("READY_NATIVE_LOCAL");
    return value && !strcmp(value, "1");
}

bool RNMLocalReadTotals(RNMLocalTotals *totals)
{
    if (!totals || !localReady() || !local.totals || !enterLocal()) return false;
    local.totals(local.session,totals);
    leaveLocal();
    return true;
}

// The library checks its own signature and its bundle. Here only what decides
// whether its code may run at all: the file itself, and who can write it.
static bool usableLibrary(const char *path)
{
    char actual[PATH_MAX];
    struct stat file;
    return path && *path == '/' && realpath(path,actual) && !lstat(path,&file) &&
        S_ISREG(file.st_mode) && (file.st_uid == 0 || file.st_uid == geteuid()) && !(file.st_mode & 022);
}

static bool connectLocal(void)
{
    if (localReady()) return true;
    unsigned state = kUnselected;
    // Both routes in one environment is a mistake of whoever wrote it.
    if (getenv("READY_NATIVE_GPU_FD") || !atomic_compare_exchange_strong(&backend, &state, kLocalOpening))
        return fail("Conflicting native GPU routes");
    const char *path = getenv("READY_NATIVE_LOCAL_LIBRARY");
    int (*start)(const ReadyNativeLocalHost *) = NULL;
    void *library = NULL;
    if (!usableLibrary(path)) fail("The local Metal renderer is missing or can be replaced by others");
    else if (!(library = dlopen(path,RTLD_NOW | RTLD_LOCAL | RTLD_FIRST))) fail(dlerror());
    else if (!(start = (int (*)(const ReadyNativeLocalHost *))dlsym(library,"ready_native_local_start")))
        fail("Not a local Metal renderer");
    else if (start(RNMLocalHost())) fail("The local Metal renderer did not start");
    if (localReady()) return true;
    atomic_store(&backend, kLocalClosed);
    fprintf(stderr,"READY_NATIVE_LOCAL refused: %s\n",message);
    return false;
}

bool RNMConnect(void)
{
    pthread_mutex_lock(&sendLock);
    bool ok = RNMLocalSelected() ? connectLocal() : connectLocked();
    pthread_mutex_unlock(&sendLock);
    return ok;
}

bool RNMConnected(void)
{
    return atomic_load(&backend) >= kLocalOpening ? localReady() : atomic_load(&channel) >= 0;
}
const char *RNMError(void) { return message; }
const char *RNMDeviceName(void) { return device.name; }
uint64_t RNMRegistryID(void) { return device.registry; }
uint64_t RNMMemorySize(void) { return device.memory; }
uint32_t RNMMaxThreads(void) { return device.threads; }
uint32_t RNMSubgroupSize(void) { return device.subgroup; }

uint32_t RNMThreadgroupMemoryLength(uint64_t pipeline)
{
    static _Atomic uint32_t limit;
    if (!RNMConnected()) return 0;
    uint32_t known = atomic_load(&limit);
    if (!pipeline && known) return known;
    uint64_t value = 0;
    if (!exchange((Request){.op=47,.args={pipeline}}, NULL,0,NULL,0,NULL,0,&value,NULL) ||
        value > UINT32_MAX) return 0;
    if (!pipeline) atomic_store(&limit, (uint32_t)value);
    return (uint32_t)value;
}

// What an asynchronous session learns at creation, so that asking again costs
// no round trip. Handles are never reused. Sharded open addressing.
enum { kShards = 64, kKnowsAddress = 1, kKnowsResource = 2, kKnowsCompute = 4, kKnowsRender = 8 };
// A handle names one kind of object, so a pipeline reuses the first two words.
typedef struct {
    uint64_t handle;
    union { uint64_t address, limits; };
    union { uint64_t resource, writes; };
    uint8_t *contents;
    uint64_t share;
    uint32_t known;
} Object;
typedef struct { pthread_mutex_t lock; Object *slots; size_t capacity, used; } Shard;
static Shard shards[kShards] = { [0 ... kShards - 1] = {.lock=PTHREAD_MUTEX_INITIALIZER} };

static uint64_t objectHash(uint64_t handle) { return handle * UINT64_C(0x9e3779b97f4a7c15); }
static size_t objectHome(uint64_t handle, size_t capacity) { return (objectHash(handle) >> 16) & (capacity - 1); }

// The slot holding the handle, or the empty one where it belongs.
static size_t objectSlot(const Object *slots, size_t capacity, uint64_t handle)
{
    size_t i = objectHome(handle,capacity);
    while (slots[i].handle && slots[i].handle != handle) i = (i + 1) & (capacity - 1);
    return i;
}

static bool remember(const Object *object)
{
    Shard *shard = &shards[objectHash(object->handle) >> 58];
    pthread_mutex_lock(&shard->lock);
    bool ok = true;
    if (4 * (shard->used + 1) > 3 * shard->capacity) {
        size_t capacity = shard->capacity ? shard->capacity * 2 : 64;
        Object *slots = calloc(capacity,sizeof(*slots));
        if (slots) {
            for (size_t i = 0; i < shard->capacity; ++i)
                if (shard->slots[i].handle)
                    slots[objectSlot(slots,capacity,shard->slots[i].handle)] = shard->slots[i];
            free(shard->slots);
            shard->slots = slots;
            shard->capacity = capacity;
        } else ok = false;
    }
    if (ok) {
        Object *slot = &shard->slots[objectSlot(shard->slots,shard->capacity,object->handle)];
        if (!slot->handle) ++shard->used;
        *slot = *object;
    }
    pthread_mutex_unlock(&shard->lock);
    return ok;
}

static Object recall(uint64_t handle)
{
    Object found = {0};
    Shard *shard = &shards[objectHash(handle) >> 58];
    pthread_mutex_lock(&shard->lock);
    if (handle && shard->capacity) found = shard->slots[objectSlot(shard->slots,shard->capacity,handle)];
    pthread_mutex_unlock(&shard->lock);
    return found;
}

static void forget(uint64_t handle)
{
    Shard *shard = &shards[objectHash(handle) >> 58];
    pthread_mutex_lock(&shard->lock);
    if (shard->capacity) {
        const size_t mask = shard->capacity - 1;
        size_t hole = objectSlot(shard->slots,shard->capacity,handle);
        if (shard->slots[hole].handle) {
            --shard->used;
            // Close the gap so later probes still reach their entries.
            for (size_t i = (hole + 1) & mask; shard->slots[i].handle; i = (i + 1) & mask) {
                size_t home = objectHome(shard->slots[i].handle,shard->capacity);
                if (((i - home) & mask) >= ((i - hole) & mask)) {
                    shard->slots[hole] = shard->slots[i];
                    hole = i;
                }
            }
            shard->slots[hole] = (Object){0};
        }
    }
    pthread_mutex_unlock(&shard->lock);
}

// Answers that are constants of the device. Failures are never stored.
enum { kCacheSlots = 16384, kCacheLimit = 8192, kCacheWords = 9 };
enum { kBufferSizeKey = 1, kTextureSizeKey, kAlignmentKey };
typedef struct { uint64_t key[kCacheWords]; RNMHeapInfo answer; } Cached;
static Cached cache[kCacheSlots];
static size_t cached;
static pthread_mutex_t cacheLock = PTHREAD_MUTEX_INITIALIZER;

// The matching entry or the free one. The limit keeps free entries around.
static Cached *cacheSlot(const uint64_t key[kCacheWords])
{
    uint64_t hash = 0;
    for (unsigned i = 0; i < kCacheWords; ++i) hash = (hash ^ key[i]) * UINT64_C(0x9e3779b97f4a7c15);
    size_t i = (hash >> 32) & (kCacheSlots - 1);
    while (cache[i].key[0] && memcmp(cache[i].key,key,sizeof(cache[i].key))) i = (i + 1) & (kCacheSlots - 1);
    return &cache[i];
}

static bool cacheFind(const uint64_t key[kCacheWords], RNMHeapInfo *answer)
{
    if (!RNMConnected()) return false;
    pthread_mutex_lock(&cacheLock);
    const Cached *slot = cacheSlot(key);
    const bool found = slot->key[0] != 0;
    if (found) *answer = slot->answer;
    pthread_mutex_unlock(&cacheLock);
    return found;
}

static void cacheStore(const uint64_t key[kCacheWords], RNMHeapInfo answer)
{
    pthread_mutex_lock(&cacheLock);
    Cached *slot = cacheSlot(key);
    if (!slot->key[0] && cached < kCacheLimit) {
        memcpy(slot->key,key,sizeof(slot->key));
        slot->answer = answer;
        ++cached;
    }
    pthread_mutex_unlock(&cacheLock);
}

static bool argumentValue(uint64_t object, uint32_t query, uint64_t *value)
{
    return exchange((Request){.op=kArgument, .args={object,query}}, NULL,0,NULL,0,NULL,0,value,NULL);
}

uint64_t RNMResourceID(uint64_t textureOrSampler)
{
    if (RNMAsyncSupported()) {
        const Object object = recall(textureOrSampler);
        if (object.known & kKnowsResource) return object.resource;
    }
    uint64_t value = 0;
    return textureOrSampler && argumentValue(textureOrSampler, 0, &value) ? value : 0;
}

uint64_t RNMBufferGPUAddress(uint64_t buffer)
{
    if (RNMAsyncSupported()) {
        const Object object = recall(buffer);
        if (object.known & kKnowsAddress) return object.address;
    }
    uint64_t value = 0;
    return buffer && argumentValue(buffer, 1, &value) ? value : 0;
}

static uint64_t argumentLimits(void)
{
    // One inherited channel per process. Never publish a failed query as
    // a real tier, or retain it across an unsuccessful connection.
    static _Atomic uint64_t limits = UINT64_MAX;
    if (!RNMConnected()) return UINT32_MAX;
    uint64_t value = atomic_load(&limits);
    if (value == UINT64_MAX) {
        if (!argumentValue(0, 2, &value) || (uint32_t)value > 1 || !(value >> 32))
            return UINT32_MAX;
        atomic_store(&limits, value);
    }
    return value;
}
uint32_t RNMArgumentTier(void) { return (uint32_t)argumentLimits(); }
uint32_t RNMArgumentSamplers(void) { return (uint32_t)(argumentLimits() >> 32); }

// A failed insert only costs the round trips that would answer it anyway.
static void rememberPipeline(uint32_t op, uint64_t handle, const uint64_t answer[2])
{
    if (op == kCompute)
        remember(&(Object){.handle=handle, .limits=answer[0], .writes=answer[1], .known=kKnowsCompute});
    else if (op != kSource)
        remember(&(Object){.handle=handle, .writes=answer[0], .known=kKnowsRender});
}

// A creation that compiles. Where the renderer can, it compiles beside its
// request loop and only the calling thread waits, for the event of op 66.
static uint64_t createCompiled(Request inner, const void *input, size_t size, const void *tail, size_t extra)
{
    if (localReady()) {
        // Compiled beside every queue while this thread waits, with the same answer
        // as the event's.
        uint64_t handle = 0, answer[2] = {0};
        const size_t words = inner.op == kCompute ? 2 : inner.op == kSource ? 0 : 1;
        if (!exchange(inner,input,size,tail,extra,words ? answer : NULL,words * sizeof(*answer),&handle,NULL))
            return 0;
        rememberPipeline(inner.op,handle,answer);
        return handle;
    }
    if (!RNMAsyncSupported() || !creationSession) {
        uint64_t value = 0;
        return exchange(inner,input,size,tail,extra,NULL,0,&value,NULL) ? value : 0;
    }
    // The inner arguments travel in front of the inner payload.
    const size_t head = sizeof(inner.args);
    uint8_t *body = malloc(head + size);
    if (!body) { fail("No memory for a Metal creation"); return 0; }
    memcpy(body,inner.args,head);
    if (size) memcpy(body + head,input,size);
    Creation creation = {.op=inner.op};
    if (pthread_cond_init(&creation.ready,NULL)) { free(body); fail("No memory for a Metal creation"); return 0; }
    Sequence request = {.issued=&issuedCreation, .argument=0, .waiter=&creation};
    exchangeSequenced((Request){.op=kCreateAsync,.args={0,inner.op}},body,head + size,tail,extra,
        NULL,0,NULL,NULL,&request,false);
    free(body);
    // A request that left is answered by its event or by the end of the session.
    if (request.number) {
        pthread_mutex_lock(&creationLock);
        while (!creation.done) pthread_cond_wait(&creation.ready,&creationLock);
        pthread_mutex_unlock(&creationLock);
        if (!creation.handle) fail(creation.reason[0] ? creation.reason : "Native GPU work failed");
    }
    pthread_cond_destroy(&creation.ready);
    if (!creation.handle) return 0;
    rememberPipeline(inner.op,creation.handle,creation.answer);
    return creation.handle;
}

static uint64_t create(Request req, const void *bytes, size_t size)
{
    uint64_t result = 0;
    if (!exchange(req, bytes, size, NULL, 0, NULL, 0, &result, NULL)) return 0;
    return result;
}

// Record a new buffer. A share the client cannot map fails the allocation:
// the renderer would no longer order uploads against the GPU for it.
static uint64_t adoptBuffer(uint64_t handle, uint64_t share, uint64_t offset, uint64_t address, uint64_t length)
{
    if (!handle) return 0;
    Object object = {.handle=handle, .address=address, .known=kKnowsAddress};
    if (share) {
        uint8_t *base = sharingSession ? RNSBlock(share) : NULL;
        const uint64_t mapped = base ? RNSLength(share) : 0;
        if (base && offset <= mapped && length <= mapped - offset) object.contents = base + offset;
        object.share = share;
    }
    if ((!share || object.contents) && remember(&object)) return handle;
    RNMRelease(handle);
    fail("Cannot map shared Metal memory");
    return 0;
}

static void adoptResource(uint64_t handle, uint64_t resource)
{
    // A failed insert only costs the round trip that would answer it anyway.
    if (handle) remember(&(Object){.handle=handle, .resource=resource, .known=kKnowsResource});
}

// Textures, views and samplers: asynchronous sessions reply with the resource ID.
static uint64_t createSampled(Request req, const void *bytes, size_t size)
{
    if (!RNMAsyncSupported()) return create(req,bytes,size);
    uint64_t handle = 0, resource = 0;
    if (!exchange(req,bytes,size,NULL,0,&resource,sizeof(resource),&handle,NULL)) return 0;
    adoptResource(handle,resource);
    return handle;
}

void *RNMBufferContents(uint64_t buffer) { return recall(buffer).contents; }

bool RNMBufferBlock(uint64_t buffer, uint64_t *share, void **base, size_t *length)
{
    const Object object = recall(buffer);
    if (!object.contents) return false;
    *share = object.share;
    *base = RNSBlock(object.share);
    *length = (size_t)RNSLength(object.share);
    return *base && *length;
}

bool RNMTwinSupported(void) { return RNMConnected() && twinSession; }

uint64_t RNMTwin(uint64_t buffer)
{
    uint64_t address = 0;
    return RNMTwinSupported() && buffer &&
        exchange((Request){.op=kTwin,.args={buffer}},NULL,0,NULL,0,NULL,0,&address,NULL) ? address : 0;
}

bool RNMTwinPosted(uint64_t buffer)
{
    return RNMTwinSupported() && buffer &&
        exchangeSequenced((Request){.op=kTwin,.args={buffer}},NULL,0,NULL,0,NULL,0,NULL,NULL,NULL,true);
}

_Static_assert(sizeof(RNMRefreshRecord) == 40, "refresh wire format");
bool RNMRefresh(const RNMRefreshRecord *records, size_t count)
{
    if (!RNMTwinSupported()) return fail("Metal buffer twins unavailable");
    while (count) {
        // Small enough for the ring, so that it is posted.
        const size_t n = count < 65536 ? count : 65536;
        if (!exchange((Request){.op=kRefresh,.args={n}},records,n * sizeof(*records),NULL,0,NULL,0,NULL,NULL))
            return false;
        records += n;
        count -= n;
    }
    return true;
}

_Static_assert(sizeof(RNMHeapInfo) == 16 && sizeof(RNMHeapTexture) == 64, "Metal heap ABI");
uint64_t RNMCreateHeap(uint64_t size, uint32_t storage, uint32_t type)
{
    if (!size || storage > 2 || type > 1) { fail("Invalid Metal heap"); return 0; }
    return create((Request){.op=kHeap,.args={size,storage,type}}, NULL,0);
}

static bool heapInfo(Request req, const RNMHeapTexture *texture, RNMHeapInfo *info, uint64_t *value)
{
    if (!info) return fail("Missing Metal heap output");
    *info = (RNMHeapInfo){0};
    RNMHeapInfo result = {0};
    if (!exchange(req,texture,texture ? sizeof(*texture) : 0,NULL,0,&result,sizeof(result),value,NULL))
        return false;
    *info = result;
    return true;
}

bool RNMHeapBufferSize(uint64_t length, uint64_t options, RNMHeapInfo *info)
{
    const uint64_t key[kCacheWords] = {kBufferSizeKey,length,options};
    if (info && cacheFind(key,info)) return true;
    if (!heapInfo((Request){.op=kHeapQuery,.args={0,length,options}},NULL,info,NULL)) return false;
    cacheStore(key,*info);
    return true;
}
bool RNMHeapTextureSize(const RNMHeapTexture *d, RNMHeapInfo *info)
{
    if (!d) return false;
    uint64_t key[kCacheWords] = {kTextureSizeKey};
    memcpy(key + 1,d,sizeof(*d));
    if (info && cacheFind(key,info)) return true;
    if (!heapInfo((Request){.op=kHeapQuery,.args={1}},d,info,NULL)) return false;
    cacheStore(key,*info);
    return true;
}
bool RNMHeapStats(uint64_t heap, uint64_t alignment, RNMHeapInfo *info)
{
    return heap && heapInfo((Request){.op=kHeapQuery,.args={2,heap,alignment}},NULL,info,NULL);
}
bool RNMHeapRoom(uint64_t heap, uint64_t alignment, RNMHeapInfo *info)
{
    // An older renderer ends the session over a query it does not know.
    return heap && heapRoomSupported &&
        heapInfo((Request){.op=kHeapQuery,.args={3,heap,alignment}},NULL,info,NULL);
}
bool RNMHeapAliasTexture(uint64_t heap, uint64_t texture)
{
    uint64_t returned = 0;
    Request req = {.op=kHeapAliasTexture, .args={heap,texture}};
    return heap && texture && exchange(req,NULL,0,NULL,0,NULL,0,&returned,NULL) && returned == 1;
}
void RNMHeapReturn(uint64_t heap, uint64_t resource)
{
    if (!heap || !resource || !RNMConnected()) return;
    exchangeSequenced((Request){.op=kHeapAliasTexture, .args={heap,resource}},NULL,0,NULL,0,
        NULL,0,NULL,NULL,NULL,true);
}
uint64_t RNMHeapBuffer(uint64_t heap, uint64_t offset, uint64_t length, uint64_t options, RNMHeapInfo *info)
{
    uint64_t object = 0;
    Request req = {.op=kHeapBuffer,.args={heap,offset,length,options}};
    if (!RNMAsyncSupported()) return heap && length && heapInfo(req,NULL,info,&object) ? object : 0;
    if (!heap || !length) return 0;
    if (!info) { fail("Missing Metal heap output"); return 0; }
    *info = (RNMHeapInfo){0};
    struct { uint64_t offset, size, share, shareOffset, address; } reply;
    if (!exchange(req,NULL,0,NULL,0,&reply,sizeof(reply),&object,NULL) ||
        !adoptBuffer(object,reply.share,reply.shareOffset,reply.address,length)) return 0;
    *info = (RNMHeapInfo){reply.offset,reply.size};
    return object;
}
uint64_t RNMHeapNewTexture(uint64_t heap, uint64_t offset, const RNMHeapTexture *d, RNMHeapInfo *info)
{
    uint64_t object = 0;
    Request req = {.op=kHeapTexture,.args={heap,offset}};
    if (!RNMAsyncSupported()) return heap && d && heapInfo(req,d,info,&object) ? object : 0;
    if (!heap || !d) return 0;
    if (!info) { fail("Missing Metal heap output"); return 0; }
    *info = (RNMHeapInfo){0};
    struct { uint64_t offset, size, resource; } reply;
    if (!exchange(req,d,sizeof(*d),NULL,0,&reply,sizeof(reply),&object,NULL)) return 0;
    adoptResource(object,reply.resource);
    *info = (RNMHeapInfo){reply.offset,reply.size};
    return object;
}

uint64_t RNMCreateLibrary(const void *metallib, size_t length)
{
    return create((Request){.op=kLibrary}, metallib, length);
}

uint64_t RNMCreateBuffer(uint64_t length, uint32_t storage)
{
    Request req = {.op=kBuffer, .args={length, storage}};
    if (!RNMAsyncSupported()) return create(req,NULL,0);
    uint64_t handle = 0;
    struct { uint64_t share, offset, address; } reply;
    if (!exchange(req,NULL,0,NULL,0,&reply,sizeof(reply),&handle,NULL)) return 0;
    return adoptBuffer(handle,reply.share,reply.offset,reply.address,length);
}

static bool bufferTransfer(uint64_t handle, uint64_t offset, void *memory, size_t length, bool write)
{
    if (length && (!memory || offset > UINT64_MAX - length)) return fail("Invalid Metal buffer range");
    uint8_t *bytes = memory;
    while (length) {
        size_t n = length > kBulk ? kBulk : length;
        Request req = {.op=write ? kWrite:kRead, .args={handle,offset,n}};
        if (!exchange(req, write ? bytes:NULL, write ? n:0, NULL, 0,
            write ? NULL:bytes, write ? 0:n, NULL, NULL)) return false;
        offset += n;
        length -= n;
        bytes += n;
    }
    return true;
}

bool RNMWriteBuffer(uint64_t id, uint64_t offset, const void *bytes, size_t length)
{
    return bufferTransfer(id, offset, (void *)bytes, length, true);
}

enum { kWriteBatch = 56, kUploadLimit = 16u << 20 };

static void uploadWord(uint8_t *dst, uint64_t value)
{
    for (unsigned i = 0; i < 8; ++i) dst[i] = (uint8_t)(value >> (8 * i));
}

bool RNMWriteBufferBatch(uint64_t handle, const RNMUploadSpan *spans, size_t count)
{
    if (!handle || !spans || count == 0 || count > 32 ||
        (uintptr_t)spans > UINTPTR_MAX - count * sizeof(*spans))
        return fail("Invalid Metal buffer upload list");

    // Validate the entire list before sending anything, including when a
    // large write will need the serial path. Adjacent spans are legal.
    uint64_t end = 0;
    size_t size = count * 16;
    bool batch = count > 1;
    for (size_t i = 0; i < count; ++i) {
        const RNMUploadSpan *span = spans + i;
        if (!span->bytes || !span->length || span->offset < end ||
            span->length > UINT64_MAX - span->offset ||
            span->length > UINTPTR_MAX - (uintptr_t)span->bytes)
            return fail("Invalid Metal buffer upload range");
        end = span->offset + span->length;
        if (batch) {
            if (span->length > kUploadLimit - size) batch = false;
            else size += (span->length + 3) & ~(size_t)3;
        }
    }

    uint8_t *packet = batch ? malloc(size) : NULL;
    if (!packet) {
        for (size_t i = 0; i < count; ++i)
            if (!RNMWriteBuffer(handle, spans[i].offset, spans[i].bytes, spans[i].length)) return false;
        return true;
    }

    // Only the two little-endian words per span cross the wire. The table
    // starts aligned; padding after each span also aligns the next payload.
    size_t cursor = count * 16;
    for (size_t i = 0; i < count; ++i) {
        size_t length = spans[i].length;
        uploadWord(packet + i * 16, spans[i].offset);
        uploadWord(packet + i * 16 + 8, length);
        memcpy(packet + cursor, spans[i].bytes, length);
        cursor += length;
        while (cursor % 4) packet[cursor++] = 0;
    }
    Request req = {.op=kWriteBatch, .args={handle,count}};
    bool ok = exchange(req, packet, size, NULL, 0, NULL, 0, NULL, NULL);
    free(packet);
    return ok;
}

bool RNMReadBuffer(uint64_t id, uint64_t offset, void *bytes, size_t length)
{
    return bufferTransfer(id, offset, bytes, length, false);
}

enum { kDirtyChunk = 32u << 20, kDirtyPage = 4096 };

static bool dirtyPage(const uint8_t *map, size_t page)
{
    return (map[page / 8] & (1u << (page % 8))) != 0;
}

bool RNMReadDirtyBuffer(uint64_t buffer, uint64_t offset, size_t length, void *scratch,
                        void (*publish)(void *, uint64_t, uint8_t *, size_t), void *context)
{
    if (!buffer || !scratch || !publish || !length || length > kDirtyChunk ||
        offset % kDirtyChunk || offset > UINT64_MAX - length)
        return fail("Invalid Metal dirty buffer range");
    uint64_t kind;
    size_t size;
    Request req = {.op=kReadDirty, .args={buffer,offset,length}};
    if (!exchange(req, NULL,0,NULL,0,scratch,length,&kind,&size)) return false;
    // exchange released its lock. Validate the entire packet before allowing
    // callbacks to mutate the packed page bytes or publish any CPU changes.
    if (kind == 0 && size == length) {
        publish(context, offset, scratch, length);
        return true;
    }
    if (kind == 1 && !size) return true;
    const size_t pages = (length + kDirtyPage - 1) / kDirtyPage;
    const size_t header = (pages + 7) / 8;
    uint8_t *map = scratch;
    if (kind != 2 || size <= header || size >= length ||
        (pages % 8 && (map[header - 1] >> (pages % 8))))
        return fail("Invalid Metal dirty buffer reply");
    size_t expected = header;
    for (size_t i = 0; i < pages; ++i) {
        if (!dirtyPage(map, i)) continue;
        size_t remaining = length - i * kDirtyPage;
        expected += remaining < kDirtyPage ? remaining : kDirtyPage;
    }
    if (size != expected) return fail("Invalid Metal dirty page count");

    uint8_t *data = map + header;
    for (size_t i = 0; i < pages;) {
        if (!dirtyPage(map, i)) { ++i; continue; }
        size_t start = i * kDirtyPage;
        do { ++i; } while (i < pages && dirtyPage(map, i));
        size_t end = i == pages ? length : i * kDirtyPage;
        publish(context, offset + start, data, end - start);
        data += end - start;
    }
    return true;
}

enum { kTextureView = 29, kBufferView = 30, kLinearAlignment = 31 };
uint64_t RNMTextureView(uint64_t source, uint32_t format, uint32_t kind, uint32_t baseLevel,
                        uint32_t levels, uint32_t firstSlice, uint32_t slices, uint64_t swizzle)
{
    if (!source || !levels || !slices || (swizzle != UINT64_MAX && swizzle > UINT32_MAX)) return 0;
    Request req = {.op=kTextureView, .args={source,format,kind,baseLevel,levels,firstSlice,slices,swizzle}};
    return createSampled(req,NULL,0);
}
uint64_t RNMTextureOverBuffer(uint64_t buffer, uint64_t offset, uint64_t pitch, const RNMHeapTexture *d)
{
    if (!buffer || !d) return 0;
    return createSampled((Request){.op=kBufferView,.args={buffer,offset,pitch}},d,sizeof(*d));
}
uint64_t RNMLinearAlignment(uint32_t format, bool bufferTexture)
{
    const uint64_t key[kCacheWords] = {kAlignmentKey,format,bufferTexture};
    RNMHeapInfo answer = {0};
    if (cacheFind(key,&answer)) return answer.first;
    Request req = {.op=kLinearAlignment, .args={format,bufferTexture ? 1u : 0u}};
    if (!exchange(req,NULL,0,NULL,0,NULL,0,&answer.first,NULL)) return 0;
    cacheStore(key,answer);
    return answer.first;
}

uint64_t RNMCreateTexture(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint32_t storage)
{
    return createSampled((Request){.op=kTexture, .args={w,h,format,usage,storage}}, NULL, 0);
}

bool RNMSupportsBC(void)
{
    static _Atomic int known;   // 0 unasked, 1 unsupported, 2 supported.
    if (!RNMConnected()) return false;
    int answer = atomic_load(&known);
    if (!answer) {
        uint64_t value = 0;
        if (!exchange((Request){.op=kTextureCaps},NULL,0,NULL,0,NULL,0,&value,NULL)) return false;
        answer = (value & 1) ? 2 : 1;
        atomic_store(&known,answer);
    }
    return answer == 2;
}

uint64_t RNMCreateTextureEx(uint32_t w, uint32_t h, uint32_t format, uint32_t usage, uint32_t storage,
                           uint32_t type, uint32_t levels, uint32_t arrayLength)
{
    if (!levels || !arrayLength) return 0;
    return createSampled((Request){.op=kTexture, .args={w,h,format,usage,storage,type,levels,arrayLength}},NULL,0);
}

bool RNMTextureLayout(uint32_t format, uint32_t width, uint32_t height, size_t *rowBytes, size_t *rows)
{
    if (!rowBytes || !rows || !width || !height || width>(height==1 ? (1u<<27) : 16384) || height>16384) return false;
    size_t bytes = 0, block = 1;
    switch (format) {
        case 1: case 10: case 11: case 12: case 13: case 14: case 253: bytes=1; break;
        case 20: case 22: case 23: case 24: case 25: case 30: case 31: case 32: case 33: case 34:
        case 250: bytes=2; break;
        case 53: case 54: case 55: case 60: case 62: case 63: case 64: case 65:
        case 70: case 71: case 72: case 73: case 74: case 80: case 81: case 90: case 91:
        case 92: case 93: case 94: case 252: bytes=4; break;
        case 103: case 104: case 105: case 110: case 112: case 113: case 114: case 115:
        case 260: case 261: bytes=8; break;
        case 123: case 124: case 125: bytes=16; break;
        case 130: case 131: case 140: case 141: bytes=8; block=4; break;
        case 132: case 133: case 134: case 135: case 142: case 143:
        case 150: case 151: case 152: case 153: bytes=16; block=4; break;
        default: return false;
    }
    *rowBytes = ((width + block - 1)/block) * bytes;
    *rows = (height + block - 1) / block;
    return true;
}

static bool textureTransfer(uint64_t texture, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                            uint32_t format, uint32_t slice, uint32_t level,
                            void *pixels, size_t pitch, bool write)
{
    size_t row, rows;
    if (!pixels || !RNMTextureLayout(format ? format : 80, w, h, &row, &rows) || row > kBulk || pitch < row ||
        y > UINT32_MAX - h || pitch > SIZE_MAX / rows) return fail("Invalid Metal image range");
    uint8_t *base = pixels;
    // Transfer tightly packed rows or rows of 4x4 compressed blocks. Never
    // copy padding outside the caller's region or cut through a BC block.
    size_t count = kBulk / row;
    if (count > rows) count = rows;
    const uint32_t block = format >= 130 && format <= 153 ? 4 : 1;
    uint8_t *scratch = pitch == row ? NULL : malloc(count * row);
    if (pitch != row && !scratch) return fail("No memory for Metal image");
    bool ok = true;
    while (rows) {
        const size_t n = rows < count ? rows : count;
        const uint32_t height = h < n * block ? h : (uint32_t)(n * block);
        uint8_t *p = scratch ? scratch : base;
        if (scratch && write)
            for (size_t i=0; i<n; ++i) memcpy(p + row*i, base + pitch*i, row);
        Request req = {.op=write ? kWriteTexture:kReadTexture,
                       .args={texture,x,y,w,height,format,slice,level}};
        ok = exchange(req, write ? p:NULL, write ? n*row:0, NULL, 0,
            write ? NULL:p, write ? 0:n*row, NULL, NULL);
        if (!ok) break;
        if (scratch && !write)
            for (size_t i=0; i<n; ++i) memcpy(base + pitch*i, p + row*i, row);
        h -= height;
        y += height;
        rows -= n;
        if (rows) base += n * pitch;
    }
    free(scratch);
    return ok;
}

bool RNMWriteTextureRegion(uint64_t texture,uint32_t x,uint32_t y,uint32_t w,uint32_t h,
                           uint32_t format,uint32_t slice,uint32_t level,const void *pixels,size_t pitch)
{
    return textureTransfer(texture,x,y,w,h,format,slice,level,(void *)pixels,pitch,true);
}
bool RNMReadTextureRegion(uint64_t texture,uint32_t x,uint32_t y,uint32_t w,uint32_t h,
                          uint32_t format,uint32_t slice,uint32_t level,void *pixels,size_t pitch)
{
    return textureTransfer(texture,x,y,w,h,format,slice,level,pixels,pitch,false);
}


bool RNMWriteTexture(uint64_t texture, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     const void *pixels, size_t pitch)
{
    return textureTransfer(texture,x,y,w,h,0,0,0,(void *)pixels,pitch,true);
}

bool RNMReadTexture(uint64_t texture, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                    void *pixels, size_t pitch)
{
    return textureTransfer(texture,x,y,w,h,0,0,0,pixels,pitch,false);
}

uint64_t RNMCreateCompute(uint64_t library, const char *function)
{
    if (!function) return 0;
    return createCompiled((Request){.op=kCompute,.args={library}}, function, strnlen(function,4097), NULL, 0);
}

// What an asynchronous creation already answered about its pipeline.
static bool knownPipeline(uint64_t pipeline, uint32_t kind, Object *object)
{
    if (!RNMAsyncSupported()) return false;
    *object = recall(pipeline);
    return (object->known & kind) != 0;
}

uint32_t RNMComputeWriteMask(uint64_t pipeline)
{
    Object object;
    if (knownPipeline(pipeline,kKnowsCompute,&object)) return (uint32_t)object.writes;
    uint64_t value;
    if (!exchange((Request){.op=kWriteMask,.args={pipeline}}, NULL,0,NULL,0,NULL,0,&value,NULL)) return UINT32_MAX;
    return (uint32_t)value;
}

uint64_t RNMRenderWriteMasks(uint64_t pipeline)
{
    Object object;
    if (knownPipeline(pipeline,kKnowsRender,&object)) return object.writes;
    uint64_t value;
    if (!exchange((Request){.op=kRenderMasks,.args={pipeline}}, NULL,0,NULL,0,NULL,0,&value,NULL)) return UINT64_MAX;
    return value;
}

bool RNMComputeLimits(uint64_t pipeline, uint32_t *width, uint32_t *threads)
{
    Object object;
    uint64_t value = 0;
    if (knownPipeline(pipeline,kKnowsCompute,&object)) value = object.limits;
    else if (!exchange((Request){.op=kLimits,.args={pipeline}}, NULL,0,NULL,0,NULL,0,&value,NULL)) return false;
    if (width) *width = (uint32_t)value;
    if (threads) *threads = (uint32_t)(value >> 32);
    return true;
}

uint64_t RNMCreateRender(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                         const char *fragment, uint32_t format, uint32_t depth)
{
    if (!vertex || (!fragment && fragmentLibrary)) return 0;
    size_t v = strnlen(vertex,4097), f = fragment ? strnlen(fragment,4097) : 0;
    Request req = {.op=kRender, .args={vertexLibrary,fragmentLibrary,v,format,depth}};
    return createCompiled(req,vertex,v,fragment,f);
}

enum { kFence = 36 };
uint64_t RNMCreateFence(void)
{
    return create((Request){.op=kFence}, NULL, 0);
}

static void releaseLater(void *object) { RNMRelease((uint64_t)(uintptr_t)object); }

void RNMRelease(uint64_t object)
{
    if (!object || !RNMConnected()) return;
    // An event can drop the last reference to something, on a thread the renderer
    // needs. Refused, the release would be lost with the handle.
    if (inLocalEvent) {
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),(void *)(uintptr_t)object,releaseLater);
        return;
    }
    if (asynchronousSession) forget(object);
    create((Request){.op=kRelease,.args={object}}, NULL, 0);
}

bool RNMLibraryFunctions(uint64_t library, void (*visit)(void *, const char *, uint32_t), void *context)
{
    if (!visit) return false;
    const size_t maxBytes = 4u << 20;
    uint8_t *bytes = malloc(maxBytes);
    if (!bytes) return fail("No memory for Metal function names");
    size_t count = 0;
    bool ok = exchange((Request){.op=kFunctions,.args={library}},NULL,0,NULL,0,bytes,maxBytes,NULL,&count);
    size_t pos = 0;
    while (ok && pos < count) {
        uint8_t type = bytes[pos++];
        const char *name = (const char *)(bytes+pos);
        size_t length = strnlen(name,count-pos);
        if (!length || length == count-pos) { ok=fail("Invalid Metal function list"); break; }
        visit(context, name, type);
        pos += length + 1;
    }
    free(bytes);
    return ok;
}

bool RNMSubmit(const RNMCommand *commands, size_t count, const void *data, size_t length, uint64_t *gpuNS)
{
    if (count > kBulk / sizeof(*commands)) return fail("Metal command buffer too large");
    return exchange((Request){.op=kSubmit,.args={count}},commands,count*sizeof(*commands),data,length,
        NULL,0,gpuNS,NULL);
}

bool RNMDeferredSupported(void) { return RNMConnected() && deferredSupported; }

bool RNMSubmitDeferred(const RNMCommand *commands, size_t count, const void *data, size_t length)
{
    if (!RNMDeferredSupported()) return fail("Deferred Metal submission unavailable");
    if (count > kBulk / sizeof(*commands)) return fail("Metal command buffer too large");
    return exchange((Request){.op=kSubmit,.args={count,1}},commands,count*sizeof(*commands),data,length,
        NULL,0,NULL,NULL);
}

static bool deferredReceipt(bool poll, uint64_t *gpuNS)
{
    if (!RNMDeferredSupported()) return fail("Deferred Metal submission unavailable");
    return exchange((Request){.op=58,.args={poll}},NULL,0,NULL,0,NULL,0,gpuNS,NULL);
}

bool RNMDrain(uint64_t *gpuNS) { return deferredReceipt(false,gpuNS); }
bool RNMPoll(uint64_t *gpuNS) { return deferredReceipt(true,gpuNS); }

bool RNMAsyncSupported(void) { return RNMConnected() && asynchronousSession; }

void RNMSetEvents(const RNMEvents *events, void *context)
{
    if (!events || atomic_load(&handlersInstalled)) return;
    handlers = *events;
    handlerContext = context;
    atomic_store(&handlersInstalled,true);
}

uint64_t RNMSubmitAsync(const RNMCommand *commands, size_t count, const void *data, size_t length)
{
    if (!RNMAsyncSupported()) { fail("Asynchronous Metal submission unavailable"); return 0; }
    if (count > kBulk / sizeof(*commands)) { fail("Metal command buffer too large"); return 0; }
    Sequence serial = {.issued=&issuedSerial, .argument=2};
    exchangeSequenced((Request){.op=kSubmit,.args={count,2}},commands,count*sizeof(*commands),data,length,
        NULL,0,NULL,NULL,&serial,false);
    return serial.number;
}

uint64_t RNMSubmitLent(const RNMLocalPiece pieces[2])
{
    const RNMLocalPiece *records = pieces, *data = pieces + 1;
    const size_t count = records->length / sizeof(RNMCommand);
    if (localReady() && records->length % sizeof(RNMCommand) == 0 && records->length <= kBulk &&
        data->length <= kBulk - records->length && enterLocal()) {
        Sequence serial = {.issued=&issuedSerial, .argument=2};
        Request req = {.op=kSubmit,.bytes=records->length + data->length,.args={count,2}};
        postEntered(&req,pieces,&serial);
        leaveLocal();
        return serial.number;
    }
    const uint64_t serial = RNMSubmitAsync(records->bytes,count,data->bytes,data->length);
    for (unsigned i = 0; i < 2; ++i)
        if (pieces[i].release) pieces[i].release(pieces[i].owner);
    return serial;
}

uint64_t RNMPresentAsync(uint64_t texture, uint32_t width, uint32_t height)
{
    if (!RNMAsyncSupported() || !RNMPyrowave() || !texture || !width || width > 16384 ||
        !height || height > 16384) {
        fail("Invalid PyroWave destination");
        return 0;
    }
    Sequence ticket = {.issued=&issuedTicket, .argument=3};
    exchangeSequenced((Request){.op=kPresentAsync,.args={texture,width,height}},NULL,0,NULL,0,
        NULL,0,NULL,NULL,&ticket,false);
    return ticket.number;
}

bool RNMExternalDisplay(void) { return route == 1 && RNMConnected(); }
bool RNMPyrowave(void) { return route == 2 && RNMConnected(); }

bool RNMPresentTexture(uint64_t texture, uint32_t width, uint32_t height)
{
    return RNMExternalDisplay() && exchange((Request){.op=kPresent,.args={texture,width,height}},
        NULL,0,NULL,0,NULL,0,NULL,NULL);
}

// Unlike TLS backed by a C array, this allocation is also freed on thread exit.
static pthread_key_t packetKey;
static int packetStatus;
static pthread_once_t packetOnce = PTHREAD_ONCE_INIT;
static void makePacketKey(void) { packetStatus = pthread_key_create(&packetKey, free); }

bool RNMEncodedFrame(uint64_t texture, uint32_t width, uint32_t height, const void **bytes, size_t *length)
{
    if (!RNMPyrowave() || !bytes || !length || !width || width > 16384 || !height || height > 16384)
        return fail("Invalid PyroWave destination");
    *bytes = NULL;
    *length = 0;
    pthread_once(&packetOnce, makePacketKey);
    if (packetStatus) return fail("PyroWave storage unavailable");
    uint8_t *packet = pthread_getspecific(packetKey);
    if (!packet) {
        packet = malloc(kBulk);
        if (!packet || pthread_setspecific(packetKey, packet)) {
            free(packet);
            return fail("Cannot allocate the PyroWave packet");
        }
    }
    Request req = {.op=kPacket,.args={texture,width,height}};
    if (!exchange(req,NULL,0,NULL,0,packet,kBulk,NULL,length) || !*length) return false;
    *bytes = packet;
    return true;
}

_Static_assert(sizeof(RNMSampler)==64 && sizeof(RNMRenderOptions)==776, "Metal state wire format");

uint64_t RNMCreateSampler(const RNMSampler *sampler)
{
    return createSampled((Request){.op=kSampler},sampler,sizeof(*sampler));
}

enum { kRenderTargets = 32 };
_Static_assert(sizeof(RNMColorTarget)==36 && sizeof(RNMRenderTargets)==1028, "Metal attachment wire format");
static uint64_t renderWithOptions(Request req, const char *vertex, const char *fragment, const void *options, size_t size)
{
    if (!vertex || !req.args[0] || !options || (!fragment && req.args[1])) return 0;
    size_t v = strnlen(vertex,4097), f = fragment ? strnlen(fragment,4097) : 0;
    if (!v || v>4096 || f>4096 || !!req.args[1] != !!f) { fail("Invalid Metal function name"); return 0; }
    uint8_t names[8192];
    memcpy(names,vertex,v);
    if (f) memcpy(names+v,fragment,f);
    req.args[2] = v;
    return createCompiled(req,options,size,names,v+f);
}

uint64_t RNMCreateRenderEx(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                         const char *fragment, uint32_t format, uint32_t depth, const RNMRenderOptions *options)
{
    if (!options) return RNMCreateRender(vertexLibrary,vertex,fragmentLibrary,fragment,format,depth);
    Request req = {.op=kRenderEx, .args={vertexLibrary,fragmentLibrary,0,format,depth}};
    return renderWithOptions(req,vertex,fragment,options,sizeof(*options));
}

uint64_t RNMCreateRenderTargets(uint64_t vertexLibrary, const char *vertex, uint64_t fragmentLibrary,
                                const char *fragment, uint32_t format, uint32_t depth,
                                uint32_t stencil, bool discardRaster, const RNMRenderTargets *targets)
{
    Request req = {.op=kRenderTargets, .args={vertexLibrary,fragmentLibrary,0,format,depth,stencil,discardRaster}};
    return renderWithOptions(req,vertex,fragment,targets,sizeof(*targets));
}

uint64_t RNMCreateLibraryFromSource(const void *source, size_t length, uint32_t languageVersion, bool fastMath)
{
    if (!source || !length || length>(8u<<20)) { fail("Invalid Metal source length"); return 0; }
    return createCompiled((Request){.op=kSource,.args={languageVersion,fastMath?1u:0u}},source,length,NULL,0);
}

_Static_assert(sizeof(RNMFunctionConstant) == 16, "Metal function specialization");
uint64_t RNMCreateSpecializedFunction(uint64_t library, const char *function,
                                      const RNMFunctionConstant *constants, uint32_t count)
{
    if (!library || !function || count>64 || (count && !constants)) {
        fail("Invalid Metal specialization"); return 0;
    }
    const size_t n = strnlen(function,4097);
    if (!n || n>4096) { fail("Invalid Metal function name"); return 0; }
    Request req = {.op=kSpecialize, .args={library,n,count}};
    uint64_t value = 0;
    return exchange(req,function,n,constants,count*sizeof(*constants),NULL,0,&value,NULL) ? value : 0;
}

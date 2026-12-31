// SPDX-License-Identifier: GPL-3.0-only
// A Win64 bootstrap can start the renderer with CreateProcess. LKD then
// uses a host fork, where inherited driver, Qt and Metal objects cannot be
// used. Only the original process decodes Vulkan and owns the device.
#include <algorithm>
#include <new>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>

extern "C" uint64_t ready_lkd_owned_child(pid_t host);
extern "C" uint64_t ready_lkd_mapping(uint64_t guest, uint64_t size, unsigned op, uint64_t value);

namespace {
// A private descriptor passed across fork. No filesystem socket, exported
// environment variable, guest fd, or listener accessible to another app.
int readyGraphicsChannel = -1;
enum class ChildOperation : uint32_t { Read, Write, String, Return, Snapshot, Guard };
struct ChildGuard {
    uint32_t operation;
    uint32_t reserved;
    uint64_t value;
};
struct ChildPacket {
    ChildOperation operation;
    uint32_t count;
    uint64_t guest;
};
constexpr size_t childBlock = 64 * 1024;
constexpr uint32_t sharedSlots = 64;
constexpr size_t childSnapshotBytes = size_t(READY_LINUX_SNAPSHOT_BYTES) * sharedSlots;
unsigned char *childSnapshots;
unsigned char *childSlot(uint32_t slot)
{
    return childSnapshots && slot < sharedSlots ? childSnapshots + size_t(slot) * READY_LINUX_SNAPSHOT_BYTES : nullptr;
}
static_assert(sizeof(ChildPacket) == 16);

bool childReceive(int fd, void *target, size_t size)
{
    auto *p = static_cast<unsigned char *>(target);
    while (size) {
        const auto n = recv(fd, p, size, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= size_t(n);
        p += n;
    }
    return true;
}

bool childSend(int fd, const void *source, size_t size)
{
    auto *p = static_cast<const unsigned char *>(source);
    while (size) {
        const auto n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= size_t(n);
        p += n;
    }
    return true;
}

bool childPair(int type, int (&fds)[2])
{
    if (socketpair(AF_UNIX, type, 0, fds)) return false;
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) || fcntl(fds[1], F_SETFD, FD_CLOEXEC)) {
        close(fds[0]);
        close(fds[1]);
        fds[0] = fds[1] = -1;
        return false;
    }
    return true;
}

#ifndef READY_LINUX_CHILD_SERVER_ONLY
// Each calling guest thread owns its own stream. A fence wait must not
// prevent another guest thread from submitting the work it is waiting on.
struct ChildStream {
    int fd = -1;
    pid_t pid = 0;
    uint32_t slot = UINT32_MAX;
    void reset() {
        if (fd >= 0) close(fd);
        fd = -1;
    }
    ~ChildStream() { reset(); }
    bool connect() {
        if (pid != getpid()) { reset(); pid = getpid(); }
        if (fd >= 0) return true;
        int pair[2];
        if (!childPair(SOCK_STREAM, pair)) return false;
        char byte = 1;
        iovec vec{&byte, 1};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
        msghdr offer{};
        offer.msg_iov = &vec;
        offer.msg_iovlen = 1;
        offer.msg_control = control;
        offer.msg_controllen = sizeof(control);
        auto *right = CMSG_FIRSTHDR(&offer);
        right->cmsg_level = SOL_SOCKET;
        right->cmsg_type = SCM_RIGHTS;
        right->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(right), &pair[1], sizeof(int));
        ssize_t result;
        // Darwin can return ENOBUFS on a blocking datagram socket while
        // many threads offer descriptors together. No rights transferred
        // on failure. Allow the admission thread to drain the queue.
        unsigned delay = 100;
        for (unsigned attempt = 0;;) {
            result = sendmsg(readyGraphicsChannel, &offer, MSG_NOSIGNAL);
            if (result >= 0) break;
            if (errno == EINTR) continue;
            if ((errno != ENOBUFS && errno != EAGAIN) || ++attempt > 500) break;
            usleep(delay);
            delay = std::min(delay * 2, 10000u);
        }
#ifdef READY_LINUX_CHILD_CLIENT_ONLY
        // Hold the local copy until the other process has installed the stream.
        // On Darwin an endpoint exclusively in flight can observe a premature EOF.
        pollfd ack{pair[0], POLLIN, 0};
        int ready;
        do { ready = result == 1 ? poll(&ack, 1, 15000) : 0; } while (ready < 0 && errno == EINTR);
        if (ready != 1 || !(ack.revents & POLLIN)) result = -1;
#endif
        close(pair[1]);
        if (result != 1 || !childReceive(pair[0], &slot, sizeof(slot))) {
            close(pair[0]);
            return false;
        }
        fd = pair[0];
        return true;
    }
};

// Runs on the originating thread. Only LKD can access the Linux address
// space. There is deliberately no command to read a Darwin address.
bool readyChildCommand(const ReadyLinuxMessage &input, ReadyLinuxMessage &result)
{
    thread_local ChildStream stream;
    if (!stream.connect()) return false;
    const int fd = stream.fd;
    if (childSend(fd, &input, sizeof(input))) {
        unsigned char block[childBlock];
        ChildPacket packet{};
        while (childReceive(fd, &packet, sizeof(packet))) {
            if (packet.operation == ChildOperation::Return) {
                if (packet.count == sizeof(result) && !packet.guest && childReceive(fd, &result, sizeof(result)) &&
                    result.size == sizeof(result) && result.operation == READY_LINUX_VULKAN &&
                    result.value == input.value && !result.reserved) return true;
                break;
            }
            if (packet.operation == ChildOperation::Snapshot) {
                unsigned char *view = childSlot(stream.slot);
                if (!view || !packet.count || packet.count > READY_LINUX_SNAPSHOT_BYTES) break;
                const int64_t status = lkd_user_read(packet.guest, view, packet.count);
                std::atomic_thread_fence(std::memory_order_release);
                if (!childSend(fd, &status, sizeof(status))) break;
                continue;
            }
            if (packet.operation == ChildOperation::Guard) {
                ChildGuard request{};
                if (!childReceive(fd, &request, sizeof(request)) || request.reserved ||
                    request.operation > READY_LINUX_GUARD_RELEASE) break;
                const auto status = ready_lkd_mapping(packet.guest, packet.count, request.operation, request.value);
                if (!childSend(fd, &status, sizeof(status))) break;
                continue;
            }
            if (!packet.count || packet.count > sizeof(block)) break;
            int64_t status;
            if (packet.operation == ChildOperation::Write) {
                if (!childReceive(fd, block, packet.count)) break;
                status = lkd_user_write(packet.guest, block, packet.count);
            } else if (packet.operation == ChildOperation::Read) {
                status = lkd_user_read(packet.guest, block, packet.count);
            } else if (packet.operation == ChildOperation::String) {
                status = lkd_user_strn(packet.guest, reinterpret_cast<char *>(block), packet.count);
            } else break;
            if (!childSend(fd, &status, sizeof(status))) break;
            if (status < 0 || packet.operation == ChildOperation::Write) continue;
            const size_t count = packet.operation == ChildOperation::String ? size_t(status) + 1 : packet.count;
            if (count > packet.count || !childSend(fd, block, count)) break;
        }
    }
    stream.reset();
    return false;
}

#endif
#ifndef READY_LINUX_CHILD_CLIENT_ONLY
// Owner-only memory callbacks are scoped to one synchronous dispatch.
thread_local int childSource = -1;
thread_local const std::atomic<bool> *childRetiring;
thread_local unsigned char *childView;
thread_local uint64_t childReadBytes, childReads, childSnapshotsRead, childSnapshotTotal;
int64_t childMemory(ChildOperation op, uint64_t address, void *buffer, size_t length)
{
    if (childSource < 0 || address > UINT64_MAX - length ||
        (op == ChildOperation::String && (!length || length > childBlock))) return -EFAULT;
    auto *cursor = static_cast<unsigned char *>(buffer);
    while (length) {
        const auto n = uint32_t(std::min(length, childBlock));
        if (op == ChildOperation::Read) { ++childReads; childReadBytes += n; }
        const ChildPacket request{op, n, address};
        int64_t status = -EIO;
        if (!childSend(childSource, &request, sizeof(request)) ||
            (op == ChildOperation::Write && !childSend(childSource, cursor, n)) ||
            !childReceive(childSource, &status, sizeof(status))) return -EIO;
        if (status < 0) return -EFAULT;
        if (op == ChildOperation::String) {
            if (status >= n || !childReceive(childSource, cursor, size_t(status) + 1) || cursor[status])
                return -EFAULT;
            return status;
        }
        if (status || (op == ChildOperation::Read && !childReceive(childSource, cursor, n))) return -EIO;
        length -= n;
        cursor += n;
        address += n;
    }
    return 0;
}

class ReadyChildServer {
    struct Worker {
        Worker *next = nullptr;
        int fd = -1;
        uint32_t slot = UINT32_MAX;
        uint64_t key = 0;
        pthread_t thread{};
        std::atomic<bool> done{false};
        ReadyChildServer *server = nullptr;
        void join() {
            if (fd < 0) return;
            shutdown(fd, SHUT_RDWR);
            pthread_join(thread, nullptr);
            close(fd);
            fd = -1;
        }
    };
    Worker *workers = nullptr;
    int offers[2]{-1, -1}, control[2]{-1, -1};
    pthread_t listener{};
    void *owner = nullptr;
    ReadyLinuxChildDispatch callback = nullptr;
    std::atomic<bool> retiring{false};
    static void *serve(void *opaque) {
        Worker &worker = *static_cast<Worker *>(opaque);
        pthread_setname_np("Ready Wine Vulkan child");
        const ReadyLinuxMemory access{
            [](uint64_t a, void *p, size_t n) { return int(childMemory(ChildOperation::Read, a, p, n)); },
            [](uint64_t a, const void *p, size_t n) {
                return int(childMemory(ChildOperation::Write, a, const_cast<void *>(p), n));
            },
            [](uint64_t a, char *p, size_t n) { return childMemory(ChildOperation::String, a, p, n); }
        };
        const ChildPacket reply{ChildOperation::Return, sizeof(ReadyLinuxMessage), 0};
        ReadyLinuxMessage message{};
        childSource = worker.fd;
        childRetiring = &worker.server->retiring;
        childView = childSlot(worker.slot);
        const bool acknowledged = childSend(worker.fd, &worker.slot, sizeof(worker.slot));
        while (acknowledged && childReceive(worker.fd, &message, sizeof(message))) {
            if (message.size != sizeof(message) || message.operation != READY_LINUX_VULKAN || message.reserved) break;
            message.status = worker.server->callback(worker.server->owner, worker.key, &message, &access);
            if (!childSend(worker.fd, &reply, sizeof(reply)) || !childSend(worker.fd, &message, sizeof(message))) break;
        }
        if (std::getenv("READY_DISPLAY_LIBRARY_LINUX_VK_TRACE") && (childReads || childSnapshotsRead))
            std::fprintf(stderr, "READY_LINUX_GRAPHICS child=%u reads=%llu bytes=%llu snapshots=%llu shared_bytes=%llu\n",
                         uint32_t(worker.key >> 32), (unsigned long long)childReads, (unsigned long long)childReadBytes,
                         (unsigned long long)childSnapshotsRead, (unsigned long long)childSnapshotTotal);
        childSource = -1;
        childRetiring = nullptr;
        childView = nullptr;
        shutdown(worker.fd, SHUT_RDWR);
        worker.done.store(true);
        return nullptr;
    }
    bool admit(int fd) {
        pid_t pid = 0;
        uid_t uid;
        gid_t gid;
        socklen_t length = sizeof(pid);
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) || getpeereid(fd, &uid, &gid) || uid != geteuid() ||
            getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) || length != sizeof(pid)) return false;
        const uint64_t key = ready_lkd_owned_child(pid);
        if (!key) return false;
        // A shared snapshot slot is an optimization, never admission
        // control. Extra workers use checked stream copies instead.
        Worker **link = &workers;
        size_t index = 0;
        while (*link) {
            if ((*link)->done.load()) (*link)->join();
            if ((*link)->fd < 0) break;
            link = &(*link)->next;
            ++index;
        }
        if (!*link) {
            *link = new (std::nothrow) Worker;
            if (!*link) return false;
            (*link)->slot = index < sharedSlots ? uint32_t(index) : UINT32_MAX;
        }
        Worker *it = *link;
        it->done.store(false);
        it->key = key;
        it->fd = fd;
        it->server = this;
        if (!pthread_create(&it->thread, nullptr, serve, it)) return true;
        it->fd = -1;
        return false;
    }
    static void *listen(void *opaque) {
        auto &self = *static_cast<ReadyChildServer *>(opaque);
        pthread_setname_np("Ready Wine Vulkan admission");
        pollfd fds[] = {{self.control[0], POLLIN, 0}, {self.offers[0], POLLIN, 0}};
        for (;;) {
            if (poll(fds, 2, -1) < 0) {
                if (errno == EINTR) continue;
                return nullptr;
            }
            if (fds[0].revents) return nullptr;
            if (!fds[1].revents) continue;
            char byte = 0;
            iovec vec{&byte, 1};
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
            msghdr offer{};
            offer.msg_iov = &vec;
            offer.msg_iovlen = 1;
            offer.msg_control = control;
            offer.msg_controllen = sizeof(control);
            const auto received = recvmsg(fds[1].fd, &offer, 0);
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0) return nullptr;
            for (auto *c = CMSG_FIRSTHDR(&offer); c; c = CMSG_NXTHDR(&offer, c)) {
                if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) continue;
                const auto n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                for (size_t i = 0; i < n; ++i) {
                    int fd;
                    std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(fd), sizeof(fd));
                    if (n != 1 || byte != 1 || (offer.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || !self.admit(fd))
                        close(fd);
                }
            }
        }
    }
public:
    bool start(void *context, ReadyLinuxChildDispatch dispatch, bool snapshots = true) {
        owner = context;
        callback = dispatch;
        // A per-title, demand-paged mapping inherited only through the guest
        // fork. Each accepted thread has one disjoint slot. The owner never
        // maps guest files and no native GPU memory is exposed to a child.
        void *storage = snapshots ? mmap(nullptr, childSnapshotBytes, PROT_READ | PROT_WRITE,
                                         MAP_SHARED | MAP_ANON, -1, 0) : MAP_FAILED;
        if (storage != MAP_FAILED) childSnapshots = static_cast<unsigned char *>(storage);
        if (!childPair(SOCK_DGRAM, offers) || !childPair(SOCK_STREAM, control) ||
            pthread_create(&listener, nullptr, listen, this)) return false;
        readyGraphicsChannel = offers[1];
        return true;
    }
    void stop() {
        retiring.store(true);
        readyGraphicsChannel = -1;
        if (listener) {
            (void)childSend(control[1], "x", 1);
            pthread_join(listener, nullptr);
            listener = nullptr;
        }
        while (workers) {
            Worker *current = workers;
            workers = current->next;
            current->join();
            delete current;
        }
        for (int &fd : control) if (fd >= 0) { close(fd); fd = -1; }
        for (int &fd : offers) if (fd >= 0) { close(fd); fd = -1; }
        if (childSnapshots) {
            munmap(childSnapshots, childSnapshotBytes);
            childSnapshots = nullptr;
        }
    }
    ~ReadyChildServer() { stop(); }
};
#endif
} // namespace

#ifndef READY_LINUX_CHILD_CLIENT_ONLY
extern "C" __attribute__((visibility("default")))
int ready_linux_child_alive_v1(void)
{
    if (childSource < 0 || !childRetiring || childRetiring->load()) return 0;
    // At this point the guest is waiting for its reply. No guest memory
    // request is active and only the owner may initiate the next message.
    pollfd peer{childSource, POLLIN, 0};
    int status;
    do { status = poll(&peer, 1, 0); } while (status < 0 && errno == EINTR);
    return status == 0;
}

#ifndef READY_LINUX_CHILD_SERVER_ONLY
extern "C" __attribute__((visibility("default")))
uint64_t ready_linux_mapping_guard_v1(uint64_t guest, uint32_t bytes, uint32_t operation, uint64_t value)
{
    if (!bytes || bytes % READY_LINUX_SNAPSHOT_BYTES || bytes > 64 * READY_LINUX_SNAPSHOT_BYTES ||
        operation > READY_LINUX_GUARD_RELEASE || !value || guest > UINT64_MAX - bytes) return 0;
    if (childSource < 0) return ready_lkd_mapping(guest, bytes, operation, value);
    const ChildPacket request{ChildOperation::Guard, bytes, guest};
    const ChildGuard args{operation, 0, value};
    uint64_t answer = 0;
    if (!childSend(childSource, &request, sizeof(request)) || !childSend(childSource, &args, sizeof(args)) ||
        !childReceive(childSource, &answer, sizeof(answer))) return 0;
    return answer;
}

extern "C" __attribute__((visibility("default")))
const void *ready_linux_child_snapshot_v1(uint64_t guest, size_t count)
{
    if (!childView || childSource < 0 || !count || count > READY_LINUX_SNAPSHOT_BYTES ||
        guest > UINT64_MAX - count) return nullptr;
    const ChildPacket request{ChildOperation::Snapshot, uint32_t(count), guest};
    int64_t status = -EIO;
    if (!childSend(childSource, &request, sizeof(request)) ||
        !childReceive(childSource, &status, sizeof(status)) || status) return nullptr;
    std::atomic_thread_fence(std::memory_order_acquire);
    ++childSnapshotsRead;
    childSnapshotTotal += count;
    return childView;
}
#endif
#endif

// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLibraryChannel.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <libproc.h>
#include <mutex>
#include <new>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>

namespace ready::library {
namespace {

constexpr uint32_t version = 0x524c0004;
constexpr const char *enrollment = "READY_LIBRARY_ENROLLMENT";
constexpr uint32_t dirty = 4;
constexpr size_t slotPixelOffset = 64;
constexpr size_t maxSlotBytes = 64 * 1024 * 1024;
constexpr int bootstrapFd = 3;
constexpr size_t maxControls = 8;
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;

struct Descriptor {
    int fd = -1;
    explicit Descriptor(int value = -1) : fd(value) {}
    ~Descriptor() { reset(); }
    Descriptor(Descriptor &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
    Descriptor &operator=(Descriptor &&other) noexcept
    {
        if (this != &other) reset(std::exchange(other.fd, -1));
        return *this;
    }
    void reset(int value = -1) noexcept
    {
        if (fd >= 0) ::close(fd);
        fd = value;
    }
};

template<class T> struct CFObject {
    T value = nullptr;
    ~CFObject() { if (value) CFRelease(value); }
    CFObject() = default;
    explicit CFObject(T object) : value(object) {}
    CFObject(CFObject &&other) noexcept : value(std::exchange(other.value, nullptr)) {}
    CFObject &operator=(CFObject &&) = delete;
};

struct SlotHeader {
    uint64_t sequence = 0, revision = 0;
};

struct Layout {
    uint32_t width = 0, height = 0, refreshMilliHz = 0, stride = 0;
    size_t page = 0, slot = 0, bytes = 0;
    void withoutPixels() { slot = 0; bytes = page; }
};

constexpr std::optional<Layout> sharedLayout(uint32_t width, uint32_t height, uint32_t refreshMilliHz, int nativePage)
{
    if (!width || !height || width > 8192 || height > 8192 ||
        !refreshMilliHz || refreshMilliHz > 1000000) return {};
    // The cross-architecture owner runs with 4 KiB pages. The ordinary
    // Metal client can have 16 KiB pages on the very same machine. Both
    // must compute identical slot offsets, fstat length and protection
    // boundaries independently of which side created the memory.
    constexpr size_t page = 16384;
    if (nativePage != 4096 && nativePage != 16384) return {};
    const uint32_t stride = (width * 4 + 63) & ~63U;
    const size_t payload = static_cast<size_t>(stride) * height;
    if (payload > maxSlotBytes) return {};
    const size_t slot = (slotPixelOffset + payload + page - 1) / page * page;
    return Layout{width, height, refreshMilliHz, stride, page, slot, page + 3 * slot};
}

constexpr bool compatibleLayout(uint32_t width, uint32_t height)
{
    const auto owner = sharedLayout(width, height, 119993, 4096);
    const auto client = sharedLayout(width, height, 119993, 16384);
    return owner && client && owner->page == client->page && owner->stride == client->stride &&
        owner->slot == client->slot && owner->bytes == client->bytes &&
        owner->page % 16384 == 0 && owner->slot % 16384 == 0;
}
static_assert(compatibleLayout(17, 13) && compatibleLayout(1680, 1053) &&
              compatibleLayout(1920, 1080) && compatibleLayout(3840, 2160));

std::optional<Layout> layoutFor(uint32_t width, uint32_t height, uint32_t refreshMilliHz)
{
    return sharedLayout(width, height, refreshMilliHz, getpagesize());
}

struct alignas(64) Mailbox {
    std::atomic<uint32_t> middle{1};
};
static_assert(std::atomic<uint32_t>::is_always_lock_free);

struct Hello {
    uint32_t protocol = version, size = 0;
    uint64_t generation = 0;
    std::array<uint8_t, 32> challenge{};
    uint32_t width = 0, height = 0, refreshMilliHz = 0, scanout = 0;
    std::array<char, sizeof(sockaddr_un::sun_path)> address{};
};
static_assert(sizeof(Hello) == 168);

struct Header {
    uint32_t protocol = version, kind = 0, size = 0, reserved = 0;
    uint64_t generation = 0, serial = 0;
};
static_assert(sizeof(Header) == 32);

bool prepareSocket(int fd)
{
    const int one = 1;
    return fd >= 0 && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
           fcntl(fd, F_SETFL, O_NONBLOCK) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0;
}

bool waitFor(int fd, short events, Deadline deadline)
{
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) return false;
        pollfd waiter{fd, events, 0};
        const int result = poll(&waiter, 1, static_cast<int>(remaining));
        if (result > 0) return (waiter.revents & events) != 0;
        if (!result || errno != EINTR) return false;
    }
}

bool transfer(int fd, const void *input, void *output, size_t size, Deadline deadline)
{
    size_t offset = 0;
    while (offset != size && Clock::now() < deadline) {
        const auto count = input ?
            send(fd, static_cast<const uint8_t *>(input) + offset, size - offset, 0) :
            recv(fd, static_cast<uint8_t *>(output) + offset, size - offset, 0);
        if (count > 0) { offset += static_cast<size_t>(count); continue; }
        if (!count) return false;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return false;
        if (!waitFor(fd, input ? POLLOUT : POLLIN, deadline)) return false;
    }
    return offset == size;
}

pid_t parentOf(pid_t pid)
{
    proc_bsdinfo info{};
    return pid > 1 && proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) == sizeof(info) ? pid_t(info.pbi_ppid) : -1;
}

pid_t peerOf(int socket)
{
    pid_t pid = -1;
    socklen_t size = sizeof(pid);
    return !getsockopt(socket, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) && size == sizeof(pid) ? pid : -1;
}

std::string processPath(pid_t pid)
{
    char path[PROC_PIDPATHINFO_MAXSIZE]{};
    return proc_pidpath(pid, path, sizeof(path)) > 0 ? path : "";
}

CFObject<CFDictionaryRef> signingInfo(SecStaticCodeRef code)
{
    CFObject<CFDictionaryRef> info;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info.value) != errSecSuccess)
        return {};
    return info;
}

CFObject<SecRequirementRef> expectedCode(const std::string &path)
{
    if (path.empty() || path[0] != '/' || path.find('\0') != std::string::npos) return {};
    CFObject<CFURLRef> url(CFURLCreateFromFileSystemRepresentation(nullptr,
        reinterpret_cast<const UInt8 *>(path.data()), path.size(), false));
    CFObject<SecStaticCodeRef> code;
    if (!url.value || SecStaticCodeCreateWithPath(url.value, kSecCSDefaultFlags, &code.value) != errSecSuccess)
        return {};
    const auto info = signingInfo(code.value);
    if (!info.value) return {};
    auto hash = static_cast<CFDataRef>(CFDictionaryGetValue(info.value, kSecCodeInfoUnique));
    if (!hash || CFDataGetLength(hash) != 20) return {};

    // Pin the executable's CodeDirectory before spawning and evaluate the
    // requirement against the actual running image bound to the peer token.
    constexpr char hex[] = "0123456789abcdef";
    std::string expression = "cdhash H\"";
    const auto *digest = CFDataGetBytePtr(hash);
    for (CFIndex i = 0; i < CFDataGetLength(hash); ++i) {
        expression += hex[digest[i] >> 4];
        expression += hex[digest[i] & 15];
    }
    expression += '"';
    CFObject<CFStringRef> requirementText(CFStringCreateWithCString(nullptr, expression.c_str(), kCFStringEncodingASCII));
    CFObject<SecRequirementRef> requirement;
    if (!requirementText.value ||
        SecRequirementCreateWithString(requirementText.value, kSecCSDefaultFlags, &requirement.value) != errSecSuccess)
        return {};
    return requirement;
}

bool authenticate(int fd, pid_t pid, SecRequirementRef expected)
{
    uid_t uid;
    gid_t gid;
    pid_t actual = -1;
    socklen_t pidSize = sizeof(actual);
    audit_token_t audit{};
    socklen_t auditSize = sizeof(audit);
    if (!expected || pid <= 0 || getpeereid(fd, &uid, &gid) || uid != geteuid() ||
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &actual, &pidSize) ||
        pidSize != sizeof(actual) || actual != pid ||
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &audit, &auditSize) || auditSize != sizeof(audit))
        return false;
    CFObject<CFDataRef> token(CFDataCreate(nullptr, reinterpret_cast<const UInt8 *>(&audit), sizeof(audit)));
    if (!token.value) return false;
    const void *keys[] = {kSecGuestAttributeAudit};
    const void *values[] = {token.value};
    CFObject<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    CFObject<SecCodeRef> guest;
    return attrs.value &&
           SecCodeCopyGuestWithAttributes(nullptr, attrs.value, kSecCSDefaultFlags, &guest.value) == errSecSuccess &&
           SecCodeCheckValidity(guest.value, kSecCSDefaultFlags, expected) == errSecSuccess;
}

// The owner in between is an unreaped child of this process for as long as the last
// line says so. Nobody else can have its number, so its code can be looked up by it.
bool childOfService(pid_t peer, SecRequirementRef expected)
{
    const pid_t service = parentOf(peer);
    if (service <= 1 || service == getpid() || !expected || parentOf(service) != getpid()) return false;
    CFObject<CFNumberRef> number(CFNumberCreate(nullptr, kCFNumberIntType, &service));
    const void *keys[] = {kSecGuestAttributePid};
    const void *values[] = {number.value};
    if (!number.value) return false;
    CFObject<CFDictionaryRef> attrs(CFDictionaryCreate(nullptr, keys, values, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    CFObject<SecCodeRef> guest;
    return attrs.value &&
           SecCodeCopyGuestWithAttributes(nullptr, attrs.value, kSecCSDefaultFlags, &guest.value) == errSecSuccess &&
           SecCodeCheckValidity(guest.value, kSecCSDefaultFlags, expected) == errSecSuccess &&
           parentOf(peer) == service && parentOf(service) == getpid();
}

struct Rendezvous {
    std::array<char, 32> directory{};
    sockaddr_un address{};
    Descriptor listener;
    bool create()
    {
        std::strcpy(directory.data(), "/tmp/ready-library.XXXXXX");
        if (!mkdtemp(directory.data())) { directory[0] = 0; return false; }
        address.sun_len = sizeof(address);
        address.sun_family = AF_UNIX;
        std::snprintf(address.sun_path, sizeof(address.sun_path), "%s/channel", directory.data());
        listener.reset(socket(AF_UNIX, SOCK_STREAM, 0));
        return prepareSocket(listener.fd) &&
               bind(listener.fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
               listen(listener.fd, 1) == 0;
    }
    ~Rendezvous()
    {
        if (address.sun_path[0]) unlink(address.sun_path);
        if (directory[0]) rmdir(directory.data());
    }
};

Descriptor createRegion(const Layout &layout)
{
    char name[28]{};
    std::snprintf(name, sizeof(name), "/rl%08x%08x%08x", arc4random(), arc4random(), arc4random());
    Descriptor file(shm_open(name, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR));
    if (file.fd < 0 || shm_unlink(name) || fcntl(file.fd, F_SETFD, FD_CLOEXEC) ||
        ftruncate(file.fd, static_cast<off_t>(layout.bytes))) return Descriptor{};
    return file;
}

bool giveRegion(int socket, int file, Deadline deadline)
{
    char tag = 'R';
    iovec data{&tag, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = sizeof(control);
    auto *header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(sizeof(file));
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    std::memcpy(CMSG_DATA(header), &file, sizeof(file));
    while (waitFor(socket, POLLOUT, deadline)) {
        const auto result = sendmsg(socket, &message, 0);
        if (result == 1) return true;
        if (result >= 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) break;
    }
    return false;
}

Descriptor takeRegion(int socket, Deadline deadline)
{
    while (waitFor(socket, POLLIN, deadline)) {
        char tag = 0;
        iovec data{&tag, 1};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
        msghdr message{};
        message.msg_iov = &data;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        const auto result = recvmsg(socket, &message, 0);
        if (result < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (result <= 0) return Descriptor{};
        Descriptor file;
        unsigned count = 0;
        for (auto *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
            if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
                header->cmsg_len < CMSG_LEN(0)) continue;
            const size_t descriptors = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < descriptors; ++i) {
                int candidate;
                std::memcpy(&candidate, CMSG_DATA(header) + i * sizeof(candidate), sizeof(candidate));
                ++count;
                file.reset(candidate);
            }
        }
        if (result != 1 || tag != 'R' || (message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ||
            count != 1 || fcntl(file.fd, F_SETFD, FD_CLOEXEC)) return Descriptor{};
        return file;
    }
    return Descriptor{};
}

std::atomic_uint runningChildren{0};

// The number stays this child's until it is reaped, so no signal reaches a stranger.
struct Child {
    const pid_t pid;
    std::mutex lock;
    bool reaped = false;

    explicit Child(pid_t number) : pid(number) {}
    void reap()
    {
        std::lock_guard guard(lock);
        pid_t result;
        do { result = waitpid(pid, nullptr, 0); } while (result < 0 && errno == EINTR);
        reaped = true;
    }
    void signal(int number)
    {
        std::lock_guard guard(lock);
        if (reaped) return;
        std::fprintf(stderr, "READY_LIBRARY_CHANNEL stuck pid=%d signal=%d\n", pid, number);
        (void)kill(pid, number);
    }
    bool ended()
    {
        std::lock_guard guard(lock);
        return reaped;
    }
};

struct ChildExit {
    std::shared_ptr<Child> child;
    dispatch_source_t source;
};

// A client leaves by itself when its channel ends. One that is stuck, in a driver or on a
// disk, would keep the next client and Ready's own end waiting. ReadyGPUOwner --join passes
// the first signal on; when it ends itself, the service ends the client.
void dismiss(const std::shared_ptr<Child> &child)
{
    if (!child || child->ended()) return;
    const auto after = [&](int64_t seconds, dispatch_function_t end) {
        dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
                         new std::shared_ptr<Child>(child), end);
    };
    after(5, [](void *context) {
        const std::unique_ptr<std::shared_ptr<Child>> child(static_cast<std::shared_ptr<Child> *>(context));
        (*child)->signal(SIGTERM);
    });
    after(10, [](void *context) {
        const std::unique_ptr<std::shared_ptr<Child>> child(static_cast<std::shared_ptr<Child> *>(context));
        (*child)->signal(SIGKILL);
    });
}

// A cancelled channel signals EOF through the socket. The process source
// reaps the child even when startup fails or the caller destroys the channel.
std::shared_ptr<Child> watchChild(pid_t pid)
{
    auto source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid),
                                         DISPATCH_PROC_EXIT, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    auto process = std::make_shared<Child>(pid);
    auto *child = new ChildExit{process, source};
    ++runningChildren;
    dispatch_set_context(source, child);
    dispatch_source_set_cancel_handler_f(source, [](void *context) {
        auto *child = static_cast<ChildExit *>(context);
        dispatch_release(child->source);
        delete child;
    });
    dispatch_source_set_event_handler_f(source, [](void *context) {
        auto *child = static_cast<ChildExit *>(context);
        child->child->reap();
        --runningChildren;
        dispatch_source_cancel(child->source);
    });
    dispatch_activate(source);
    return process;
}

// Held by whoever has the channel, from the launch on.
struct ChildLease {
    std::shared_ptr<Child> child;
    ChildLease() = default;
    ChildLease(ChildLease &&other) noexcept : child(std::move(other.child)) {}
    ChildLease &operator=(ChildLease &&other) noexcept { std::swap(child, other.child); return *this; }
    ~ChildLease() { dismiss(child); }
};

bool validString(const std::string &text)
{
    return text.find('\0') == std::string::npos;
}

int launch(const std::string &path, const SpawnOptions &options, const char *address, int socket, pid_t &pid, ChildLease &lease)
{
    const auto &program = options.launcher.empty() ? path : options.launcher;
    std::vector<char *> args{const_cast<char *>(program.c_str())};
    if (!options.launcher.empty()) {
        for (const auto &arg : options.launcherArguments) {
            if (!validString(arg)) return EINVAL;
            args.push_back(const_cast<char *>(arg.c_str()));
        }
        args.push_back(const_cast<char *>(path.c_str()));
    }
    args.push_back(const_cast<char *>(kClientArgument));
    for (const auto &arg : options.arguments) {
        if (!validString(arg)) return EINVAL;
        args.push_back(const_cast<char *>(arg.c_str()));
    }
    args.push_back(nullptr);
    std::vector<char *> env;
    for (const auto &entry : options.environment) {
        const auto separator = entry.find('=');
        if (!validString(entry) || separator == std::string::npos || !separator) return EINVAL;
        env.push_back(const_cast<char *>(entry.c_str()));
    }
    const std::string meeting = std::string(enrollment) + "=" + address;
    if (!options.launcher.empty()) env.push_back(const_cast<char *>(meeting.c_str()));
    env.push_back(nullptr);

    Descriptor duplicate(fcntl(socket, F_DUPFD_CLOEXEC, bootstrapFd + 1));
    if (duplicate.fd < 0) return errno;
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error) return error;
    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, duplicate.fd, bootstrapFd);
        // A driver prints. Without these its text would land in the next socket.
        if (!error) error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        for (int output : {STDOUT_FILENO, STDERR_FILENO})
            if (!error && fcntl(output, F_GETFD) >= 0) error = posix_spawn_file_actions_addinherit_np(&actions, output);
        if (!error && !options.workingDirectory.empty()) {
            if (options.workingDirectory[0] != '/' || !validString(options.workingDirectory)) error = EINVAL;
            else {
                // Older deployment targets use the Darwin entry point.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                error = posix_spawn_file_actions_addchdir_np(&actions, options.workingDirectory.c_str());
#pragma clang diagnostic pop
            }
        }
        if (!error) error = posix_spawn(&pid, program.c_str(), &actions, &attributes, args.data(), env.data());
        posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attributes);
    if (error) return error;
    auto child = watchChild(pid);
    // An owner of the card that belongs to this one client must close it in its own time.
    if (options.launcher.empty() || options.service) lease.child = std::move(child);
    return 0;
}

bool waitForEnrollment(int listener, int bootstrap, Deadline deadline)
{
    for (;;) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) return false;
        pollfd descriptors[]{{listener, POLLIN, 0}, {bootstrap, POLLIN, 0}};
        const int result = poll(descriptors, 2, static_cast<int>(remaining));
        if (result > 0) return (descriptors[0].revents & POLLIN) != 0;
        if (!result || errno != EINTR) return false;
    }
}

bool connectDeadline(int fd, const sockaddr_un &address, Deadline deadline)
{
    if (!connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address))) return true;
    if (errno != EINPROGRESS || !waitFor(fd, POLLOUT, deadline)) return false;
    int error;
    socklen_t size = sizeof(error);
    return !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) && error == 0;
}

constexpr size_t ioBudget = 256 * 1024;
constexpr unsigned ioCalls = 32;

struct Packet {
    Header header;
    std::string body;
    size_t written = 0;
};

} // namespace

namespace detail {

struct Mapping {
    const Layout layout;
    uint8_t *base;
    std::atomic<bool> held{false};
    uint32_t front = 0, back = 2;
    uint64_t frameSequence = 0;

    Mapping(const Layout &config, void *memory) : layout(config), base(static_cast<uint8_t *>(memory)) {}
    ~Mapping() { munmap(base, layout.bytes); }
    Mailbox &mailbox() { return *reinterpret_cast<Mailbox *>(base); }
    uint8_t *slot(uint32_t index) { return base + layout.page + layout.slot * index; }
};

std::shared_ptr<Mapping> mapRegion(int file, const Layout &layout, bool owner)
{
    struct stat status{};
    if (fstat(file, &status) || status.st_uid != geteuid() || (status.st_mode & 077) ||
        status.st_size != static_cast<off_t>(layout.bytes)) return {};
    void *base = mmap(nullptr, layout.bytes, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (base == MAP_FAILED) return {};
    auto mapping = std::make_shared<Mapping>(layout, base);
    if (owner) {
        new (base) Mailbox;
        if (layout.slot && mprotect(mapping->slot(0), layout.bytes - layout.page, PROT_READ)) return {};
    }
    return mapping;
}

struct Endpoint {
    Descriptor socket;
    std::shared_ptr<Mapping> mapping;
    const uint64_t generation;
    const bool owner;
    uint64_t sent = 0, received = 0;
    bool alive = true, notifyFrame = false;
    std::deque<ControlMessage> outgoing;
    std::optional<Packet> active;
    ChildLease child; // of the owner's side
    Header incoming;
    ControlMessage message;
    size_t read = 0;

    Endpoint(Descriptor fd, std::shared_ptr<Mapping> surface, uint64_t epoch, bool ownerSide) :
        socket(std::move(fd)), mapping(std::move(surface)), generation(epoch), owner(ownerSide) {}
    ~Endpoint() { invalidate(); }

    bool open() const noexcept { return alive; }
    bool wantsWrite() const noexcept { return open() && (active || notifyFrame || !outgoing.empty()); }

    void invalidate() noexcept
    {
        // Keep the descriptor number reserved until the caller has removed
        // its notifiers and destroys or explicitly closes the channel.
        if (std::exchange(alive, false)) shutdown(socket.fd, SHUT_RDWR);
    }

    bool flush()
    {
        size_t remaining = ioBudget;
        for (unsigned step = 0; step < ioCalls && remaining && wantsWrite(); ++step) {
            if (!active) {
                if (sent == UINT64_MAX) { invalidate(); break; }
                active.emplace();
                auto &packet = *active;
                packet.header.generation = generation;
                packet.header.serial = ++sent;
                // Kind zero is a header-only, coalesced readiness hint.
                if (!std::exchange(notifyFrame, false)) {
                    packet.header.kind = outgoing.front().kind;
                    packet.body = std::move(outgoing.front().data);
                    packet.header.size = static_cast<uint32_t>(packet.body.size());
                    outgoing.pop_front();
                }
            }

            auto &packet = *active;
            const size_t size = sizeof(Header) + packet.body.size();
            iovec pieces[2]{};
            unsigned count = 0;
            size_t budget = remaining;
            if (packet.written < sizeof(Header)) {
                const size_t length = std::min(budget, sizeof(Header) - packet.written);
                pieces[count++] = {reinterpret_cast<uint8_t *>(&packet.header) + packet.written, length};
                budget -= length;
            }
            if (budget && !packet.body.empty()) {
                const size_t offset = packet.written > sizeof(Header) ? packet.written - sizeof(Header) : 0;
                pieces[count++] = {packet.body.data() + offset, std::min(budget, packet.body.size() - offset)};
            }
            msghdr data{};
            data.msg_iov = pieces;
            data.msg_iovlen = count;
            const auto sentNow = sendmsg(socket.fd, &data, 0);
            if (sentNow > 0) {
                packet.written += static_cast<size_t>(sentNow);
                remaining -= static_cast<size_t>(sentNow);
                if (packet.written == size) active.reset();
                continue;
            }
            if (sentNow < 0 && errno == EINTR) continue;
            if (sentNow < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            invalidate();
        }
        return open();
    }

    SendResult sendControl(const ControlMessage &control)
    {
        if (!control.kind || control.data.size() > kControlPayload) return SendResult::invalid;
        if (!open()) return SendResult::disconnected;
        if (outgoing.size() + (active && active->header.kind ? 1 : 0) >= maxControls)
            return SendResult::wouldBlock;
        outgoing.push_back(control);
        return flush() ? SendResult::accepted : SendResult::disconnected;
    }

    bool pump(std::vector<ControlMessage> &messages)
    {
        messages.clear();
        size_t remaining = ioBudget;
        for (unsigned step = 0; open() && step < ioCalls && remaining && messages.size() < maxControls; ++step) {
            const bool readingHeader = read < sizeof(Header);
            auto *target = readingHeader ? reinterpret_cast<char *>(&incoming) + read :
                                           message.data.data() + read - sizeof(Header);
            const size_t need = readingHeader ? sizeof(Header) - read : sizeof(Header) + incoming.size - read;
            const auto count = recv(socket.fd, target, std::min(need, remaining), 0);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (count <= 0) { invalidate(); break; }

            read += static_cast<size_t>(count);
            remaining -= static_cast<size_t>(count);
            if (readingHeader && read == sizeof(Header)) {
                if (incoming.protocol != version || incoming.generation != generation || incoming.reserved ||
                    incoming.size > kControlPayload || received == UINT64_MAX || incoming.serial != received + 1 ||
                    (!incoming.kind && (!owner || incoming.size))) {
                    invalidate();
                    break;
                }
                message.kind = incoming.kind;
                message.data.resize(incoming.size);
            }
            if (read == sizeof(Header) + incoming.size) {
                received = incoming.serial;
                if (message.kind) messages.push_back(std::move(message));
                message = {};
                incoming = {};
                read = 0;
            }
        }
        return flush();
    }
};

} // namespace detail

FrameLease::FrameLease(std::shared_ptr<detail::Mapping> mapping, FrameView frame) :
    mapping_(std::move(mapping)), frame_(frame) {}

FrameLease::~FrameLease() { release(); }

FrameLease::FrameLease(FrameLease &&other) noexcept :
    mapping_(std::move(other.mapping_)), frame_(std::exchange(other.frame_, {})) {}

FrameLease &FrameLease::operator=(FrameLease &&other) noexcept
{
    if (this != &other) {
        release();
        mapping_ = std::move(other.mapping_);
        frame_ = std::exchange(other.frame_, {});
    }
    return *this;
}

void FrameLease::release() noexcept
{
    if (mapping_) mapping_->held.store(false, std::memory_order_release);
    mapping_.reset();
    frame_ = {};
}

OwnerChannel::OwnerChannel() = default;
OwnerChannel::~OwnerChannel() = default;
OwnerChannel::OwnerChannel(OwnerChannel &&) noexcept = default;
OwnerChannel &OwnerChannel::operator=(OwnerChannel &&) noexcept = default;

OwnerChannel OwnerChannel::spawn(const SpawnOptions &options, std::string &error)
{
    error.clear();
    auto layout = options.scanout ? layoutFor(1, 1, 1000) : layoutFor(options.width, options.height, options.refreshMilliHz);
    if (!layout) { error = "Invalid library output geometry or refresh rate"; return {}; }
    if (options.scanout) layout->withoutPixels();
    const bool launched = !options.launcher.empty();
    const auto path = options.executable.empty() ? processPath(getpid()) : options.executable;
    const auto expected = expectedCode(path);
    if (!expected.value) { error = "Cannot identify signed library executable"; return {}; }
    const auto service = options.service ? expectedCode(options.launcher) : CFObject<SecRequirementRef>{};
    if (options.service && !service.value) { error = "Cannot identify the signed owner"; return {}; }

    Rendezvous rendezvous;
    if (!rendezvous.create()) { error = "Cannot create library enrollment socket"; return {}; }
    auto file = createRegion(*layout);
    auto mapping = file.fd < 0 ? nullptr : detail::mapRegion(file.fd, *layout, true);
    if (!mapping) { error = "Cannot allocate library surfaces"; return {}; }

    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) { error = "Cannot create library bootstrap"; return {}; }
    Descriptor bootstrap(pair[0]), inherited(pair[1]);
    if (!prepareSocket(bootstrap.fd) || !prepareSocket(inherited.fd)) {
        error = "Cannot configure library bootstrap";
        return {};
    }

    Hello hello;
    hello.size = sizeof(hello);
    do { arc4random_buf(&hello.generation, sizeof(hello.generation)); } while (!hello.generation);
    arc4random_buf(hello.challenge.data(), hello.challenge.size());
    hello.width = layout->width;
    hello.height = layout->height;
    hello.refreshMilliHz = layout->refreshMilliHz;
    hello.scanout = options.scanout;
    std::memcpy(hello.address.data(), rendezvous.address.sun_path, hello.address.size());

    const auto deadline = Clock::now() + std::chrono::seconds(launched ? 60 : 5);
    pid_t pid = -1;
    ChildLease child;
    const int launchError = launch(path, options, rendezvous.address.sun_path, inherited.fd, pid, child);
    inherited.reset();
    if (launchError) {
        error = std::string("Cannot start library client: ") + std::strerror(launchError);
        return {};
    }
    if (!launched && !transfer(bootstrap.fd, &hello, nullptr, sizeof(hello), deadline)) {
        error = "Cannot send library bootstrap";
        return {};
    }

    Descriptor socket;
    // Keep the private bootstrap open for liveness while the child enrolls.
    // The client keeps its endpoint open until it has mapped the surfaces.
    while (waitForEnrollment(rendezvous.listener.fd, bootstrap.fd, deadline)) {
        const int accepted = accept(rendezvous.listener.fd, nullptr, nullptr);
        if (accepted < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        socket.reset(accepted);
        if (!prepareSocket(socket.fd)) break;
        const pid_t peer = launched ? peerOf(socket.fd) : pid;
        if ((launched && !(options.service ? childOfService(peer, service.value) : parentOf(peer) == pid)) ||
            !authenticate(socket.fd, peer, expected.value)) {
            socket.reset();
            continue;
        }
        if (launched && !transfer(socket.fd, &hello, nullptr, sizeof(hello), deadline)) break;

        Hello answer;
        if (!transfer(socket.fd, nullptr, &answer, sizeof(answer), deadline) ||
            timingsafe_bcmp(&answer, &hello, sizeof(hello)) ||
            !giveRegion(socket.fd, file.fd, deadline)) break;
        const uint8_t ready = 'A';
        uint8_t confirmation = 0;
        if (!transfer(socket.fd, nullptr, &confirmation, sizeof(confirmation), deadline) ||
            confirmation != ready) break;
        OwnerChannel owner;
        owner.endpoint_ = std::make_unique<detail::Endpoint>(
            std::move(socket), std::move(mapping), hello.generation, true);
        owner.endpoint_->child = std::move(child);
        return owner;
    }
    error = "Library client authentication or enrollment failed";
    return {};
}

OwnerChannel::operator bool() const noexcept { return endpoint_ && endpoint_->open(); }
int OwnerChannel::eventFd() const noexcept { return *this ? endpoint_->socket.fd : -1; }
bool OwnerChannel::wantsWrite() const noexcept { return *this && endpoint_->wantsWrite(); }
bool OwnerChannel::pump(std::vector<ControlMessage> &messages)
{
    if (endpoint_) return endpoint_->pump(messages);
    messages.clear();
    return false;
}
SendResult OwnerChannel::sendControl(const ControlMessage &message)
{
    return endpoint_ ? endpoint_->sendControl(message) : SendResult::disconnected;
}
unsigned OwnerChannel::children() noexcept { return runningChildren; }

void OwnerChannel::close() noexcept
{
    endpoint_.reset();
}

bool OwnerChannel::frameAvailable() const noexcept
{
    if (!*this || !endpoint_->mapping->layout.slot) return false;
    const auto &mapping = endpoint_->mapping;
    return !mapping->held.load(std::memory_order_acquire) &&
           (mapping->mailbox().middle.load(std::memory_order_acquire) & dirty) != 0;
}

FrameLease OwnerChannel::acquireLatest()
{
    if (!frameAvailable()) return {};
    const auto &mapping = endpoint_->mapping;

    // Swapping returns the current middle, including a publication that
    // replaced the observed one. Only the old front becomes writable again.
    const uint32_t prior = mapping->mailbox().middle.exchange(mapping->front, std::memory_order_acq_rel);
    if (prior < dirty || prior > dirty + 2 || (prior & ~dirty) == mapping->front) {
        endpoint_->invalidate();
        return {};
    }
    mapping->front = prior & ~dirty;
    const auto *slot = mapping->slot(mapping->front);
    SlotHeader header;
    std::memcpy(&header, slot, sizeof(header));
    if (header.sequence <= mapping->frameSequence) { endpoint_->invalidate(); return {}; }
    mapping->frameSequence = header.sequence;
    const auto &format = mapping->layout;
    mapping->held.store(true, std::memory_order_relaxed);
    return FrameLease(mapping, {slot + slotPixelOffset, format.width, format.height, format.stride,
                                header.sequence, size_t(format.stride) * format.height, header.revision});
}

ClientChannel::ClientChannel() = default;
ClientChannel::~ClientChannel() = default;
ClientChannel::ClientChannel(ClientChannel &&) noexcept = default;
ClientChannel &ClientChannel::operator=(ClientChannel &&) noexcept = default;

ClientChannel ClientChannel::connectFromArguments(int argc, char *const *argv,
                                                  std::string &error,
                                                  const std::string &expectedOwnerExecutable)
{
    error.clear();
    if (argc < 2 || !argv || !argv[1] || std::strcmp(argv[1], kClientArgument)) {
        error = "Missing library client argument";
        return {};
    }

    const char *meeting = std::getenv(enrollment);
    // As long as the owner waits. Both read the other's signature from the app's disk, which may be busy.
    const auto deadline = Clock::now() + std::chrono::seconds(meeting ? 60 : 5);
    sockaddr_un address{};
    address.sun_len = sizeof(address);
    address.sun_family = AF_UNIX;
    Descriptor bootstrap(meeting ? ::socket(AF_UNIX, SOCK_STREAM, 0) : bootstrapFd);
    // Behind a launcher, Ready is the parent of the parent.
    const pid_t parent = meeting ? parentOf(getppid()) : getppid();
    if (meeting && (strlcpy(address.sun_path, meeting, sizeof(address.sun_path)) >= sizeof(address.sun_path) ||
                    !prepareSocket(bootstrap.fd) || !connectDeadline(bootstrap.fd, address, deadline))) {
        error = "Cannot reach the library owner";
        return {};
    }
    const auto expected = expectedCode(expectedOwnerExecutable.empty() ? processPath(getpid()) : expectedOwnerExecutable);
    Hello hello;
    if (!prepareSocket(bootstrap.fd) || !authenticate(bootstrap.fd, parent, expected.value) ||
        !transfer(bootstrap.fd, nullptr, &hello, sizeof(hello), deadline) ||
        hello.protocol != version || hello.size != sizeof(hello) || !hello.generation || hello.scanout > 1 ||
        !hello.address[0] || hello.address.back()) {
        error = "Library owner authentication or bootstrap failed";
        return {};
    }
    auto layout = layoutFor(hello.width, hello.height, hello.refreshMilliHz);
    if (!layout) { error = "Invalid library bootstrap geometry"; return {}; }
    if (hello.scanout) layout->withoutPixels();

    std::memcpy(address.sun_path, hello.address.data(), hello.address.size());
    Descriptor socket(meeting ? std::exchange(bootstrap.fd, -1) : ::socket(AF_UNIX, SOCK_STREAM, 0));
    if ((!meeting && (!prepareSocket(socket.fd) || !connectDeadline(socket.fd, address, deadline) ||
                      !authenticate(socket.fd, parent, expected.value))) ||
        !transfer(socket.fd, &hello, nullptr, sizeof(hello), deadline)) {
        error = "Cannot enroll with library owner";
        return {};
    }

    const auto file = takeRegion(socket.fd, deadline);
    auto mapping = file.fd < 0 ? nullptr : detail::mapRegion(file.fd, *layout, false);
    const uint8_t ready = 'A';
    if (!mapping || mapping->mailbox().middle.load(std::memory_order_acquire) != 1 ||
        !transfer(socket.fd, &ready, nullptr, sizeof(ready), deadline)) {
        error = "Cannot map library surfaces";
        return {};
    }

    ClientChannel client;
    client.endpoint_ = std::make_unique<detail::Endpoint>(
        std::move(socket), std::move(mapping), hello.generation, false);
    return client;
}

ClientChannel::operator bool() const noexcept { return endpoint_ && endpoint_->open(); }
int ClientChannel::eventFd() const noexcept { return *this ? endpoint_->socket.fd : -1; }
bool ClientChannel::wantsWrite() const noexcept { return *this && endpoint_->wantsWrite(); }
bool ClientChannel::pump(std::vector<ControlMessage> &messages)
{
    if (endpoint_) return endpoint_->pump(messages);
    messages.clear();
    return false;
}
SendResult ClientChannel::sendControl(const ControlMessage &message)
{
    return endpoint_ ? endpoint_->sendControl(message) : SendResult::disconnected;
}
bool ClientChannel::scanout() const noexcept { return *this && !endpoint_->mapping->layout.slot; }
uint32_t ClientChannel::width() const noexcept { return *this ? endpoint_->mapping->layout.width : 0; }
uint32_t ClientChannel::height() const noexcept { return *this ? endpoint_->mapping->layout.height : 0; }
uint32_t ClientChannel::refreshMilliHz() const noexcept
{
    return *this ? endpoint_->mapping->layout.refreshMilliHz : 0;
}
void ClientChannel::close() noexcept
{
    endpoint_.reset();
}

bool ClientChannel::publish(FrameView frame)
{
    if (!*this) return false;
    auto &mapping = *endpoint_->mapping;
    const auto &format = mapping.layout;
    if (!format.slot) return false;
    const size_t row = size_t(format.width) * 4;
    if (!frame.pixels || frame.width != format.width || frame.height != format.height ||
        frame.stride < row || frame.stride > maxSlotBytes ||
        frame.size < uint64_t(frame.stride) * (frame.height - 1) + row) return false;
    if (mapping.frameSequence == UINT64_MAX) { endpoint_->invalidate(); return false; }

    auto *slot = mapping.slot(mapping.back);
    if (frame.stride == row && format.stride == row)
        std::memcpy(slot + slotPixelOffset, frame.pixels, size_t(frame.height) * row);
    else for (uint32_t y = 0; y < frame.height; ++y)
        std::memcpy(slot + slotPixelOffset + size_t(format.stride) * y, frame.pixels + size_t(frame.stride) * y, row);
    const SlotHeader header{++mapping.frameSequence, frame.revision};
    std::memcpy(slot, &header, sizeof(header));

    // The exchange publishes every row and obtains a slot that the consumer
    // has either released or never acquired. An unread frame can be replaced.
    const uint32_t prior = mapping.mailbox().middle.exchange(mapping.back | dirty, std::memory_order_acq_rel);
    const uint32_t next = prior & ~dirty;
    if (next > 2 || next == mapping.back) { endpoint_->invalidate(); return false; }
    mapping.back = next;
    // The consumer either took the previous frame before this exchange
    // or still has a wake for it. In the latter case the wake already
    // covers this replacement. Never queue a hint per discarded image.
    if (!(prior & dirty)) endpoint_->notifyFrame = true;
    return endpoint_->flush();
}

} // namespace ready::library

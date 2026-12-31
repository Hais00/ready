/* SPDX-License-Identifier: GPL-3.0-only */
// ARM64 Ready process adapter for wine-frame-handoff-v1 attempt09's real
// RHGHostExternalFrameHandoffCallback. The app forwards a local IOSurface Mach
// right and metadata; only the separate x86_64 service reads/locks/copies bytes.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <ReadyHostedView.h>
#import <RHGWineProtocol.h>
#import <servers/bootstrap.h>
#import <bsm/libbsm.h>
#import <libproc.h>
#import <mach/mach.h>
#import <spawn.h>

#include "ready_iosurface_upload_client.h"

#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kClientCreated = 1;
constexpr uint32_t kClientRunning = 2;
constexpr uint32_t kClientClosing = 3;
constexpr uint32_t kClientStopped = 4;
constexpr uint32_t kClientQuarantined = 5;
constexpr uint32_t kMaxRHGStopWaitMilliseconds = 30000;

int hexNibble(char value) noexcept {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

bool parseHex(const char *text, uint8_t *out, size_t bytes) noexcept {
    if (!text || !out || std::strlen(text) != bytes * 2) return false;
    for (size_t i = 0; i < bytes; ++i) {
        const int high = hexNibble(text[i * 2]);
        const int low = hexNibble(text[i * 2 + 1]);
        if (high < 0 || low < 0) return false;
        out[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

std::string hexBytes(const uint8_t *bytes, size_t length) {
    static const char digits[] = "0123456789abcdef";
    std::string result(length * 2, '0');
    for (size_t i = 0; i < length; ++i) {
        result[i * 2] = digits[(bytes[i] >> 4) & 0xf];
        result[i * 2 + 1] = digits[bytes[i] & 0xf];
    }
    return result;
}

bool validString(const char *value, size_t size) noexcept {
    if (!value || !size) return false;
    const size_t length = strnlen(value, size);
    return length > 0 && length < size;
}

bool fileHashMatches(const char *path, const char *expectedHex) noexcept {
    if (!validString(path, READY_IOSURFACE_UPLOAD_PATH_BYTES) || !expectedHex ||
        std::strlen(expectedHex) != CC_SHA256_DIGEST_LENGTH * 2)
        return false;
    uint8_t expected[CC_SHA256_DIGEST_LENGTH]{};
    if (!parseHex(expectedHex, expected, sizeof(expected))) return false;
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat before{}, after{};
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) ||
        before.st_uid != getuid() || (before.st_mode & 0022) != 0 || before.st_size <= 0 ||
        before.st_size > 512 * 1024 * 1024) {
        ::close(fd); return false;
    }
    CC_SHA256_CTX context;
    if (!CC_SHA256_Init(&context)) { ::close(fd); return false; }
    unsigned char chunk[64 * 1024];
    bool ok = false;
    for (;;) {
        const ssize_t count = ::read(fd, chunk, sizeof(chunk));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) break;
        if (count == 0) {
            unsigned char digest[CC_SHA256_DIGEST_LENGTH]{};
            if (CC_SHA256_Final(digest, &context) && ::fstat(fd, &after) == 0 &&
                before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
                before.st_size == after.st_size &&
                std::memcmp(digest, expected, sizeof(digest)) == 0)
                ok = true;
            break;
        }
        if (!CC_SHA256_Update(&context, chunk, static_cast<CC_LONG>(count))) break;
    }
    ::close(fd);
    return ok;
}

bool processBirth(pid_t pid, uint64_t *seconds, uint64_t *microseconds) noexcept {
    if (pid <= 0 || !seconds || !microseconds) return false;
    struct proc_bsdinfo info{};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) ||
        info.pbi_pid != static_cast<uint32_t>(pid) || info.pbi_uid != getuid() ||
        info.pbi_start_tvsec == 0)
        return false;
    *seconds = info.pbi_start_tvsec;
    *microseconds = info.pbi_start_tvusec;
    return true;
}

bool writeExact(int fd, const void *source, size_t length) noexcept {
    const auto *bytes = static_cast<const uint8_t *>(source);
    size_t offset = 0;
    while (offset < length) {
        const ssize_t written = ::write(fd, bytes + offset, length - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        offset += static_cast<size_t>(written);
    }
    return true;
}

ReadyIOSurfaceUploadStatus validateClientConfig(
    const ReadyIOSurfaceUploadClientConfig *config) noexcept {
    if (!config || config->struct_size != sizeof(*config) ||
        !validString(config->service_binary_path, sizeof(config->service_binary_path)) ||
        !validString(config->service_binary_sha256, sizeof(config->service_binary_sha256)) ||
        std::strlen(config->service_binary_sha256) != CC_SHA256_DIGEST_LENGTH * 2 ||
        !fileHashMatches(config->service_binary_path, config->service_binary_sha256))
        return READY_IOSURFACE_UPLOAD_INVALID;
    const ReadyIOSurfaceUploadBootstrapConfig &service = config->service;
    if (service.struct_size != sizeof(service) ||
        service.version != READY_IOSURFACE_UPLOAD_VERSION ||
        service.mode == READY_IOSURFACE_UPLOAD_MODE_INVALID ||
        service.maximum_inflight != READY_IOSURFACE_UPLOAD_MAX_INFLIGHT ||
        !service.context_generation || !service.connection_generation ||
        !service.control_session_id || !service.server_generation || !service.output_generation ||
        !service.expected_vendor_id || service.queue_family_index == UINT32_MAX ||
        !service.width || !service.height || service.width > 8192 || service.height > 8192 ||
        static_cast<uint64_t>(service.width) * service.height > 33554432ull ||
        !service.maximum_frame_bytes ||
        service.maximum_frame_bytes > READY_IOSURFACE_UPLOAD_MAX_FRAME_BYTES ||
        service.pixel_format < READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_UNORM ||
        service.pixel_format > READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_SRGB ||
        !validString(service.private_loader_path, sizeof(service.private_loader_path)) ||
        !validString(service.private_loader_sha256, sizeof(service.private_loader_sha256)) ||
        !validString(service.private_icd_path, sizeof(service.private_icd_path)) ||
        !validString(service.private_icd_sha256, sizeof(service.private_icd_sha256)) ||
        !validString(service.private_icd_manifest_path, sizeof(service.private_icd_manifest_path)) ||
        !validString(service.private_icd_manifest_sha256, sizeof(service.private_icd_manifest_sha256)))
        return READY_IOSURFACE_UPLOAD_INVALID;
    if (service.mode != READY_IOSURFACE_UPLOAD_MODE_EXPLICIT_CPU_DIAGNOSTIC ||
        service.capability_flags != 0 ||
        service.expected_device_type != READY_IOSURFACE_UPLOAD_VK_DEVICE_TYPE_CPU ||
        service.presentation_export != 0)
        return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    if (config->rpc_send_timeout_ms == 0 || config->rpc_send_timeout_ms > 3000 ||
        config->rpc_reply_timeout_ms == 0 || config->rpc_reply_timeout_ms > 5000 ||
        config->stop_timeout_ms == 0 || config->stop_timeout_ms > kMaxRHGStopWaitMilliseconds)
        return READY_IOSURFACE_UPLOAD_INVALID;
    return READY_IOSURFACE_UPLOAD_OK;
}

bool spawnPrivateX86Uploader(const ReadyIOSurfaceUploadClientConfig &clientConfig,
                             ReadyIOSurfaceUploadBootstrapConfig *service,
                             pid_t *outPID) {
    if (!service || !outPID) return false;
    int pipes[2] = {-1, -1};
    if (::pipe(pipes) != 0) return false;
    (void)::fcntl(pipes[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(pipes[1], F_SETFD, FD_CLOEXEC);
    const int childConfigFD = ::fcntl(pipes[0], F_DUPFD_CLOEXEC, 10);
    if (childConfigFD < 0) {
        ::close(pipes[0]); ::close(pipes[1]); return false;
    }
    ::close(pipes[0]);
    pipes[0] = -1;

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        ::close(pipes[1]); ::close(childConfigFD); return false;
    }
    if (posix_spawnattr_init(&attributes) != 0) {
        posix_spawn_file_actions_destroy(&actions);
        ::close(pipes[1]); ::close(childConfigFD); return false;
    }
    bool configured = posix_spawn_file_actions_adddup2(&actions, childConfigFD, 3) == 0 &&
        posix_spawn_file_actions_addclose(&actions, pipes[1]) == 0 &&
        posix_spawn_file_actions_addclose(&actions, childConfigFD) == 0;
    cpu_type_t preference = CPU_TYPE_X86_64;
    size_t preferenceCount = 1;
    configured = configured &&
        posix_spawnattr_setbinpref_np(&attributes, 1, &preference, &preferenceCount) == 0 &&
        preferenceCount == 1;
    if (!configured) {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        ::close(pipes[1]); ::close(childConfigFD); return false;
    }

    std::vector<std::string> environmentStrings = {
        "PATH=/usr/bin:/bin", "LC_ALL=C",
        std::string("VK_DRIVER_FILES=") + service->private_icd_manifest_path,
        std::string("VK_ICD_FILENAMES=") + service->private_icd_manifest_path,
    };
    std::vector<char *> environment;
    environment.reserve(environmentStrings.size() + 1);
    for (std::string &entry : environmentStrings)
        environment.push_back(const_cast<char *>(entry.c_str()));
    environment.push_back(nullptr);
    char *arguments[] = {const_cast<char *>(clientConfig.service_binary_path),
                         const_cast<char *>("--bootstrap-fd=3"), nullptr};
    pid_t pid = 0;
    const int spawned = posix_spawn(&pid, clientConfig.service_binary_path,
        &actions, &attributes, arguments, environment.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    ::close(childConfigFD);
    if (spawned != 0 || pid <= 0) { ::close(pipes[1]); return false; }
    *outPID = pid;
    std::memset(service->data_socket_path, 0, sizeof(service->data_socket_path));
    std::memset(service->memory_lease_socket_path, 0, sizeof(service->memory_lease_socket_path));
    std::memset(service->memory_lease_descriptor_path, 0, sizeof(service->memory_lease_descriptor_path));
    const bool wroteConfig = writeExact(pipes[1], service, sizeof(*service));
    ::close(pipes[1]);
    if (!wroteConfig) {
        (void)::kill(pid, SIGTERM);
        return false;
    }
    return true;
}

} // namespace

struct ReadyIOSurfaceUploadClientOpaque {
    std::mutex mutex;
    std::condition_variable condition;
    ReadyIOSurfaceUploadClientConfig config{};
    ReadyIOSurfaceUploadBootstrapConfig service{};
    mach_port_t servicePort = MACH_PORT_NULL;
    pid_t childPID = 0;
    uint64_t childStartSeconds = 0;
    uint64_t childStartMicroseconds = 0;
    std::atomic<uint64_t> requestID{0};
    std::atomic<int> childPIDVersion{0};
    uint32_t state = kClientCreated;
    uint32_t callbacksInFlight = 0;
    uint64_t lastAcceptedFrameID = 0;
    bool startupFailed = false;
    ReadyIOSurfaceUploadClientStats stats{};
};

namespace {

bool childStillSame(ReadyIOSurfaceUploadClientOpaque *client) noexcept {
    if (!client || client->childPID <= 0) return false;
    uint64_t seconds = 0, microseconds = 0;
    return processBirth(client->childPID, &seconds, &microseconds) &&
        seconds == client->childStartSeconds && microseconds == client->childStartMicroseconds;
}

bool reapFailedStart(ReadyIOSurfaceUploadClientOpaque *client) noexcept {
    if (!client || client->childPID <= 0) return true;
    const pid_t pid = client->childPID;
    (void)::kill(pid, SIGTERM);
    const auto termDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int waitStatus = 0;
    while (std::chrono::steady_clock::now() < termDeadline) {
        const pid_t result = ::waitpid(pid, &waitStatus, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
            client->childPID = 0;
            return true;
        }
        if (result < 0 && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)::kill(pid, SIGKILL);
    const auto killDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < killDeadline) {
        const pid_t result = ::waitpid(pid, &waitStatus, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
            client->childPID = 0;
            return true;
        }
        if (result < 0 && errno != EINTR) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

void failStart(ReadyIOSurfaceUploadClientOpaque *client,
               ReadyIOSurfaceUploadClientRef *outClient) noexcept {
    if (reapFailedStart(client)) {
        if (client && client->servicePort != MACH_PORT_NULL) {
            (void)mach_port_deallocate(mach_task_self(), client->servicePort);
            client->servicePort = MACH_PORT_NULL;
        }
        delete client;
        return;
    }
    client->startupFailed = true;
    client->state = kClientQuarantined;
    client->stats.state = kClientQuarantined;
    if (outClient) *outClient = client; // Keep child/config ownership on cleanup uncertainty.
}

void copySessionIdentity(const ReadyIOSurfaceUploadBootstrapConfig &config,
                         ReadyIOSurfaceUploadFrameMetadata *frame) {
    std::memcpy(frame->session_id, config.session_id, sizeof(frame->session_id));
    frame->context_generation = config.context_generation;
    frame->connection_generation = config.connection_generation;
    frame->control_session_id = config.control_session_id;
    frame->server_generation = config.server_generation;
    frame->output_generation = config.output_generation;
}

bool mapRHGFormat(const RHGExternalFrameMetadata &metadata,
                  uint32_t *canonical, uint32_t *iosurface) noexcept {
    if (!canonical || !iosurface) return false;
    if (metadata.pixelFormat == RHG_FRAME_FORMAT_BGRA8) {
        *canonical = (metadata.flags & RHG_FRAME_FLAG_SRGB)
            ? READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_SRGB
            : READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_UNORM;
        *iosurface = static_cast<uint32_t>('BGRA');
        return true;
    }
    if (metadata.pixelFormat == RHG_FRAME_FORMAT_RGBA8) {
        *canonical = (metadata.flags & RHG_FRAME_FLAG_SRGB)
            ? READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_SRGB
            : READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_UNORM;
        *iosurface = static_cast<uint32_t>('RGBA');
        return true;
    }
    return false;
}

ReadyIOSurfaceUploadStatus sendRPC(ReadyIOSurfaceUploadClientOpaque *client,
                                   uint32_t operation,
                                   const ReadyIOSurfaceUploadFrameMetadata &frame,
                                   IOSurfaceRef surface,
                                   uint64_t *bytesCopied) {
    if (bytesCopied) *bytesCopied = 0;
    if (!client || client->servicePort == MACH_PORT_NULL) return READY_IOSURFACE_UPLOAD_STOPPED;
    mach_port_t replyPort = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &replyPort) != KERN_SUCCESS)
        return READY_IOSURFACE_UPLOAD_BUSY;
    mach_port_t surfacePort = MACH_PORT_NULL;
    if (operation == READY_IOSURFACE_UPLOAD_FRAME) {
        surfacePort = IOSurfaceCreateMachPort(surface);
        if (surfacePort == MACH_PORT_NULL) {
            (void)mach_port_mod_refs(mach_task_self(), replyPort, MACH_PORT_RIGHT_RECEIVE, -1);
            return READY_IOSURFACE_UPLOAD_UNSUPPORTED;
        }
    }

    const uint64_t id = client->requestID.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!id || id == UINT64_MAX) {
        if (surfacePort != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), surfacePort);
        (void)mach_port_mod_refs(mach_task_self(), replyPort, MACH_PORT_RIGHT_RECEIVE, -1);
        return READY_IOSURFACE_UPLOAD_STOPPED;
    }
    ReadyIOSurfaceUploadMachRequest request{};
    request.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                              MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                               MACH_MSGH_BITS_COMPLEX;
    request.header.msgh_size = sizeof(request);
    request.header.msgh_remote_port = client->servicePort;
    request.header.msgh_local_port = replyPort;
    request.body.msgh_descriptor_count = operation == READY_IOSURFACE_UPLOAD_FRAME ? 1 : 0;
    if (surfacePort != MACH_PORT_NULL) {
        request.surface.name = surfacePort;
        request.surface.disposition = MACH_MSG_TYPE_MOVE_SEND;
        request.surface.type = MACH_MSG_PORT_DESCRIPTOR;
    }
    request.magic = READY_IOSURFACE_UPLOAD_MAGIC;
    request.version = READY_IOSURFACE_UPLOAD_VERSION;
    request.operation = operation;
    request.request_id = id;
    std::memcpy(request.nonce, client->service.nonce, sizeof(request.nonce));
    request.frame = frame;

    const kern_return_t sent = mach_msg(&request.header,
        MACH_SEND_MSG | MACH_SEND_TIMEOUT, request.header.msgh_size, 0,
        MACH_PORT_NULL, client->config.rpc_send_timeout_ms, MACH_PORT_NULL);
    if (sent != KERN_SUCCESS) {
        if (surfacePort != MACH_PORT_NULL)
            (void)mach_port_deallocate(mach_task_self(), surfacePort);
        (void)mach_port_mod_refs(mach_task_self(), replyPort, MACH_PORT_RIGHT_RECEIVE, -1);
        return sent == MACH_SEND_TIMED_OUT ? READY_IOSURFACE_UPLOAD_RETRY
                                            : READY_IOSURFACE_UPLOAD_BUSY;
    }

    struct ReceivedReply {
        ReadyIOSurfaceUploadMachReply reply{};
        mach_msg_max_trailer_t trailer{};
    } receivedReply{};
    const mach_msg_option_t receiveOptions = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
        MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    const kern_return_t received = mach_msg(&receivedReply.reply.header,
        receiveOptions, 0, sizeof(receivedReply), replyPort,
        client->config.rpc_reply_timeout_ms, MACH_PORT_NULL);
    (void)mach_port_mod_refs(mach_task_self(), replyPort, MACH_PORT_RIGHT_RECEIVE, -1);
    if (received != KERN_SUCCESS) return READY_IOSURFACE_UPLOAD_RETRY;
    ReadyIOSurfaceUploadMachReply &reply = receivedReply.reply;
    const size_t trailerOffset = round_msg(reply.header.msgh_size);
    if (trailerOffset + sizeof(mach_msg_audit_trailer_t) > sizeof(receivedReply))
        return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    const auto *audit = reinterpret_cast<const mach_msg_audit_trailer_t *>(
        reinterpret_cast<const uint8_t *>(&receivedReply) + trailerOffset);
    const pid_t auditedPID = audit_token_to_pid(audit->msgh_audit);
    const uid_t auditedEUID = audit_token_to_euid(audit->msgh_audit);
    const int auditedPIDVersion = audit_token_to_pidversion(audit->msgh_audit);
    uint64_t childStartSeconds = 0, childStartMicroseconds = 0;
    const int expectedPIDVersion = client->childPIDVersion.load(std::memory_order_acquire);
    const bool firstAuthenticatedHello = operation == READY_IOSURFACE_UPLOAD_HELLO &&
                                         expectedPIDVersion == 0;
    const bool childBound = audit->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 &&
        audit->msgh_trailer_size >= sizeof(*audit) && auditedEUID == geteuid() &&
        client->childPID > 0 && auditedPID == client->childPID && auditedPIDVersion > 0 &&
        processBirth(auditedPID, &childStartSeconds, &childStartMicroseconds) &&
        childStartSeconds == client->childStartSeconds &&
        childStartMicroseconds == client->childStartMicroseconds &&
        (firstAuthenticatedHello || auditedPIDVersion == expectedPIDVersion);
    if (!childBound) return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    if (firstAuthenticatedHello) {
        int zero = 0;
        if (!client->childPIDVersion.compare_exchange_strong(
                zero, auditedPIDVersion, std::memory_order_release,
                std::memory_order_relaxed))
            return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    }
    if (reply.header.msgh_size != sizeof(reply) ||
        (reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
        reply.magic != READY_IOSURFACE_UPLOAD_MAGIC ||
        reply.version != READY_IOSURFACE_UPLOAD_VERSION ||
        reply.operation != operation || reply.request_id != id ||
        reply.connection_generation != client->service.connection_generation ||
        reply.control_session_id != client->service.control_session_id ||
        reply.server_generation != client->service.server_generation ||
        reply.output_generation != client->service.output_generation ||
        (operation == READY_IOSURFACE_UPLOAD_FRAME && reply.frame_id != frame.frame_id))
        return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    if (reply.status > READY_IOSURFACE_UPLOAD_QUARANTINED)
        return READY_IOSURFACE_UPLOAD_INVALID;
    const auto status = static_cast<ReadyIOSurfaceUploadStatus>(reply.status);
    if (status == READY_IOSURFACE_UPLOAD_OK && operation == READY_IOSURFACE_UPLOAD_FRAME) {
        if (reply.bytes_copied_into_owned_slots != frame.byte_length)
            return READY_IOSURFACE_UPLOAD_INVALID;
        if (bytesCopied) *bytesCopied = reply.bytes_copied_into_owned_slots;
    } else if (status != READY_IOSURFACE_UPLOAD_OK && reply.bytes_copied_into_owned_slots != 0) {
        return READY_IOSURFACE_UPLOAD_INVALID;
    }
    return status;
}

bool waitForBootstrapService(ReadyIOSurfaceUploadClientOpaque *client) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        const kern_return_t result = bootstrap_look_up(bootstrap_port,
            client->service.bootstrap_service_name, &client->servicePort);
        if (result == BOOTSTRAP_SUCCESS && client->servicePort != MACH_PORT_NULL)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

} // namespace

extern "C" ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_create(
    const ReadyIOSurfaceUploadClientConfig *config,
    ReadyIOSurfaceUploadClientRef *outClient) {
    if (!outClient) return READY_IOSURFACE_UPLOAD_INVALID;
    *outClient = nullptr;
    const auto configStatus = validateClientConfig(config);
    if (configStatus != READY_IOSURFACE_UPLOAD_OK) return configStatus;
    ReadyIOSurfaceUploadClientOpaque *client = new (std::nothrow) ReadyIOSurfaceUploadClientOpaque();
    if (!client) return READY_IOSURFACE_UPLOAD_BUSY;
    client->config = *config;
    client->service = config->service;
    client->stats.struct_size = sizeof(client->stats);
    client->stats.state = kClientCreated;
    uint64_t parentSeconds = 0, parentMicroseconds = 0;
    if (!processBirth(getpid(), &parentSeconds, &parentMicroseconds)) {
        delete client; return READY_IOSURFACE_UPLOAD_UNAUTHORIZED;
    }
    client->service.parent_pid = getpid();
    client->service.parent_euid = geteuid();
    client->service.parent_start_time_sec = parentSeconds;
    client->service.parent_start_time_usec = parentMicroseconds;
    arc4random_buf(client->service.nonce, sizeof(client->service.nonce));
    std::string serviceName = "local.ready.iosurface-upload." +
        hexBytes(client->service.session_id, sizeof(client->service.session_id)) + "." +
        hexBytes(client->service.nonce, 8);
    if (serviceName.size() >= sizeof(client->service.bootstrap_service_name)) {
        delete client; return READY_IOSURFACE_UPLOAD_INVALID;
    }
    std::memset(client->service.bootstrap_service_name, 0,
                sizeof(client->service.bootstrap_service_name));
    std::memcpy(client->service.bootstrap_service_name, serviceName.data(), serviceName.size());

    if (!spawnPrivateX86Uploader(client->config, &client->service, &client->childPID) ||
        !processBirth(client->childPID, &client->childStartSeconds,
                      &client->childStartMicroseconds)) {
        failStart(client, outClient);
        return *outClient ? READY_IOSURFACE_UPLOAD_QUARANTINED : READY_IOSURFACE_UPLOAD_STOPPED;
    }
    if (!waitForBootstrapService(client)) {
        failStart(client, outClient);
        return *outClient ? READY_IOSURFACE_UPLOAD_QUARANTINED : READY_IOSURFACE_UPLOAD_STOPPED;
    }
    ReadyIOSurfaceUploadFrameMetadata hello{};
    copySessionIdentity(client->service, &hello);
    const auto helloStatus = sendRPC(client, READY_IOSURFACE_UPLOAD_HELLO, hello,
                                     nullptr, nullptr);
    if (helloStatus != READY_IOSURFACE_UPLOAD_OK) {
        failStart(client, outClient);
        return *outClient ? READY_IOSURFACE_UPLOAD_QUARANTINED : helloStatus;
    }
    client->state = kClientRunning;
    client->stats.state = kClientRunning;
    *outClient = client;
    return READY_IOSURFACE_UPLOAD_OK;
}

extern "C" uint32_t ready_iosurface_upload_client_frame_handoff_callback(
    void *context, void *opaqueSurface, const RHGExternalFrameMetadata *metadata) {
    auto *client = static_cast<ReadyIOSurfaceUploadClientOpaque *>(context);
    IOSurfaceRef surface = static_cast<IOSurfaceRef>(opaqueSurface);
    if (!client || !surface || !metadata) return RHG_EXTERNAL_FRAME_STOP;
    {
        std::lock_guard<std::mutex> lock(client->mutex);
        if (client->state != kClientRunning)
            return RHG_EXTERNAL_FRAME_STOP;
        if (!childStillSame(client)) {
            client->state = kClientQuarantined;
            client->stats.state = kClientQuarantined;
            client->stats.stopped_or_rejected++;
            client->stats.last_status = READY_IOSURFACE_UPLOAD_QUARANTINED;
            return RHG_EXTERNAL_FRAME_STOP;
        }
        if (client->callbacksInFlight >= READY_IOSURFACE_UPLOAD_MAX_INFLIGHT) {
            client->stats.retry_no_copy++;
            return RHG_EXTERNAL_FRAME_RETRY;
        }
        if (metadata->frameID == 0 || metadata->frameID < client->lastAcceptedFrameID) {
            client->stats.stopped_or_rejected++;
            client->stats.last_status = READY_IOSURFACE_UPLOAD_STALE;
            return RHG_EXTERNAL_FRAME_STOP;
        }
        ++client->callbacksInFlight;
        client->stats.callbacks_started++;
    }

    uint32_t frameFormat = READY_IOSURFACE_UPLOAD_FORMAT_INVALID;
    uint32_t surfaceFormat = 0;
    const bool formatOK = mapRHGFormat(*metadata, &frameFormat, &surfaceFormat);
    const size_t colorLength = strnlen(metadata->colorSpaceName,
                                       sizeof(metadata->colorSpaceName));
    uint64_t producerStartSec = 0, producerStartUsec = 0;
    const bool producerLive = metadata->pid > 0 && processBirth(metadata->pid,
        &producerStartSec, &producerStartUsec) && producerStartSec != 0;
    ReadyIOSurfaceUploadFrameMetadata frame{};
    copySessionIdentity(client->service, &frame);
    frame.frame_id = metadata->frameID;
    frame.window_id = metadata->windowID;
    frame.window_generation = metadata->generation;
    frame.source_metal_registry_id = metadata->sourceDeviceRegistryID;
    frame.producer_process_start_sec = producerStartSec;
    frame.producer_process_start_usec = producerStartUsec;
    frame.producer_pid = metadata->pid;
    frame.producer_pid_version = metadata->processVersion;
    frame.context_id = metadata->contextID;
    frame.surface_id = IOSurfaceGetID(surface);
    frame.width = metadata->width;
    frame.height = metadata->height;
    frame.bytes_per_row = metadata->bytesPerRow;
    frame.pixel_format = frameFormat;
    frame.iosurface_pixel_format = surfaceFormat;
    frame.flags = colorLength > 0 ? READY_IOSURFACE_UPLOAD_FLAG_COLOR_SPACE_KNOWN : 0;
    frame.color_space_name_bytes = static_cast<uint32_t>(colorLength);
    if (colorLength < sizeof(frame.color_space_name))
        std::memcpy(frame.color_space_name, metadata->colorSpaceName, colorLength);
    const uint64_t byteLength = static_cast<uint64_t>(metadata->bytesPerRow) * metadata->height;
    frame.byte_length = byteLength;

    uint32_t result = RHG_EXTERNAL_FRAME_STOP;
    const bool dimensionsMatch = metadata->width == client->service.width &&
        metadata->height == client->service.height && metadata->bytesPerRow > 0 &&
        metadata->bytesPerRow >= metadata->width * 4u &&
        byteLength <= client->service.maximum_frame_bytes &&
        IOSurfaceGetID(surface) == frame.surface_id && IOSurfaceGetWidth(surface) == metadata->width &&
        IOSurfaceGetHeight(surface) == metadata->height &&
        IOSurfaceGetBytesPerRow(surface) == metadata->bytesPerRow &&
        IOSurfaceGetPixelFormat(surface) == surfaceFormat &&
        IOSurfaceGetAllocSize(surface) >= byteLength &&
        IOSurfaceGetAllocSize(surface) <= READY_IOSURFACE_UPLOAD_MAX_FRAME_BYTES;
    if (formatOK && producerLive && colorLength < sizeof(frame.color_space_name) &&
        dimensionsMatch && metadata->sourceDeviceRegistryID == client->service.expected_source_metal_registry_id &&
        !(metadata->flags & ~RHG_FRAME_FLAG_SRGB)) {
        uint64_t copied = 0;
        const ReadyIOSurfaceUploadStatus status = sendRPC(
            client, READY_IOSURFACE_UPLOAD_FRAME, frame, surface, &copied);
        if (status == READY_IOSURFACE_UPLOAD_OK && copied == byteLength) {
            result = RHG_EXTERNAL_FRAME_ACCEPTED;
            std::lock_guard<std::mutex> lock(client->mutex);
            client->stats.accepted_after_owned_copy++;
            client->stats.bytes_acknowledged_copied += copied;
            client->stats.last_frame_id = metadata->frameID;
            client->lastAcceptedFrameID = std::max(client->lastAcceptedFrameID,
                                                   metadata->frameID);
            client->stats.last_status = status;
            client->condition.notify_all();
        } else if (status == READY_IOSURFACE_UPLOAD_RETRY ||
                   status == READY_IOSURFACE_UPLOAD_BUSY) {
            result = RHG_EXTERNAL_FRAME_RETRY;
            std::lock_guard<std::mutex> lock(client->mutex);
            client->stats.retry_no_copy++;
            client->stats.last_status = status;
        } else {
            result = RHG_EXTERNAL_FRAME_STOP;
            std::lock_guard<std::mutex> lock(client->mutex);
            client->stats.stopped_or_rejected++;
            client->stats.last_status = status;
        }
    } else {
        std::lock_guard<std::mutex> lock(client->mutex);
        client->stats.stopped_or_rejected++;
        client->stats.last_status = READY_IOSURFACE_UPLOAD_INVALID;
    }
    {
        std::lock_guard<std::mutex> lock(client->mutex);
        if (client->callbacksInFlight) --client->callbacksInFlight;
        client->condition.notify_all();
    }
    return result;
}

extern "C" ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_get_stats(
    ReadyIOSurfaceUploadClientRef ref, ReadyIOSurfaceUploadClientStats *stats) {
    if (!ref || !stats || stats->struct_size != sizeof(*stats))
        return READY_IOSURFACE_UPLOAD_INVALID;
    std::lock_guard<std::mutex> lock(ref->mutex);
    ref->stats.state = ref->state;
    *stats = ref->stats;
    return READY_IOSURFACE_UPLOAD_OK;
}

extern "C" ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_wait_for_first_owned_copy(
    ReadyIOSurfaceUploadClientRef ref, uint32_t timeoutMilliseconds) {
    if (!ref || timeoutMilliseconds > kMaxRHGStopWaitMilliseconds)
        return READY_IOSURFACE_UPLOAD_INVALID;
    std::unique_lock<std::mutex> lock(ref->mutex);
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeoutMilliseconds);
    while (ref->stats.accepted_after_owned_copy == 0 &&
           ref->stats.stopped_or_rejected == 0) {
        if (ref->state != kClientRunning)
            return ref->state == kClientQuarantined
                ? READY_IOSURFACE_UPLOAD_QUARANTINED : READY_IOSURFACE_UPLOAD_STOPPED;
        if (ref->condition.wait_until(lock, deadline) == std::cv_status::timeout &&
            ref->stats.accepted_after_owned_copy == 0 &&
            ref->stats.stopped_or_rejected == 0)
            return READY_IOSURFACE_UPLOAD_RETRY;
    }
    if (ref->stats.accepted_after_owned_copy == 0)
        return READY_IOSURFACE_UPLOAD_STOPPED;
    return READY_IOSURFACE_UPLOAD_OK;
}

extern "C" ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_stop_and_drain(
    ReadyIOSurfaceUploadClientRef ref, uint32_t timeoutMilliseconds) {
    if (!ref || timeoutMilliseconds > kMaxRHGStopWaitMilliseconds)
        return READY_IOSURFACE_UPLOAD_INVALID;
    {
        std::unique_lock<std::mutex> lock(ref->mutex);
        if (ref->state == kClientStopped) return READY_IOSURFACE_UPLOAD_OK;
        if (ref->state == kClientQuarantined) {
            const bool failedStart = ref->startupFailed;
            lock.unlock();
            // Only a failed service startup with no frames can be released
            // after its exact child is reaped and its bootstrap send right is
            // closed. Device-loss/late-GPU quarantine remains terminal.
            if (!failedStart || !reapFailedStart(ref) || ref->childPID != 0)
                return READY_IOSURFACE_UPLOAD_QUARANTINED;
            if (ref->servicePort != MACH_PORT_NULL) {
                const kern_return_t portResult = mach_port_deallocate(
                    mach_task_self(), ref->servicePort);
                if (portResult != KERN_SUCCESS) return READY_IOSURFACE_UPLOAD_QUARANTINED;
                ref->servicePort = MACH_PORT_NULL;
            }
            std::lock_guard<std::mutex> failedStartLock(ref->mutex);
            if (ref->state != kClientQuarantined || !ref->startupFailed ||
                ref->childPID != 0 || ref->servicePort != MACH_PORT_NULL ||
                ref->callbacksInFlight != 0 || ref->stats.callbacks_started != 0 ||
                ref->stats.accepted_after_owned_copy != 0)
                return READY_IOSURFACE_UPLOAD_QUARANTINED;
            ref->state = kClientStopped;
            ref->stats.state = kClientStopped;
            return READY_IOSURFACE_UPLOAD_OK;
        }
        ref->state = kClientClosing;
        ref->stats.state = kClientClosing;
        ref->condition.notify_all();
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMilliseconds);
        while (ref->callbacksInFlight) {
            if (ref->condition.wait_until(lock, deadline) == std::cv_status::timeout &&
                ref->callbacksInFlight)
                return READY_IOSURFACE_UPLOAD_BUSY;
        }
    }
    ReadyIOSurfaceUploadFrameMetadata identity{};
    copySessionIdentity(ref->service, &identity);
    const ReadyIOSurfaceUploadStatus stopStatus = sendRPC(
        ref, READY_IOSURFACE_UPLOAD_STOP_DRAIN, identity, nullptr, nullptr);
    if (stopStatus != READY_IOSURFACE_UPLOAD_OK) {
        int observedStatus = 0;
        const pid_t observed = ::waitpid(ref->childPID, &observedStatus, WNOHANG);
        if (observed == ref->childPID || (observed < 0 && errno == ECHILD)) {
            if (ref->servicePort != MACH_PORT_NULL) {
                (void)mach_port_deallocate(mach_task_self(), ref->servicePort);
                ref->servicePort = MACH_PORT_NULL;
            }
            std::lock_guard<std::mutex> lock(ref->mutex);
            ref->childPID = 0;
            ref->state = kClientQuarantined;
            ref->stats.state = kClientQuarantined;
            return READY_IOSURFACE_UPLOAD_QUARANTINED;
        }
        return stopStatus;
    }

    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeoutMilliseconds);
    int waitStatus = 0;
    bool exitedByWait = false;
    for (;;) {
        const pid_t waited = ::waitpid(ref->childPID, &waitStatus, WNOHANG);
        if (waited == ref->childPID) { exitedByWait = true; break; }
        if (waited < 0 && errno == ECHILD) {
            std::lock_guard<std::mutex> lock(ref->mutex);
            ref->childPID = 0;
            ref->state = kClientQuarantined;
            ref->stats.state = kClientQuarantined;
            return READY_IOSURFACE_UPLOAD_QUARANTINED;
        }
        if (waited < 0 && errno != EINTR) {
            std::lock_guard<std::mutex> lock(ref->mutex);
            ref->state = kClientQuarantined;
            ref->stats.state = kClientQuarantined;
            return READY_IOSURFACE_UPLOAD_QUARANTINED;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            return READY_IOSURFACE_UPLOAD_BUSY;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!exitedByWait || !WIFEXITED(waitStatus) || WEXITSTATUS(waitStatus) != 0) {
        std::lock_guard<std::mutex> lock(ref->mutex);
        ref->childPID = 0;
        ref->state = kClientQuarantined;
        ref->stats.state = kClientQuarantined;
        return READY_IOSURFACE_UPLOAD_QUARANTINED;
    }
    {
        std::lock_guard<std::mutex> lock(ref->mutex);
        ref->childPID = 0;
    }
    if (ref->servicePort != MACH_PORT_NULL) {
        (void)mach_port_deallocate(mach_task_self(), ref->servicePort);
        ref->servicePort = MACH_PORT_NULL;
    }
    std::lock_guard<std::mutex> lock(ref->mutex);
    ref->state = kClientStopped;
    ref->stats.state = kClientStopped;
    return READY_IOSURFACE_UPLOAD_OK;
}

extern "C" ReadyIOSurfaceUploadStatus ready_iosurface_upload_client_destroy(
    ReadyIOSurfaceUploadClientRef *handle) {
    if (!handle || !*handle) return READY_IOSURFACE_UPLOAD_INVALID;
    ReadyIOSurfaceUploadClientRef client = *handle;
    {
        std::lock_guard<std::mutex> lock(client->mutex);
        if (client->state != kClientStopped || client->callbacksInFlight != 0 ||
            client->childPID > 0 || client->servicePort != MACH_PORT_NULL)
            return READY_IOSURFACE_UPLOAD_BUSY;
    }
    *handle = nullptr;
    delete client;
    return READY_IOSURFACE_UPLOAD_OK;
}

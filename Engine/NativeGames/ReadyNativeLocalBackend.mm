// SPDX-License-Identifier: GPL-3.0-only
// ReadyNativeLocal.dylib: the renderer (Rust) and what it needs around it to run
// in the game's own process. It lies in Ready's bundle and trusts only what lies
// there with it. The game itself is not asked for anything: it links nothing, and
// its bundle and signature are the GPU owner's business (Peer.c), not this one's.
#include "ReadyNativeLocal.h"
#include "ReadyNativeCopyQueue.h"
#include "ReadyNativeOutput.h"
#include "ReadyDirectVulkanLibraryProbe.h"
#include "ReadyTelemetry.h"
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

// local.rs, whose Config and calls these are.
struct RNMLocalConfig {
    const char *loader;
    PFN_vkGetInstanceProcAddr resolver;
    uint32_t vendor, device;
    uint32_t pci[4];
    const ReadyNativeOutput *output;
    const RNMLocalEvents *events;
    uint32_t development;
};
extern "C" {
void *ready_native_local_open(const RNMLocalConfig *, char *message);
int ready_native_local_ask(void *, uint32_t, const uint64_t[8], const RNMLocalPiece[2], void *, size_t,
                           uint64_t *, size_t *, char *message);
int ready_native_local_post(void *, uint32_t, const uint64_t[8], const RNMLocalPiece[2], char *message);
void ready_native_local_totals(void *, RNMLocalTotals *);
int ready_native_local_close(void *);
int ready_native_local_quit(void *);
}
static_assert(sizeof(RNMLocalPiece) == 32 && sizeof(RNMLocalTotals) == 96, "local renderer ABI");

#define PUBLIC extern "C" __attribute__((visibility("default")))

namespace {
// A process has one session, for good.
enum class Phase { Unused, Opening, Open, Closed };
std::mutex lifecycle;
Phase phase = Phase::Unused;
void *session;
const ReadyNativeLocalHost *host;
// Never destroyed: threads of the driver and of the encoder may run until the
// process ends.
ReadyDirectVulkanBackendV1 gpu;
ReadyOutputContext output;
ReadyNativeOutput callbacks;

// The frontend's table, with what was reported counted on the way: evidence that
// does not come from the side that is being checked.
std::atomic<uint64_t> done{0}, failed{0}, packets{0}, last{0};
// The process is ending. Work that the stopping card leaves undone is no failure:
// a game told of one would end with an error instead of the way it chose.
std::atomic<bool> ending{false};
pthread_t leaving;          // The thread in exit(), written before ending is set.
pid_t process;
void completed(void *, uint64_t serial, const char *error, uint64_t ns)
{
    if (error && ending.load()) return;
    // A game may ignore its command buffer's error: the first one is said here.
    if (error && !failed.fetch_add(1, std::memory_order_relaxed))
        std::fprintf(stderr, "READY_NATIVE_LOCAL first failed submission=%" PRIu64 ": %s\n", serial, error);
    else if (!error) done.fetch_add(1, std::memory_order_relaxed);
    last.store(serial, std::memory_order_relaxed);
    host->events->completed(host->events->context, serial, error, ns);
}
void packet(void *, uint64_t ticket, void *bytes, size_t length, uint64_t ns, const char *error)
{
    if (!bytes && ending.load()) return;
    if (bytes) packets.fetch_add(1, std::memory_order_relaxed);
    host->events->packet(host->events->context, ticket, bytes, length, ns, error);
}
void written(void *, uint64_t buffer, uint64_t offset, uint64_t length)
{
    host->events->written(host->events->context, buffer, offset, length);
}
void shared(void *, uint64_t share, void *base, size_t length)
{
    host->events->shared(host->events->context, share, base, length);
}
void unshared(void *, uint64_t share) { host->events->unshared(host->events->context, share); }
void lost(void *, const char *reason) { host->events->lost(host->events->context, reason); }
constexpr RNMLocalEvents events = {nullptr, completed, packet, written, shared, unshared, lost};

// The other threads of the game run until the process is gone, and one may be drawing.
// What the stopped renderer refuses it is no failure either: it waits for the end here.
int answered(int status)
{
    if (status && ending.load() && !pthread_equal(pthread_self(), leaving))
        for (;;) pause();
    return status;
}
int ask(void *opened, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2], void *bytes,
        size_t capacity, uint64_t *value, size_t *length, char *message)
{
    return answered(ready_native_local_ask(opened, op, args, pieces, bytes, capacity, value, length, message));
}
int post(void *opened, uint32_t op, const uint64_t args[8], const RNMLocalPiece pieces[2], char *message)
{
    return answered(ready_native_local_post(opened, op, args, pieces, message));
}

bool enabled(const char *key)
{
    const char *value = std::getenv(key);
    return value && !std::strcmp(value, "1");
}

// What a session opens. Libraries stay loaded: nothing here unloads a driver.
struct Components {
    std::string loader;
    PFN_vkGetInstanceProcAddr resolver = nullptr;
    uint32_t abi = 0;       // 1 the ordinary one, 2 with x18 preserved
};

bool refuse(const char *reason, const char *detail = "")
{
    std::fprintf(stderr, "READY_NATIVE_LOCAL refused: %s%s%s\n", reason, *detail ? ": " : "", detail);
    return false;
}

#ifdef READY_NATIVE_LOCAL_DEVELOPMENT
// Test build only, never shipped: the integrated GPU of this Mac through the Vulkan
// driver of a Ready.app named by the test. No owner and no card; of the outputs,
// PyroWave only, whose packets go to a window of this Mac as they always do.
bool open_components(Components &parts)
{
    const char *app = std::getenv("READY_TEST_APPLE_APP");
    if (!app) return refuse("no application for the development test");
    const auto frameworks = std::string(app) + "/Contents/Frameworks/";
    parts.loader = frameworks + "libvulkan.1.dylib";
    parts.abi = 1;
    void *driver = dlopen((frameworks + "libvulkan_kosmickrisp.dylib").c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!driver) return refuse("no development driver", dlerror());
    parts.resolver = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(driver, "vk_icdGetInstanceProcAddr"));
    gpu.vendor_id = 0x106b;
    if (!parts.resolver) return refuse("no development driver entry");
    if (enabled("READY_NATIVE_GPU_PYROWAVE")) {
        output.mode = 2;
        output.library = dlopen((frameworks + "libpyrowave-shared.1.dylib").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!output.library) return refuse("no development encoder", dlerror());
    }
    return true;
}
constexpr uint32_t development = 1;
#else
constexpr uint32_t development = 0;
constexpr SecCSFlags kNoNetwork = 1u << 29;

// In its place, not a link, and written only by this user or root.
bool in_place(const std::string &path, bool directory = false)
{
    char actual[PATH_MAX];
    struct stat file{};
    return realpath(path.c_str(), actual) && path == actual && !lstat(actual, &file) &&
        (directory ? S_ISDIR(file.st_mode) : S_ISREG(file.st_mode)) &&
        (file.st_uid == geteuid() || file.st_uid == 0) && !(file.st_mode & 0022);
}

// The team that signed the code, if all of it is as it was signed. For a bundle this
// is its main executable and its Info.plist. The seal over every file of Ready takes
// twenty seconds to check, and says nothing more about the few files used here: each
// is checked by itself.
NSString *signed_team(const std::string &path, bool bundle = false)
{
    if (!in_place(path, bundle)) return nil;
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:path.c_str() isDirectory:bundle relativeToURL:nil];
    SecStaticCodeRef code = nullptr;
    if (SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code) != errSecSuccess)
        return nil;
    CFDictionaryRef raw = nullptr;
    const bool valid = SecStaticCodeCheckValidity(code, kNoNetwork | kSecCSStrictValidate |
            kSecCSCheckAllArchitectures | kSecCSDoNotValidateResources, nullptr) == errSecSuccess &&
        SecCodeCopySigningInformation(code, kSecCSSigningInformation, &raw) == errSecSuccess;
    CFRelease(code);
    NSDictionary *info = CFBridgingRelease(raw);
    id team = valid ? info[(__bridge NSString *)kSecCodeInfoTeamIdentifier] : nil;
    return [team isKindOfClass:NSString.class] && [team length] ? team : nil;
}

// The owner is what the bundle's seal says it is. The client library checks that the
// process behind the door runs exactly this file (Peer.c).
bool sealed_owner(const std::string &contents, const std::string &owner, NSString *team)
{
    const auto path = contents + "_CodeSignature/CodeResources";
    if (!in_place(path) || !in_place(owner)) return false;
    NSURL *seal = [NSURL fileURLWithFileSystemRepresentation:path.c_str() isDirectory:NO relativeToURL:nil];
    NSDictionary *manifest = [NSDictionary dictionaryWithContentsOfURL:seal error:nullptr];
    NSDictionary *entry = manifest[@"files2"][@"Helpers/ReadyGPUOwner"];
    if (![entry isKindOfClass:NSDictionary.class]) return false;
    NSData *digest = entry[@"cdhash"];
    NSString *text = entry[@"requirement"];
    if (![digest isKindOfClass:NSData.class] || digest.length != 20 || ![text isKindOfClass:NSString.class] ||
        !text.length) return false;
    // An ad hoc owner is named by its hash alone, any other also by its team.
    if (![text hasPrefix:@"cdhash "] && ![team isEqualToString:signed_team(owner)]) return false;
    NSURL *url = [NSURL fileURLWithFileSystemRepresentation:owner.c_str() isDirectory:NO relativeToURL:nil];
    SecStaticCodeRef code = nullptr;
    SecRequirementRef requirement = nullptr;
    if (SecStaticCodeCreateWithPath((__bridge CFURLRef)url, kSecCSDefaultFlags, &code) != errSecSuccess)
        return false;
    CFDictionaryRef raw = nullptr;
    const bool valid =
        SecRequirementCreateWithString((__bridge CFStringRef)text, kSecCSDefaultFlags, &requirement) ==
            errSecSuccess &&
        SecStaticCodeCheckValidity(code, kNoNetwork | kSecCSStrictValidate | kSecCSDoNotValidateResources,
                                   requirement) == errSecSuccess &&
        SecCodeCopySigningInformation(code, kSecCSSigningInformation, &raw) == errSecSuccess;
    if (requirement) CFRelease(requirement);
    CFRelease(code);
    NSDictionary *info = CFBridgingRelease(raw);
    return valid && [digest isEqual:info[(__bridge NSString *)kSecCodeInfoUnique]];
}

bool open_components(Components &parts)
{
    if (sizeof(void *) != 8 || getpagesize() != 16384) return refuse("unsupported process");
    // Which convention for x18 this process has, asked of the process itself. Without
    // the question it is the ordinary one: macOS may clear x18 at any time.
    const auto preserved = reinterpret_cast<bool (*)(void)>(dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled"));
    parts.abi = preserved && preserved() ? 2 : 1;

    static const char anchor = 0;
    static constexpr char place[] = "/Contents/Frameworks/ReadyNativeLocal.dylib";
    Dl_info image{};
    char actual[PATH_MAX];
    if (!dladdr(&anchor, &image) || !image.dli_fname || !realpath(image.dli_fname, actual))
        return refuse("own library not found");
    const std::string library(actual);
    if (!library.ends_with(place)) return refuse("not in a Ready bundle");
    const auto app = library.substr(0, library.size() - std::strlen(place));
    const auto contents = app + "/Contents/", frameworks = contents + "Frameworks/";
    const auto owner = contents + "Helpers/ReadyGPUOwner";
    const char *named = std::getenv("READY_SHARED_OWNER"), *role = std::getenv("READY_SHARED_ROLE");
    // Foundation hands accents over in another spelling than the disk's: the file decides, not the text.
    char owned[PATH_MAX], asked[PATH_MAX];
    if (!named || !realpath(owner.c_str(), owned) || !realpath(named, asked) || std::strcmp(owned, asked))
        return refuse("the owner is not this bundle's");
    if (!role || std::strcmp(role, "game")) return refuse("not started as a game");

    NSString *team = signed_team(library);
    const auto ours = [&](const std::string &path, bool bundle = false) {
        return [team isEqualToString:signed_team(path, bundle)] || refuse("signature", path.c_str());
    };
    if (!team) return refuse("signature", library.c_str());
    if (!ours(app, true) || (!sealed_owner(contents, owner, team) && !refuse("signature", owner.c_str())))
        return false;
    parts.loader = frameworks + "libvulkan.1.dylib";
    const auto client = frameworks + (parts.abi == 1 ? "ReadyModernGPUClient.dylib" : "ReadyGPUClient.dylib");
    if (!ours(parts.loader) || !ours(client)) return false;

    ready_native_copy_queue(std::getenv("READY_SHARED_GPU"));
    output.client = dlopen(client.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!output.client) return refuse("client library", dlerror());
    const bool direct = enabled("READY_NATIVE_GPU_DISPLAY"), pyro = enabled("READY_NATIVE_GPU_PYROWAVE");
    if (direct && pyro) return refuse("two outputs");
    output.mode = direct ? 1u : pyro ? 2u : 0u;
    if (output.mode) {
        const auto path = frameworks + (direct ? "ReadyVulkanPresent.dylib" : "libpyrowave-shared.1.dylib");
        if (!ours(path)) return false;
        output.library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!output.library) return refuse("output library", dlerror());
    }
    if (parts.abi == 1) {
        // Version 2: the driver is a translation that keeps nothing in x18.
        const auto version = reinterpret_cast<uint32_t (*)(void)>(
            dlsym(output.client, "ready_vulkan_modern_abi_v1"));
        if (!version || version() != 2) return refuse("this client library cannot run in this process");
    }
    // The client is admitted by the owner before it opens the driver.
    const auto acquire = reinterpret_cast<ReadyDirectVulkanAcquireBackendV1>(
        dlsym(output.client, READY_DIRECT_VULKAN_ACQUIRE_SYMBOL));
    gpu.version = READY_DIRECT_VULKAN_BACKEND_VERSION;
    gpu.size = sizeof(gpu);
    const VkResult status = acquire ? acquire(&gpu) : VK_ERROR_INITIALIZATION_FAILED;
    if (status != VK_SUCCESS || gpu.version != READY_DIRECT_VULKAN_BACKEND_VERSION ||
        gpu.size != sizeof(gpu) || !gpu.icd_resolver || !ready_direct_vulkan_vendor_supported(gpu.vendor_id)) {
        if (gpu.release) gpu.release(gpu.context);
        return refuse("no driver from the GPU owner", std::to_string(status).c_str());
    }
    parts.resolver = gpu.icd_resolver;
    return true;
}
#endif

void report_end(const RNMLocalTotals &totals)
{
    constexpr auto relaxed = std::memory_order_relaxed;
    std::fprintf(stderr,
        "READY_NATIVE_ROUTE v=1 phase=closed pid=%d submitted=%" PRIu64 " deferred=0 receipts=0 async=%" PRIu64
        " serial=%" PRIu64 " errors=%" PRIu64 "\n",
        getpid(), totals.submitted, done.load(relaxed), last.load(relaxed), failed.load(relaxed) + totals.failed);
    std::fprintf(stderr,
        "READY_NATIVE_LOCAL asked=%" PRIu64 " posted=%" PRIu64 " created_ahead=%" PRIu64 " created_in_turn=%" PRIu64
        " presented=%" PRIu64 " packets=%" PRIu64 " lent_bytes=%" PRIu64 " copied_bytes=%" PRIu64
        " returned_bytes=%" PRIu64 " room_us=%" PRIu64 " queue_us=%" PRIu64 "\n",
        totals.asked, totals.posted, totals.ahead, totals.turned, totals.presented, packets.load(relaxed),
        totals.lentBytes, totals.copiedBytes, totals.returnedBytes, totals.roomNS / 1000, totals.queueNS / 1000);
}

// exit() runs the exit handlers of a process while its threads run on. Those of the
// game were registered after this one and have run. What follows are the libraries'
// own, under the feet of the driver's and the encoder's threads: so the card stops
// first. A process that is killed, or calls _exit, runs none of this: the owner takes
// back everything it had.
void at_exit()
{
    // A child of fork() inherits the handler, not the threads and not the card.
    if (getpid() != process) return;
    void *open = nullptr;
    {
        std::unique_lock guard(lifecycle, std::try_to_lock);
        // Another thread is closing it right now: it does the same.
        if (!guard || phase != Phase::Open) return;
        phase = Phase::Closed;
        open = session;
    }
    leaving = pthread_self();
    ending.store(true);
    RNMLocalTotals totals{};
    ready_native_local_totals(open, &totals);
    if (ready_native_local_quit(open)) std::fprintf(stderr, "READY_NATIVE_LOCAL the card did not stop in time\n");
    else report_end(totals);
}

bool start(const ReadyNativeLocalHost *given)
{
    host = given;
    // Its counters are named by the environment, for this library as for a process.
    (void)ready_telemetry_shared();
    Components parts;
    if (!open_components(parts)) return false;
    callbacks = ready_native_output(&output);
    const auto &pci = gpu.pci_address;
    const RNMLocalConfig config = {parts.loader.c_str(), parts.resolver, gpu.vendor_id, gpu.device_id,
        {pci.domain, pci.bus, pci.device, pci.function}, &callbacks, &events, development};
    char message[RNMLocalMessage] = {};
    session = ready_native_local_open(&config, message);
    if (!session) return refuse("the renderer did not start", message);
    const RNMLocalRenderer renderer = {session, ask, post, ready_native_local_totals};
    if (!host->install(&renderer)) {
        ready_native_local_close(session);
        return refuse("the frontend did not take the renderer");
    }
    process = getpid();
    std::atexit(at_exit);
    std::fprintf(stderr, "READY_NATIVE_ROUTE v=1 phase=open pid=%d vendor=%04x device=%04x mode=%u abi=%u\n",
                 getpid(), gpu.vendor_id, gpu.device_id, output.mode, parts.abi);
    return true;
}
} // namespace

PUBLIC int ready_native_local_start(const ReadyNativeLocalHost *given)
{
    if (!given || given->version != ReadyNativeLocalVersion || given->size != sizeof(*given) || !given->events ||
        !given->install || !given->uninstall) return 1;
    std::lock_guard guard(lifecycle);
    if (phase != Phase::Unused) return 1;
    phase = Phase::Opening;
    bool started = false;
    // Neither kind of exception goes on into the caller, which is C.
    try {
        @autoreleasepool {
            @try {
                started = start(given);
            } @catch (NSException *exception) {
                refuse("exception", exception.name.UTF8String);
            }
        }
    } catch (...) {
        refuse("exception");
    }
    phase = started ? Phase::Open : Phase::Closed;
    return started ? 0 : 1;
}

PUBLIC int ready_native_local_stop(void)
{
    std::lock_guard guard(lifecycle);
    if (phase != Phase::Open || !host->uninstall(session)) return 2;
    phase = Phase::Closed;
    RNMLocalTotals totals{};
    ready_native_local_totals(session, &totals);
    const int ended = ready_native_local_close(session);
    if (ended > 1) {
        refuse("the card did not become idle");
        return ended;
    }
    // Only what gave everything back needs no driver any more.
    if (!ended && gpu.release) gpu.release(gpu.context);
    report_end(totals);
    return ended;
}

// SPDX-License-Identifier: GPL-3.0-only
// Wine Unix library for Ready's ARM64EC translator. Only a buffer registered
// by Wine can request a thread-local JIT write window.
#include "ReadyCodeBuffer.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <unistd.h>

namespace {
using ReadyCodeBuffer::Request;
using Status = int32_t;
using Entry = Status (*)(void *);
using WineAllocate = void *(*)(size_t);
constexpr Status success = 0;
constexpr Status unavailable = static_cast<Status>(0xc00000bb);
constexpr size_t page = 4096;
constexpr size_t firstBuffer = 16u << 20;

// A code buffer stays alive while FEX holds a reference to it. Several
// generations may still be in use during invalidation or a signal.
struct Mapping {
    std::atomic<uintptr_t> base{0};
    std::atomic<size_t> length{0};
};
Mapping mappings[32];
static_assert(std::atomic<uintptr_t>::is_always_lock_free && std::atomic<size_t>::is_always_lock_free);
thread_local unsigned depth;
bool trace;

WineAllocate initialize() {
    const char *enabled = std::getenv("READY_FEX_NATIVE_JIT");
    const char *logging = std::getenv("READY_FEX_JIT_TRACE");
    trace = logging && !std::strcmp(logging, "1");
    if ((enabled && !std::strcmp(enabled, "0")) || getpagesize() != page ||
        !pthread_jit_write_protect_supported_np()) {
        if (trace) std::fprintf(stderr, "READY_FEX_JIT pid=%d enabled=0\n", getpid());
        return nullptr;
    }
    // A resident host can contain independent copies of Wine. Bind to the
    // ntdll already loaded beside this module, never to a process-global one.
    Dl_info image{};
    if (!dladdr(reinterpret_cast<const void *>(&initialize), &image) || !image.dli_fname)
        return nullptr;
    const char *separator = std::strrchr(image.dli_fname, '/');
    if (!separator) return nullptr;
    const size_t prefix = size_t(separator - image.dli_fname) + 1;
    char path[PATH_MAX];
    constexpr char library[] = "ntdll.so";
    if (prefix + sizeof(library) > sizeof(path)) return nullptr;
    std::memcpy(path, image.dli_fname, prefix);
    std::memcpy(path + prefix, library, sizeof(library));
    void *wine = dlopen(path, RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST);
    if (!wine) return nullptr;
    auto fn = reinterpret_cast<WineAllocate>(dlsym(wine, "ready_wine_jit_allocate_v1"));
    // dyld can also match an already loaded library by its install name.
    // Only the sibling image may register views for this Wine instance.
    Dl_info owner{};
    if (!fn || !dladdr(reinterpret_cast<const void *>(fn), &owner) ||
        !owner.dli_fname || std::strcmp(owner.dli_fname, path)) fn = nullptr;
    dlclose(wine);
    if (trace) std::fprintf(stderr, "READY_FEX_JIT pid=%d wine_allocator=%d\n", getpid(), fn != nullptr);
    return fn;
}

Status reserve(void *opaque) {
    auto *req = static_cast<Request *>(opaque);
    if (!req || req->Address || req->Bytes < firstBuffer || req->Bytes > (128u << 20) ||
        (req->Bytes & (req->Bytes - 1))) return unavailable;
    static const WineAllocate allocate = initialize();
    if (!allocate) return unavailable;
    for (auto &slot : mappings) {
        uintptr_t unused = 0;
        if (!slot.base.compare_exchange_strong(unused, UINTPTR_MAX)) continue;
        const size_t bytes = req->Bytes;
        void *base = allocate(bytes);
        if (!base) {
            slot.base.store(0);
            if (trace) std::fprintf(stderr, "READY_FEX_JIT pid=%d fallback bytes=%zu\n", getpid(), bytes);
            return unavailable;
        }
        req->Address = reinterpret_cast<uintptr_t>(base);
        slot.length.store(bytes - page, std::memory_order_relaxed);
        slot.base.store(req->Address, std::memory_order_release);
        if (trace) std::fprintf(stderr, "READY_FEX_JIT pid=%d buffer bytes=%zu\n", getpid(), bytes);
        return success;
    }
    return unavailable;
}

Status forget(void *opaque) {
    const auto *req = static_cast<const Request *>(opaque);
    if (!req || !req->Address || req->Address == UINTPTR_MAX) return unavailable;
    for (auto &slot : mappings) {
        uintptr_t match = req->Address;
        if (slot.base.compare_exchange_strong(match, 0)) return success;
    }
    return unavailable;
}

Status begin(void *opaque) {
    const auto *req = static_cast<const Request *>(opaque);
    if (!req || !req->Bytes || depth == UINT_MAX) return unavailable;
    const auto address = req->Address;
    const auto bytes = req->Bytes;
    for (auto &slot : mappings) {
        const uintptr_t base = slot.base.load(std::memory_order_acquire);
        if (!base || base == UINTPTR_MAX || address < base) continue;
        const auto length = slot.length.load(std::memory_order_relaxed);
        if (bytes > length || address - base > length - bytes) continue;
        // This path is also used during an unaligned-access fixup. Do not
        // allocate, log, or take a process-wide lock around the write.
        if (!depth++) pthread_jit_write_protect_np(0);
        return success;
    }
    return unavailable;
}

Status end(void *) {
    if (!depth) return unavailable;
    if (!--depth) pthread_jit_write_protect_np(1);
    return success;
}
}

extern "C" __attribute__((visibility("default"))) const Entry __wine_unix_call_funcs[] = {
    reserve, forget, begin, end,
};
static_assert(sizeof(__wine_unix_call_funcs) / sizeof(Entry) ==
              static_cast<size_t>(ReadyCodeBuffer::Operation::Count));

// SPDX-License-Identifier: GPL-3.0-only
// Run with test_native_jit.py. Use real dyld lookups and simulated addresses
// so the test needs neither Wine nor a provisioned 4 KiB executable.
#include <cstdint>
#include <cstdlib>

#ifdef TEST_WINE_ALLOCATOR
extern "C" void *ready_wine_jit_allocate_v1(size_t bytes) {
    static uintptr_t next = 1ull << 34;
    if (std::getenv("TEST_ALLOCATION_FAILURE")) return nullptr;
    next += bytes;
    return reinterpret_cast<void *>(next - bytes);
}
#else
#include <cassert>
#include <pthread.h>
#include <thread>
#include <unistd.h>

namespace {
thread_local bool writable;
thread_local unsigned switches;
void setProtection(int enabled) {
    assert(writable == bool(enabled));
    writable = !enabled;
    ++switches;
}
}

#define getpagesize() (std::getenv("TEST_LARGE_PAGE") ? 16384 : 4096)
#define pthread_jit_write_protect_supported_np() 1
#define pthread_jit_write_protect_np(enabled) setProtection(enabled)
#include "../ReadyFexJitHost.cpp"

using ReadyCodeBuffer::Operation;
using ReadyCodeBuffer::Request;
static bool call(Operation op, Request *req = nullptr) {
    return __wine_unix_call_funcs[static_cast<unsigned>(op)](req) == 0;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    if (std::strcmp(argv[1], "missing"))
        assert(dlopen(argv[1], RTLD_LOCAL | RTLD_NOW));
    Request req{0, 16u << 20};
    if (std::getenv("TEST_FALLBACK")) {
        assert(!call(Operation::Allocate, &req) && !req.Address);
        return 0;
    }

    // Failed allocations must return their registry slots.
    setenv("TEST_ALLOCATION_FAILURE", "1", 1);
    for (unsigned i = 0; i < 64; ++i) assert(!call(Operation::Allocate, &req));
    unsetenv("TEST_ALLOCATION_FAILURE");
    for (auto invalid : {Request{0, 0}, Request{1, 16u << 20}, Request{0, 24u << 20}, Request{0, UINT64_MAX}})
        assert(!call(Operation::Allocate, &invalid));
    assert(call(Operation::Allocate, &req));
    const auto guard = req.Address + req.Bytes - 4096;
    for (auto bad : {Request{req.Address - 1, 1}, Request{req.Address, 0}, Request{req.Address, UINT64_MAX},
                     Request{guard - 1, 2}, Request{guard, 1}, Request{UINT64_MAX, 8}})
        assert(!call(Operation::Begin, &bad));

    auto nested = [req, guard] {
        Request start{req.Address, 4}, last{guard - 8, 8};
        assert(!writable && !switches && !call(Operation::End));
        assert(call(Operation::Begin, &start) && writable);
        assert(call(Operation::Begin, &last) && writable);
        assert(call(Operation::End) && writable && switches == 1);
        assert(call(Operation::End) && !writable && switches == 2);
        assert(!call(Operation::End));
    };
    std::thread a(nested), b(nested);
    nested();
    a.join();
    b.join();
    assert(call(Operation::Forget, &req) && !call(Operation::Forget, &req));
    req.Bytes = 4;
    assert(!call(Operation::Begin, &req));
}
#endif

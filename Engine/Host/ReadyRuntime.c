// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyRuntime.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static ReadyRuntimeStatus runtime_status(ReadyRuntimeState state, const char *detail)
{
    ReadyRuntimeStatus status = {
        .state = state,
        .host_pid = (int32_t)getpid()
    };
    snprintf(status.detail, sizeof(status.detail), "%s", detail);
    return status;
}

#if defined(__arm64__) || defined(__aarch64__)
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "Signal cancellation must be lock-free");
static atomic_bool cancel_requested;

static void request_cancellation(int signal_number)
{
    (void)signal_number;
    atomic_store_explicit(&cancel_requested, true, memory_order_relaxed);
}

static int cancellation_requested(void)
{
    return atomic_load_explicit(&cancel_requested, memory_order_relaxed);
}

static ReadyRuntimeStatus inspect_provider(void *library)
{
    const uint32_t wine_and_fex = READY_RUNTIME_WINE_ARM64 | READY_RUNTIME_FEX_X86_64;
    const uint32_t known_features = wine_and_fex | READY_RUNTIME_VKD3D_DIRECT;
    dlerror();
    ReadyRuntimeProbeFunctionV1 probe =
        (ReadyRuntimeProbeFunctionV1)dlsym(library, READY_RUNTIME_PROBE_V1_SYMBOL);
    const char *symbol_error = dlerror();
    if (probe == NULL || symbol_error != NULL) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider does not export the Ready ABI v1 probe.");
    }

    ReadyRuntimeProbeV1 result = {
        .version = READY_RUNTIME_ABI_V1,
        .size = sizeof(ReadyRuntimeProbeV1)
    };
    if (probe(&result) != 0) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider probe failed.");
    }
    if (result.version != READY_RUNTIME_ABI_V1 || result.size != sizeof(result)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider uses an incompatible Ready ABI.");
    }
    if ((result.features & ~known_features) != 0 ||
        ((result.features & READY_RUNTIME_VKD3D_DIRECT) != 0 && (result.features & wine_and_fex) != wine_and_fex)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider reports an invalid feature set.");
    }
    if (result.host_pid != (int32_t)getpid()) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider returned a different native process ID.");
    }

    ReadyRuntimeStatus status = runtime_status(READY_RUNTIME_PROBED, "Ready ABI v1 probe completed in this process.");
    status.features = result.features;
    return status;
}
static void *open_provider(const char *provider_path, ReadyRuntimeStatus *status)
{
    if (provider_path == NULL || provider_path[0] == '\0') {
        *status = runtime_status(READY_RUNTIME_ABSENT, "No runtime provider configured.");
        return NULL;
    }
    if (provider_path[0] != '/') {
        *status = runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider path must be absolute.");
        return NULL;
    }
    struct stat file_info;
    if (lstat(provider_path, &file_info) != 0) {
        if (errno == ENOENT) {
            *status = runtime_status(READY_RUNTIME_ABSENT, "No bundled runtime provider found.");
        } else {
            *status = runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider could not be inspected.");
        }
        return NULL;
    }
    if (!S_ISREG(file_info.st_mode)) {
        *status = runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider is not a regular file.");
        return NULL;
    }

    int flags = RTLD_LOCAL | RTLD_NOW;
#ifdef RTLD_FIRST
    flags |= RTLD_FIRST;
#endif
    void *library = dlopen(provider_path, flags);
    if (library == NULL) {
        const char *error = dlerror();
        *status = runtime_status(READY_RUNTIME_INCOMPATIBLE, error != NULL ? error : "The runtime provider could not be loaded.");
    }
    return library;
}

static uint16_t le16(const unsigned char *data)
{
    return (uint16_t)(data[0] | (uint16_t)data[1] << 8);
}

static uint16_t pe_executable_machine(const char *path)
{
    int file = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (file < 0) return 0;
    struct stat properties;
    unsigned char dos[64], pe[26];
    uint16_t machine = 0;
    if (fstat(file, &properties) == 0 && S_ISREG(properties.st_mode) &&
        pread(file, dos, sizeof(dos), 0) == sizeof(dos) && dos[0] == 'M' && dos[1] == 'Z') {
        uint32_t offset = le16(dos + 60) | (uint32_t)le16(dos + 62) << 16;
        if (offset >= sizeof(dos) && pread(file, pe, sizeof(pe), offset) == sizeof(pe)) {
            uint16_t characteristics = le16(pe + 22);
            uint16_t sections = le16(pe + 6), optional_size = le16(pe + 20);
            uint64_t headers_end = (uint64_t)offset + 24 + optional_size + (uint64_t)sections * 40;
            if (memcmp(pe, "PE\0\0", 4) == 0 && sections != 0 && optional_size >= 112 && le16(pe + 24) == 0x20b &&
                (characteristics & 0x2002) == 0x0002 && headers_end <= (uint64_t)properties.st_size) {
                machine = le16(pe + 4);
            }
        }
    }
    close(file);
    return machine;
}
#endif

ReadyRuntimeStatus ready_runtime_inspect(const char *provider_path)
{
#if defined(__arm64__) || defined(__aarch64__)
    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    status = inspect_provider(library);
    dlclose(library);
    return status;
#else
    (void)provider_path;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

ReadyRuntimeStatus ready_runtime_launch(const char *provider_path, const ReadyRuntimeGameV1 *game,
                                        int32_t *game_exit_code)
{
#if defined(__arm64__) || defined(__aarch64__)
    static atomic_bool entered;
    const int32_t host_pid = (int32_t)getpid();
    if (game == NULL || game_exit_code == NULL || game->version != READY_RUNTIME_ABI_V1 ||
        game->size != sizeof(*game) || game->host_pid != host_pid ||
        game->executable == NULL || game->executable[0] != '/' ||
        game->working_directory == NULL || game->working_directory[0] != '/' ||
        game->wine_prefix == NULL || game->wine_prefix[0] != '/' || game->wine_prefix[1] == '\0' ||
        (game->documents_directory != NULL &&
         (game->documents_directory[0] != '/' || game->documents_directory[1] == '\0')) ||
        (game->argument_count != 0 && game->arguments == NULL) ||
        (game->purpose != READY_RUNTIME_DIRECT_GAME && game->purpose != READY_RUNTIME_HEADLESS_BOOTSTRAP)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Invalid in-process game request.");
    }
    const bool direct_game = game->purpose == READY_RUNTIME_DIRECT_GAME;
    const uint16_t machine = pe_executable_machine(game->executable);
    if (machine != READY_RUNTIME_PE_AMD64 && (direct_game || machine != READY_RUNTIME_PE_ARM64)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, direct_game ?
            "The game path must identify a Windows AMD64 PE executable." :
            "The bootstrap path must identify a Windows AMD64 or ARM64 PE executable.");
    }
    const uint32_t required = READY_RUNTIME_WINE_ARM64 | (machine == READY_RUNTIME_PE_AMD64 ? READY_RUNTIME_FEX_X86_64 : 0) |
                              (direct_game ? READY_RUNTIME_VKD3D_DIRECT : 0);

    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    status = inspect_provider(library);
    if (status.state != READY_RUNTIME_PROBED || (status.features & required) != required) {
        dlclose(library);
        if (status.state == READY_RUNTIME_PROBED) {
            return runtime_status(READY_RUNTIME_INCOMPATIBLE, direct_game ?
                "The provider has no in-process direct VKD3D path." :
                "The provider has no in-process Wine bootstrap for this PE architecture.");
        }
        return status;
    }

    ReadyRuntimeLaunchFunctionV1 launch =
        (ReadyRuntimeLaunchFunctionV1)dlsym(library, READY_RUNTIME_LAUNCH_V1_SYMBOL);
    if (launch == NULL || atomic_exchange(&entered, true)) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, launch == NULL ?
            "The provider does not export the Ready ABI v1 launch entry point." :
            "Ready permits one Wine session per native process.");
    }

    atomic_store_explicit(&cancel_requested, false, memory_order_relaxed);
    struct sigaction action = { .sa_handler = request_cancellation }, old_term, old_int;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, &old_term) != 0) {
        atomic_store(&entered, false);
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Could not install the runtime cancellation handler.");
    }
    if (sigaction(SIGINT, &action, &old_int) != 0) {
        sigaction(SIGTERM, &old_term, NULL);
        atomic_store(&entered, false);
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Could not install the runtime cancellation handler.");
    }

    ReadyRuntimeGameV1 request = *game;
    request.pe_machine = machine;
    request.cancellation_requested = cancellation_requested;
    ReadyRuntimeGameExitV1 result = { .version = READY_RUNTIME_ABI_V1, .size = sizeof(result) };
    int launch_status = launch(&request, &result);
    sigaction(SIGINT, &old_int, NULL);
    sigaction(SIGTERM, &old_term, NULL);
    if (launch_status != 0 || result.version != READY_RUNTIME_ABI_V1 ||
        result.size != sizeof(result) || result.host_pid != host_pid) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The in-process provider failed to complete the game session.");
    }
    *game_exit_code = result.game_exit_code;
    status = runtime_status(READY_RUNTIME_GAME_EXITED, "The game session returned to Ready in the same process.");
    return status;
#else
    (void)provider_path;
    (void)game;
    (void)game_exit_code;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

#if defined(__arm64__) || defined(__aarch64__)
static bool native_smoke_verified(const ReadyRuntimeNativeSmokeV1 *smoke)
{
    const int32_t host_pid = (int32_t)getpid();
    return smoke->version == READY_RUNTIME_ABI_V1 && smoke->size == sizeof(*smoke) &&
           smoke->fex_pid == host_pid && smoke->wine_server_pid == host_pid && smoke->wine_client_peer_pid == host_pid &&
           smoke->wine_protocol != 0 && smoke->wine_thread_id != 0;
}

static bool contains_image_address(const ReadyRuntimeNativeImageV1 *image, uint64_t address)
{
    return address >= image->mapping_base && address - image->mapping_base < image->mapping_size;
}

static bool native_stack_verified(const ReadyRuntimeNativeImageV1 *image)
{
    const bool hybrid = image->guest_machine == READY_RUNTIME_PE_AMD64;
    return image->peb != 0 && image->teb != 0 && image->peb != image->teb &&
           image->stack_base > image->stack_limit && image->stack_limit > image->stack_reserve_start &&
           image->guard_pages_verified == 1 && (hybrid ?
                image->emulator_stack_base > image->emulator_stack_limit && image->emulator_stack_limit != 0 :
                image->emulator_stack_base == 0 && image->emulator_stack_limit == 0);
}
#endif

ReadyRuntimeStatus ready_runtime_native_smoke(const char *provider_path, const char *wine_prefix,
                                              ReadyRuntimeNativeSmokeV1 *smoke)
{
#if defined(__arm64__) || defined(__aarch64__)
    if (wine_prefix == NULL || wine_prefix[0] != '/' || wine_prefix[1] == '\0' || smoke == NULL) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "An absolute private test prefix is required.");
    }
    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    ReadyRuntimeSmokeFunctionV1 run =
        (ReadyRuntimeSmokeFunctionV1)dlsym(library, READY_RUNTIME_NATIVE_SMOKE_V1_SYMBOL);
    if (run == NULL) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider has no combined Wine server and FEX probe.");
    }
    *smoke = (ReadyRuntimeNativeSmokeV1){ .version = READY_RUNTIME_ABI_V1, .size = sizeof(*smoke) };
    if (run(wine_prefix, smoke) != 0 || !native_smoke_verified(smoke)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "FEX and the Wine client/server did not verify in the Ready process.");
    }
    // The diagnostic process exits next. The stock Wine server may still have
    // a live thread, so unloading the provider image here would be unsafe.
    return runtime_status(READY_RUNTIME_PROBED, "FEX and the Wine client/server verified in the Ready process.");
#else
    (void)provider_path;
    (void)wine_prefix;
    (void)smoke;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

ReadyRuntimeStatus ready_runtime_native_image(const char *provider_path, const char *wine_prefix,
                                              const char *ntdll_path, uint32_t guest_machine,
                                              ReadyRuntimeNativeImageV1 *image, uint32_t *fex_context_verified)
{
#if defined(__arm64__) || defined(__aarch64__)
    if (wine_prefix == NULL || wine_prefix[0] != '/' || wine_prefix[1] == '\0' ||
        ntdll_path == NULL || ntdll_path[0] != '/' || image == NULL || fex_context_verified == NULL ||
        (guest_machine != READY_RUNTIME_PE_ARM64 && guest_machine != READY_RUNTIME_PE_AMD64)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "An absolute private test prefix and NTDLL image are required.");
    }
    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    ReadyRuntimeNativeImageFunctionV1 run =
        (ReadyRuntimeNativeImageFunctionV1)dlsym(library, READY_RUNTIME_NATIVE_IMAGE_V1_SYMBOL);
    if (run == NULL) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider has no pinned Wine image probe.");
    }
    *image = (ReadyRuntimeNativeImageV1){
        .version = READY_RUNTIME_ABI_V1,
        .size = sizeof(*image),
        .guest_machine = guest_machine,
        .runtime = { .version = READY_RUNTIME_ABI_V1, .size = sizeof(image->runtime) },
    };
    if (run(wine_prefix, ntdll_path, image) != 0 || image->version != READY_RUNTIME_ABI_V1 ||
        image->size != sizeof(*image) || image->guest_machine != guest_machine || !native_smoke_verified(&image->runtime) ||
        image->machine != READY_RUNTIME_PE_ARM64 || image->host_page_size != (uint32_t)getpagesize() || image->leaf_verified != 1 ||
        !contains_image_address(image, image->ldr_initialize_thunk) ||
        !contains_image_address(image, image->unix_call_dispatcher) ||
        !contains_image_address(image, image->syscall_dispatcher) || !native_stack_verified(image)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Wine did not verify the pinned NTDLL image and bootstrap layout in Ready.");
    }
    *fex_context_verified = 0;
    if (guest_machine == READY_RUNTIME_PE_AMD64) {
        ReadyRuntimeFEXWindowsContextFunctionV1 verify =
            (ReadyRuntimeFEXWindowsContextFunctionV1)dlsym(library, READY_RUNTIME_FEX_WINDOWS_CONTEXT_V1_SYMBOL);
        if (verify != NULL) {
            if (verify(image) != 0) {
                return runtime_status(READY_RUNTIME_INCOMPATIBLE, "FEX did not verify the Wine x64 registers and stack.");
            }
            *fex_context_verified = 1;
        }
    }
    return runtime_status(READY_RUNTIME_PROBED, "The pinned NTDLL image verified in the Ready process.");
#else
    (void)provider_path;
    (void)wine_prefix;
    (void)ntdll_path;
    (void)guest_machine;
    (void)image;
    (void)fex_context_verified;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

ReadyRuntimeStatus ready_runtime_native_dispatcher(const char *provider_path, const char *wine_prefix,
                                                   const char *ntdll_path)
{
#if defined(__arm64__) || defined(__aarch64__)
    if (wine_prefix == NULL || wine_prefix[0] != '/' || wine_prefix[1] == '\0' ||
        ntdll_path == NULL || ntdll_path[0] != '/') {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Use absolute paths to a private test prefix and NTDLL.");
    }
    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    ReadyRuntimeNativeDispatcherFunctionV1 run =
        (ReadyRuntimeNativeDispatcherFunctionV1)dlsym(library, READY_RUNTIME_NATIVE_DISPATCHER_V1_SYMBOL);
    if (run == NULL) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The provider has no native ARM64 dispatcher diagnostic.");
    }
    int32_t host_pid = 0;
    // The diagnostic process exits next, keeping Wine's server thread valid.
    const int result = run(wine_prefix, ntdll_path, &host_pid);
    if (result == ENOTSUP) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE,
                              "The ARM64 dispatcher diagnostic requires macOS 26.4 or newer and the regular SDK x18 ABI. SDK 11 compatibility mode is unsupported for this diagnostic.");
    }
    if (result != 0 || host_pid != (int32_t)getpid()) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The ARM64 PE dispatchers did not verify in Ready.");
    }
    return runtime_status(READY_RUNTIME_PROBED, "The ARM64 PE dispatchers verified in the Ready process.");
#else
    (void)provider_path;
    (void)wine_prefix;
    (void)ntdll_path;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

static ReadyRuntimeStatus native_startup_diagnostic(const char *provider_path, const char *wine_prefix,
                                                     const char *ntdll_path, const char *fixture_path,
                                                     uint32_t guest_machine, bool fex_boundary)
{
#if defined(__arm64__) || defined(__aarch64__)
    if (wine_prefix == NULL || wine_prefix[0] != '/' || wine_prefix[1] == '\0' ||
        ntdll_path == NULL || ntdll_path[0] != '/' || fixture_path == NULL || fixture_path[0] != '/' ||
        (guest_machine != READY_RUNTIME_PE_ARM64 && guest_machine != READY_RUNTIME_PE_AMD64)) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, "Use absolute paths to a private test prefix, NTDLL and the startup PE fixture.");
    }
    ReadyRuntimeStatus status;
    void *library = open_provider(provider_path, &status);
    if (library == NULL) return status;
    status = inspect_provider(library);
    if (status.state != READY_RUNTIME_PROBED) {
        dlclose(library);
        return status;
    }
    const char *symbol = fex_boundary ? READY_RUNTIME_NATIVE_FEX_BOUNDARY_V1_SYMBOL : READY_RUNTIME_NATIVE_STARTUP_V1_SYMBOL;
    ReadyRuntimeNativeStartupFunctionV1 run = (ReadyRuntimeNativeStartupFunctionV1)dlsym(library, symbol);
    if (run == NULL) {
        dlclose(library);
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, fex_boundary ?
                              "The provider has no native FEX boundary diagnostic." :
                              "The provider has no native Wine startup diagnostic.");
    }
    int32_t host_pid = 0;
    // This invocation owns the diagnostic process until it exits. Wine's
    // server thread can still be active, including on an error path.
    if (run(wine_prefix, ntdll_path, fixture_path, guest_machine, &host_pid) != 0 || host_pid != (int32_t)getpid()) {
        return runtime_status(READY_RUNTIME_INCOMPATIBLE, fex_boundary ?
                              "FEX did not verify the bound AMD64 fixture boundary in Ready." :
                              "Wine did not verify startup and the fixture import in Ready.");
    }
    return runtime_status(READY_RUNTIME_PROBED, fex_boundary ?
                          "The FEX boundary verified in the Ready process." :
                          "The Wine startup diagnostic verified in the Ready process.");
#else
    (void)provider_path;
    (void)wine_prefix;
    (void)ntdll_path;
    (void)fixture_path;
    (void)guest_machine;
    (void)fex_boundary;
    return runtime_status(READY_RUNTIME_INCOMPATIBLE, "The runtime provider requires an ARM64 host.");
#endif
}

ReadyRuntimeStatus ready_runtime_native_startup(const char *provider_path, const char *wine_prefix,
                                                const char *ntdll_path, const char *fixture_path, uint32_t guest_machine)
{
    return native_startup_diagnostic(provider_path, wine_prefix, ntdll_path, fixture_path, guest_machine, false);
}

ReadyRuntimeStatus ready_runtime_native_fex_boundary(const char *provider_path, const char *wine_prefix,
                                                     const char *ntdll_path, const char *fixture_path)
{
    return native_startup_diagnostic(provider_path, wine_prefix, ntdll_path, fixture_path, READY_RUNTIME_PE_AMD64, true);
}

// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_RUNTIME_H
#define READY_RUNTIME_H

#include <stdint.h>

#define READY_RUNTIME_ABI_V1 1u
#define READY_RUNTIME_PROBE_V1_SYMBOL "ready_runtime_probe_v1"
#define READY_RUNTIME_LAUNCH_V1_SYMBOL "ready_runtime_launch_v1"
#define READY_RUNTIME_NATIVE_SMOKE_V1_SYMBOL "ready_runtime_native_smoke_v1"
#define READY_RUNTIME_NATIVE_IMAGE_V1_SYMBOL "ready_runtime_native_image_v1"
#define READY_RUNTIME_NATIVE_DISPATCHER_V1_SYMBOL "ready_runtime_native_dispatcher_v1"
#define READY_RUNTIME_NATIVE_STARTUP_V1_SYMBOL "ready_runtime_native_startup_v1"
#define READY_RUNTIME_NATIVE_FEX_BOUNDARY_V1_SYMBOL "ready_runtime_native_fex_boundary_v1"
#define READY_RUNTIME_FEX_WINDOWS_CONTEXT_V1_SYMBOL "ready_runtime_fex_windows_context_v1"

#define READY_RUNTIME_WINE_ARM64 (1u << 0)
#define READY_RUNTIME_FEX_X86_64 (1u << 1)
#define READY_RUNTIME_VKD3D_DIRECT (1u << 2)
#define READY_RUNTIME_DIRECT_GAME 0u
#define READY_RUNTIME_HEADLESS_BOOTSTRAP 1u
#define READY_RUNTIME_PE_AMD64 0x8664u
#define READY_RUNTIME_PE_ARM64 0xaa64u

typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t features;
    int32_t host_pid;
} ReadyRuntimeProbeV1;

/*
 * The native ARM64 provider exports ready_runtime_probe_v1 with C linkage.
 * The caller supplies version and size. On success (return 0), the provider
 * preserves them, reports the implemented features, and sets host_pid to its
 * native getpid(). Direct VKD3D requires both Wine and FEX.
 *
 * A probe must return without launching a game, spawning a process, starting
 * persistent threads, or taking ownership of a device. Constructors and
 * destructors must obey the same contract. The image may unload immediately
 * after probing.
 */
typedef int (*ReadyRuntimeProbeFunctionV1)(ReadyRuntimeProbeV1 *);

typedef struct {
    uint32_t version;
    uint32_t size;
    int32_t host_pid;
    uint32_t argument_count;
    uint32_t purpose;
    uint32_t pe_machine;
    const char *executable;
    const char *working_directory;
    const char *wine_prefix;
    const char *documents_directory;
    const char *const *arguments;
    int (*cancellation_requested)(void);
} ReadyRuntimeGameV1;

typedef struct {
    uint32_t version;
    uint32_t size;
    int32_t host_pid;
    int32_t game_exit_code;
} ReadyRuntimeGameExitV1;

/*
 * ready_runtime_launch_v1 consumes these borrowed UTF-8 paths and arguments on
 * the calling thread. It runs Wine, wineserver, FEX and the direct graphics path
 * in this OS process, then returns after Wine and device teardown. Return zero
 * with the same native PID and the game's exit code after a clean teardown.
 * Poll cancellation_requested while running and retire the graphics device and
 * Wine session before returning. The provider must preserve Ready's SIGINT and
 * SIGTERM handlers. Its image stays loaded until the native process exits.
 * pe_machine comes from the verified PE header. HEADLESS_BOOTSTRAP must not
 * open a graphics device. DIRECT_GAME requires the direct backend.
 */
typedef int (*ReadyRuntimeLaunchFunctionV1)(const ReadyRuntimeGameV1 *, ReadyRuntimeGameExitV1 *);

typedef struct {
    uint32_t version;
    uint32_t size;
    int32_t fex_pid;
    int32_t wine_server_pid;
    int32_t wine_client_peer_pid;
    uint32_t wine_protocol;
    uint32_t wine_thread_id;
} ReadyRuntimeNativeSmokeV1;

/* A dedicated diagnostic process owns the stock Wine server for this probe. */
typedef int (*ReadyRuntimeSmokeFunctionV1)(const char *wine_prefix, ReadyRuntimeNativeSmokeV1 *);

typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t guest_machine;
    ReadyRuntimeNativeSmokeV1 runtime;
    uint32_t machine;
    uint32_t host_page_size;
    uint32_t leaf_verified;
    uint64_t mapping_base;
    uint64_t mapping_size;
    uint64_t ldr_initialize_thunk;
    uint64_t unix_call_dispatcher;
    uint64_t syscall_dispatcher;
    uint64_t peb;
    uint64_t teb;
    uint64_t stack_base;
    uint64_t stack_limit;
    uint64_t stack_reserve_start;
    uint64_t emulator_stack_base;
    uint64_t emulator_stack_limit;
    uint32_t guard_pages_verified;
} ReadyRuntimeNativeImageV1;

/* Dedicated diagnostic that maps the pinned Wine PE before calling its
 * reviewed, dependency-free native ARM64 leaf. No Windows process is booted. */
typedef int (*ReadyRuntimeNativeImageFunctionV1)(const char *wine_prefix, const char *ntdll_path,
                                                ReadyRuntimeNativeImageV1 *);
/* Scoped native ARM64 PE dispatcher diagnostic. Returns the host PID and
 * writes a JSON report. The regular SDK x18 ABI is required for this entry. */
typedef int (*ReadyRuntimeNativeDispatcherFunctionV1)(const char *wine_prefix, const char *ntdll_path,
                                                    int32_t *host_pid);
typedef int (*ReadyRuntimeFEXWindowsContextFunctionV1)(const ReadyRuntimeNativeImageV1 *);

/* A dedicated diagnostic only. The provider stages a reviewed fixture in an
 * empty private prefix and writes a JSON report to stdout. The separate FEX
 * boundary symbol uses the AMD64 machine value and stops at the NTDLL thunk. */
typedef int (*ReadyRuntimeNativeStartupFunctionV1)(const char *wine_prefix, const char *ntdll_path,
                                                 const char *fixture_path, uint32_t guest_machine, int32_t *host_pid);

typedef enum {
    READY_RUNTIME_ABSENT = 0,
    READY_RUNTIME_INCOMPATIBLE,
    READY_RUNTIME_PROBED,
    READY_RUNTIME_GAME_EXITED
} ReadyRuntimeState;

typedef struct {
    ReadyRuntimeState state;
    uint32_t features;
    int32_t host_pid;
    char detail[256];
} ReadyRuntimeStatus;

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Only pass an absolute path to a trusted provider bundled with Ready.
 * Loading a dylib can run its constructors before the probe is validated.
 * A successful status describes the provider's report about this process.
 */
ReadyRuntimeStatus ready_runtime_inspect(const char *provider_path);
ReadyRuntimeStatus ready_runtime_launch(const char *provider_path, const ReadyRuntimeGameV1 *game,
                                        int32_t *game_exit_code);
ReadyRuntimeStatus ready_runtime_native_smoke(const char *provider_path, const char *wine_prefix,
                                              ReadyRuntimeNativeSmokeV1 *smoke);
ReadyRuntimeStatus ready_runtime_native_image(const char *provider_path, const char *wine_prefix,
                                              const char *ntdll_path, uint32_t guest_machine,
                                              ReadyRuntimeNativeImageV1 *image, uint32_t *fex_context_verified);
ReadyRuntimeStatus ready_runtime_native_dispatcher(const char *provider_path, const char *wine_prefix,
                                                   const char *ntdll_path);
ReadyRuntimeStatus ready_runtime_native_startup(const char *provider_path, const char *wine_prefix,
                                                const char *ntdll_path, const char *fixture_path, uint32_t guest_machine);
ReadyRuntimeStatus ready_runtime_native_fex_boundary(const char *provider_path, const char *wine_prefix,
                                                     const char *ntdll_path, const char *fixture_path);

#ifdef __cplusplus
}
#endif

#endif

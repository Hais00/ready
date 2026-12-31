// SPDX-License-Identifier: GPL-3.0-only
#import <AppKit/AppKit.h>
#include <dlfcn.h>
#include <libproc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>
#include "DirectVulkan/ReadyNvidiaHost.h"
#include "DisplayLibrary/ReadyResidentDisplay.h"
#import "../../Sources/ReadyHostedView/include/ReadyLinuxGameView.h"
#include "../../SessionHost/InstallationLease.h"
#include "../../SessionHost/SteamSessionLease.h"
#include "../../Sources/ReadyHeldCode/include/ReadyHeldCode.h"
#include "ReadyRuntime.h"
#import "ReadySeparateWine.h"
#include "ReadyWindowsHost.h"
int ready_wine_launch(int argc, const char *argv[]);
int ready_wine_loader(int argc, const char *argv[]);

#ifdef READY_NVIDIA_DEVICE_PROBE
#include "DirectVulkan/ReadyDirectVulkanLibraryProbe.h"
int ready_nvidia_present_probe(void);
#endif

#if !defined(__arm64__)
#error Ready In Process requires an ARM64 macOS host.
#endif

static NSURL *runtime_provider(void) {
    NSURL *bundle = NSBundle.mainBundle.bundleURL;
    return [bundle URLByAppendingPathComponent:@"Contents/Frameworks/ReadyRuntime.dylib"];
}

static ReadyRuntimeStatus inspect_runtime(void) {
    return ready_runtime_inspect(runtime_provider().fileSystemRepresentation);
}

static NSString *provider_state(ReadyRuntimeStatus status) {
    switch (status.state) {
        case READY_RUNTIME_ABSENT: return @"absent";
        case READY_RUNTIME_INCOMPATIBLE: return @"incompatible";
        case READY_RUNTIME_PROBED: return @"loaded";
        case READY_RUNTIME_GAME_EXITED: return @"gameExited";
    }
    return @"incompatible";
}

static BOOL reports_feature(ReadyRuntimeStatus status, uint32_t feature) {
    return status.state == READY_RUNTIME_PROBED && (status.features & feature) != 0;
}

static NSData *diagnostic_data(ReadyRuntimeStatus status) {
    id providerPID = status.state == READY_RUNTIME_PROBED ? @(status.host_pid) : NSNull.null;
    NSDictionary *report = @{
        @"architecture": @"arm64",
        @"pid": @(getpid()),
        @"providerPID": providerPID,
        @"provider": provider_state(status),
        @"wineArm64": @(reports_feature(status, READY_RUNTIME_WINE_ARM64)),
        @"fexX86_64": @(reports_feature(status, READY_RUNTIME_FEX_X86_64)),
        @"vkd3dDirect": @(reports_feature(status, READY_RUNTIME_VKD3D_DIRECT)),
        @"detail": [NSString stringWithUTF8String:status.detail] ?: @"",
    };
    return [NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingSortedKeys error:NULL];
}

static NSTextField *label(NSString *text, NSFont *font, NSColor *color) {
    NSTextField *field = [NSTextField labelWithString:text];
    field.font = font;
    field.textColor = color;
    return field;
}

static NSView *capability_row(NSString *title, ReadyRuntimeStatus status, uint32_t feature) {
    NSView *row = [[NSView alloc] init];
    NSTextField *name = label(title, [NSFont systemFontOfSize:14 weight:NSFontWeightMedium],
                              NSColor.labelColor);
    BOOL present = reports_feature(status, feature);
    NSTextField *availability = label(present ? @"Dichiarato dal runtime" : @"Non disponibile",
                                      [NSFont systemFontOfSize:13], NSColor.secondaryLabelColor);
    for (NSView *field in @[name, availability]) {
        field.translatesAutoresizingMaskIntoConstraints = NO;
        [row addSubview:field];
    }
    [NSLayoutConstraint activateConstraints:@[
        [row.heightAnchor constraintGreaterThanOrEqualToConstant:34],
        [name.leadingAnchor constraintEqualToAnchor:row.leadingAnchor],
        [name.centerYAnchor constraintEqualToAnchor:row.centerYAnchor],
        [availability.trailingAnchor constraintEqualToAnchor:row.trailingAnchor],
        [availability.centerYAnchor constraintEqualToAnchor:row.centerYAnchor],
        [availability.leadingAnchor constraintGreaterThanOrEqualToAnchor:name.trailingAnchor constant:20],
    ]];
    return row;
}

@interface ReadyInProcessDelegate : NSObject <NSApplicationDelegate>
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic) ReadyRuntimeStatus status;
@end

@implementation ReadyInProcessDelegate

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    self.status = inspect_runtime();
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 540, 306)
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                       NSWindowStyleMaskMiniaturizable
                                               backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"Ready In Process";

    NSTextField *heading = label(@"Runtime di gioco", [NSFont systemFontOfSize:26 weight:NSFontWeightSemibold],
                                 NSColor.labelColor);
    NSTextField *process = label([NSString stringWithFormat:@"Apple Silicon · Processo %d", getpid()],
                                 [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightRegular],
                                 NSColor.secondaryLabelColor);
    NSString *summary;
    switch (self.status.state) {
        case READY_RUNTIME_ABSENT:
            summary = @"Questa build attende l’adattatore ARM64 nello stesso processo.";
            break;
        case READY_RUNTIME_INCOMPATIBLE:
            summary = @"Il controllo dell’adattatore ARM64 è fallito. Consulta la diagnostica.";
            break;
        case READY_RUNTIME_PROBED:
            summary = @"L’adattatore ha risposto nello stesso processo. La prova verifica il collegamento.";
            break;
        default:
            summary = @"Il controllo del runtime ha restituito uno stato sconosciuto.";
            break;
    }
    NSTextField *message = [NSTextField wrappingLabelWithString:summary];
    message.textColor = NSColor.secondaryLabelColor;
    message.font = [NSFont systemFontOfSize:13];

    NSButton *copy = [NSButton buttonWithTitle:@"Copia diagnostica" target:self action:@selector(copyDiagnostics:)];
    copy.bezelStyle = NSBezelStyleRounded;
    NSStackView *stack = [NSStackView stackViewWithViews:@[
        heading, process,
        capability_row(@"Wine ARM64", self.status, READY_RUNTIME_WINE_ARM64),
        capability_row(@"FEX per x86-64", self.status, READY_RUNTIME_FEX_X86_64),
        capability_row(@"VKD3D su GPU diretta", self.status, READY_RUNTIME_VKD3D_DIRECT),
        message, copy,
    ]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 6;
    [stack setCustomSpacing:18 afterView:process];
    [stack setCustomSpacing:14 afterView:message];
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    NSView *content = self.window.contentView;
    [content addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [stack.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:28],
        [stack.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-28],
        [stack.topAnchor constraintEqualToAnchor:content.topAnchor constant:22],
        [stack.bottomAnchor constraintLessThanOrEqualToAnchor:content.bottomAnchor constant:-18],
    ]];
    for (NSUInteger index = 2; index <= 5; index++) {
        [stack.arrangedSubviews[index].widthAnchor constraintEqualToAnchor:stack.widthAnchor].active = YES;
    }

    NSMenu *mainMenu = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    NSMenu *appMenu = [[NSMenu alloc] initWithTitle:@"Ready In Process"];
    [appMenu addItemWithTitle:@"Esci da Ready In Process" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    [mainMenu addItem:appItem];
    NSApp.mainMenu = mainMenu;
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)copyDiagnostics:(NSButton *)sender {
    NSData *data = diagnostic_data(self.status);
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (!text) return;
    NSPasteboard *pasteboard = NSPasteboard.generalPasteboard;
    [pasteboard clearContents];
    if ([pasteboard setString:text forType:NSPasteboardTypeString]) {
        sender.title = @"Diagnostica copiata";
    }
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)application {
    (void)application;
    return YES;
}

@end

static int usage(const char *executable) {
    fprintf(stderr, "Uso: %s [--probe | --windows-host-probe | --nvidia-host-probe | --nvidia-device-probe | --native-smoke PREFIX | --native-image-smoke PREFIX NTDLL [arm64|amd64] | --native-dispatcher-smoke PREFIX NTDLL | --native-startup-smoke PREFIX NTDLL FIXTURE (arm64|amd64) | --native-fex-boundary-smoke PREFIX NTDLL AMD64_FIXTURE | (--launch | --bootstrap-windows) EXE [--prefix PATH] [-- ARGOMENTI...]]\n", executable);
    fprintf(stderr, "     %s --lkl-address-space-probe USER_BASE KERNEL_BASE END\n", executable);
    return EX_USAGE;
}

static int windows_host_probe(void) {
    ReadyWindowsHost host = ready_inspect_windows_host();
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"reexecPID\":%d,\"profileBuild\":%s,"
           "\"pageSize\":%u,\"sharedDataAddress\":%llu,\"sharedDataMapResult\":%d,\"fileOffset4KiBMapErrno\":%d}\n",
           getpid(), host.reexec_pid, host.configured ? "true" : "false", host.page_size,
           (unsigned long long)host.shared_data_address, host.map_result, ready_probe_4k_file_mapping());
    return ferror(stdout) ? EX_IOERR : EX_OK;
}

static bool parse_address(const char *value, uint64_t *address) {
    if (*value < '0' || *value > '9') return false;
    char *end;
    errno = 0;
    unsigned long long parsed = strtoull(value, &end, 0);
    if (errno != 0 || *end != '\0') return false;
    *address = (uint64_t)parsed;
    return true;
}

static int lkl_address_space_probe(const char *argv[]) {
    uint64_t user_base, kernel_base, window_end;
    ReadyLKLAddressSpace report;
    if (!parse_address(argv[2], &user_base) || !parse_address(argv[3], &kernel_base) ||
        !parse_address(argv[4], &window_end) || ready_probe_lkl_address_space(user_base, kernel_base, window_end, &report) != 0) {
        return usage(argv[0]);
    }
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"pageSize\":%d,"
           "\"userBase\":\"0x%llx\",\"kernelBase\":\"0x%llx\",\"windowEnd\":\"0x%llx\","
           "\"windowsReservedEnd\":\"0x%llx\",\"overlapsWindows\":%s,"
           "\"overlappingMappingStart\":\"0x%llx\",\"overlappingMappingEnd\":\"0x%llx\","
           "\"reserveStatus\":%d,\"releaseStatus\":%d}\n",
           getpid(), getpagesize(), (unsigned long long)user_base, (unsigned long long)kernel_base,
           (unsigned long long)window_end, (unsigned long long)report.windows_reserved_end,
           report.overlaps_windows ? "true" : "false", (unsigned long long)report.overlapping_mapping_start,
           (unsigned long long)report.overlapping_mapping_end, report.reserve_status, report.release_status);
    if (ferror(stdout)) return EX_IOERR;
    return !report.overlaps_windows && report.reserve_status == 0 && report.release_status == 0
        ? EX_OK : EX_UNAVAILABLE;
}

static int nvidia_host_probe(void) {
    ReadyWindowsHost host = ready_inspect_windows_host();
    ReadyNvidiaHostReport report;
    int error = ready_nvidia_probe_host(&report);
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"pageSize\":%u,\"profileBuild\":%s,"
           "\"reexecPID\":%d,\"customX18Available\":%s,"
           "\"enteredCustomMode\":%s,\"remainedInCustomMode\":%s,\"restoredNativeMode\":%s,"
           "\"suspendedInGuest\":%s,\"expectedX18\":\"0x%016llx\",\"suspendedX18\":\"0x%016llx\","
           "\"observedX18\":\"0x%016llx\",\"taskContextSwitches\":%d,"
           "\"suspendStatus\":%d,\"inspectStatus\":%d,\"resumeStatus\":%d,\"error\":%d}\n",
           getpid(), host.page_size, host.configured ? "true" : "false", host.reexec_pid,
           report.available ? "true" : "false", report.entered_custom_mode ? "true" : "false",
           report.remained_in_custom_mode ? "true" : "false", report.restored_native_mode ? "true" : "false",
           report.suspended_in_guest ? "true" : "false", (unsigned long long)report.expected_x18,
           (unsigned long long)report.suspended_x18, (unsigned long long)report.observed_x18,
           report.task_context_switches, report.suspend_status, report.inspect_status, report.resume_status, error);
    if (ferror(stdout)) return EX_IOERR;
    return error == 0 ? EX_OK : EX_UNAVAILABLE;
}

static int nvidia_device_probe(void) {
#ifdef READY_NVIDIA_DEVICE_PROBE
    NSURL *frameworks = [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:@"Contents/Frameworks"];
    __attribute__((objc_precise_lifetime)) NSURL *loader = [frameworks URLByAppendingPathComponent:@"libvulkan.1.dylib"];
    __attribute__((objc_precise_lifetime)) NSURL *backend = [frameworks URLByAppendingPathComponent:@"ReadyGPU.dylib"];
#ifdef READY_NVIDIA_OFFLINE_FIXTURE
    const ReadyDirectVulkanLibraryProvenance provenance = READY_DIRECT_VULKAN_OFFLINE_FIXTURE;
    const char *backend_request = "offline-fixture";
#else
    const ReadyDirectVulkanLibraryProvenance provenance = READY_DIRECT_VULKAN_NVIDIA_OPENPCI;
    const char *backend_request = "nvidia-openpci";
#endif
    const ReadyDirectVulkanLibraryProbeRequest request = {
        .trusted_loader_path = loader.fileSystemRepresentation,
        .trusted_backend_path = backend.fileSystemRepresentation,
        .provenance = provenance,
    };
    ReadyDirectVulkanLibraryProbe *probe = NULL;
    ReadyDirectVulkanLibraryProbeReport report;
    VkResult result = ready_direct_vulkan_library_probe_begin(&request, &probe, &report);
    bool reported_wait = false;
    while (probe != NULL) {
        result = ready_direct_vulkan_library_probe_finish(&probe, UINT64_C(1000000000), &report);
        if (probe != NULL) {
            if (!reported_wait) {
                fprintf(stderr, "Ready In Process: still waiting for the NVIDIA Vulkan submission.\n");
                reported_wait = true;
            }
            if (result != VK_TIMEOUT) {
                const struct timespec delay = { .tv_nsec = 100000000 };
                nanosleep(&delay, NULL);
            }
        }
    }
    if (report.library_error[0] != '\0') fprintf(stderr, "Ready In Process: %s\n", report.library_error);
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"backendRequest\":\"%s\",\"stage\":%u,"
           "\"vulkanResult\":%d,\"vendorID\":%u,\"deviceID\":%u,"
           "\"pci\":{\"domain\":%u,\"bus\":%u,\"device\":%u,\"function\":%u},"
           "\"readbackVerified\":%s,\"bytesVerified\":%u}\n",
           getpid(), backend_request, (unsigned)report.stage, (int)result, report.vendor_id, report.device_id,
           report.pci_address.domain, report.pci_address.bus, report.pci_address.device, report.pci_address.function,
           report.readback_verified ? "true" : "false", report.readback.bytes_verified);
    if (ferror(stdout)) return EX_IOERR;
    return result == VK_SUCCESS && report.readback_verified ? EX_OK : EX_UNAVAILABLE;
#else
    fputs("Ready In Process: no NVIDIA Vulkan backend is bundled.\n", stderr);
    return EX_UNAVAILABLE;
#endif
}

static int native_smoke(const char *prefix) {
    ReadyRuntimeNativeSmokeV1 smoke;
    ReadyRuntimeStatus status = ready_runtime_native_smoke(runtime_provider().fileSystemRepresentation, prefix, &smoke);
    if (status.state != READY_RUNTIME_PROBED) {
        fprintf(stderr, "Ready In Process: %s\n", status.detail);
        return EX_UNAVAILABLE;
    }
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"fexPID\":%d,\"wineServerPID\":%d,"
           "\"wineClientPeerPID\":%d,\"wineProtocol\":%u,\"wineThreadID\":%u}\n",
           getpid(), smoke.fex_pid, smoke.wine_server_pid, smoke.wine_client_peer_pid,
           smoke.wine_protocol, smoke.wine_thread_id);
    return ferror(stdout) ? EX_IOERR : EX_OK;
}

static int native_image_smoke(const char *prefix, const char *ntdll, uint32_t guest_machine) {
    ReadyRuntimeNativeImageV1 image;
    uint32_t fex_context_verified;
    ReadyRuntimeStatus status = ready_runtime_native_image(runtime_provider().fileSystemRepresentation, prefix, ntdll,
                                                            guest_machine, &image, &fex_context_verified);
    if (status.state != READY_RUNTIME_PROBED) {
        fprintf(stderr, "Ready In Process: %s\n", status.detail);
        return EX_UNAVAILABLE;
    }
    printf("{\"architecture\":\"arm64\",\"pid\":%d,\"fexPID\":%d,\"wineServerPID\":%d,"
           "\"wineClientPeerPID\":%d,\"wineProtocol\":%u,\"wineThreadID\":%u,"
           "\"machine\":%u,\"guestMachine\":%u,\"hostPageSize\":%u,\"imageBase\":%llu,\"imageSize\":%llu,"
           "\"ldrInitializeThunk\":%llu,\"unixCallDispatcher\":%llu,\"syscallDispatcher\":%llu,"
           "\"peb\":%llu,\"teb\":%llu,\"stackBase\":%llu,\"stackLimit\":%llu,\"stackReserveStart\":%llu,"
           "\"emulatorStackBase\":%llu,\"emulatorStackLimit\":%llu,\"guardPagesVerified\":true,\"leafVerified\":true,"
           "\"fexWindowsContextVerified\":%s}\n",
           getpid(), image.runtime.fex_pid, image.runtime.wine_server_pid,
           image.runtime.wine_client_peer_pid, image.runtime.wine_protocol, image.runtime.wine_thread_id,
           image.machine, image.guest_machine, image.host_page_size, (unsigned long long)image.mapping_base,
           (unsigned long long)image.mapping_size, (unsigned long long)image.ldr_initialize_thunk,
           (unsigned long long)image.unix_call_dispatcher, (unsigned long long)image.syscall_dispatcher,
           (unsigned long long)image.peb, (unsigned long long)image.teb, (unsigned long long)image.stack_base,
           (unsigned long long)image.stack_limit, (unsigned long long)image.stack_reserve_start,
           (unsigned long long)image.emulator_stack_base, (unsigned long long)image.emulator_stack_limit,
           fex_context_verified == 1 ? "true" : "false");
    return ferror(stdout) ? EX_IOERR : EX_OK;
}

static int take_session_receipt(void) {
    const char *key = "READY_IN_PROCESS_RECEIPT_FD";
    const char *value = getenv(key);
    if (value == NULL) return -1;

    char *end;
    errno = 0;
    long parsed = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed < 3 || parsed > INT_MAX || unsetenv(key) != 0) {
        return -2;
    }
    int descriptor = (int)parsed;
    struct stat properties;
    int flags = fcntl(descriptor, F_GETFL);
    if (flags == -1 || (flags & O_ACCMODE) != O_WRONLY || fstat(descriptor, &properties) != 0 ||
        !S_ISFIFO(properties.st_mode) || fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0 ||
        fcntl(descriptor, F_SETNOSIGPIPE, 1) != 0) {
        return -2;
    }
    return descriptor;
}

static BOOL write_session_receipt(int descriptor, int32_t host_pid, int32_t game_status) {
    char record[128];
    int length = snprintf(record, sizeof(record),
                          "{\"readyPID\":%d,\"gameExitCode\":%d,\"state\":\"returned\"}\n", host_pid, game_status);
    if (length <= 0 || (size_t)length >= sizeof(record)) return NO;
    ssize_t written;
    do {
        written = write(descriptor, record, (size_t)length);
    } while (written < 0 && errno == EINTR);
    return written == length;
}

static int launch_game(int argc, const char *argv[], uint32_t purpose) {
    if (argc < 3 || argv[2][0] != '/') return usage(argv[0]);

    int index = 3;
    const char *prefix = NULL;
    __attribute__((objc_precise_lifetime)) NSURL *defaultPrefix = nil;
    if (index < argc && strcmp(argv[index], "--prefix") == 0) {
        if (index + 1 >= argc || argv[index + 1][0] != '/') return usage(argv[0]);
        prefix = argv[index + 1];
        index += 2;
    } else {
        NSURL *support = [NSFileManager.defaultManager URLsForDirectory:NSApplicationSupportDirectory
                                                                inDomains:NSUserDomainMask].firstObject;
        defaultPrefix = [support URLByAppendingPathComponent:@"Ready In Process/Prefix" isDirectory:YES];
        prefix = defaultPrefix.fileSystemRepresentation;
    }
    if (index < argc && strcmp(argv[index++], "--") != 0) return usage(argv[0]);

    NSString *executable = [NSString stringWithUTF8String:argv[2]];
    if (executable == nil) return usage(argv[0]);
    __attribute__((objc_precise_lifetime)) NSURL *directory =
        [NSURL fileURLWithPath:executable].URLByDeletingLastPathComponent;
    const char *documents = getenv("READY_IN_PROCESS_BENCHMARK_DOCUMENTS");
    __attribute__((objc_precise_lifetime)) NSString *documentsPath = documents == NULL ? nil :
        [NSString stringWithUTF8String:documents];
    if (documents != NULL && documentsPath == nil) return usage(argv[0]);
    ReadyRuntimeGameV1 game = {
        .version = READY_RUNTIME_ABI_V1,
        .size = sizeof(game),
        .host_pid = (int32_t)getpid(),
        .argument_count = (uint32_t)(argc - index),
        .purpose = purpose,
        .executable = argv[2],
        .working_directory = directory.fileSystemRepresentation,
        .wine_prefix = prefix,
        .documents_directory = documentsPath.fileSystemRepresentation,
        .arguments = argv + index,
    };
    int receipt = take_session_receipt();
    if (receipt == -2) {
        fprintf(stderr, "Ready In Process: invalid session receipt pipe.\n");
        return EX_IOERR;
    }
    int32_t game_status;
    ReadyRuntimeStatus status = ready_runtime_launch(runtime_provider().fileSystemRepresentation, &game, &game_status);
    if (receipt >= 0) {
        BOOL complete = status.state != READY_RUNTIME_GAME_EXITED || write_session_receipt(receipt, status.host_pid, game_status);
        close(receipt);
        if (!complete) {
            fprintf(stderr, "Ready In Process: could not write the session receipt.\n");
            return EX_IOERR;
        }
    }
    if (status.state != READY_RUNTIME_GAME_EXITED) {
        fprintf(stderr, "Ready In Process: %s\n", status.detail);
        return EX_UNAVAILABLE;
    }
    if (game_status < 0 || game_status > 255) {
        fprintf(stderr, "Ready In Process: game exit status %d\n", game_status);
        return EX_SOFTWARE;
    }
    return (int)game_status;
}

/* The engine's files ship inside this app: Contents/Resources/Engine holds Wine (wine/), the Linux GPU
 * drivers and their profile (linux/, linux-gpu-profile.conf) and the Windows-side GPU libraries
 * (windows/). Explicit settings in the environment win; Wine's child processes inherit these. */
static void ready_engine_defaults(void)
{
    NSString *root = getenv("READY_ENGINE_ROOT") ? @(getenv("READY_ENGINE_ROOT"))
                                                 : [NSBundle.mainBundle.resourcePath stringByAppendingPathComponent:@"Engine"];
    BOOL directory = NO;
    if (![NSFileManager.defaultManager fileExistsAtPath:root isDirectory:&directory] || !directory) return;
    setenv("READY_ENGINE_ROOT", root.fileSystemRepresentation, 0);
    const struct { const char *variable; NSString *relative; } defaults[] = {
        {"READY_WINE_DIR", @"wine"}, {"READY_NVAPI_DIR", @"windows/nvapi"}, {"READY_NGX_DIR", @"windows/ngx"},
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); ++i) {
        NSString *path = [root stringByAppendingPathComponent:defaults[i].relative];
        if ([NSFileManager.defaultManager fileExistsAtPath:path]) setenv(defaults[i].variable, path.fileSystemRepresentation, 0);
    }
}

static NSURL *resident_launcher(void)
{
    return [NSBundle.mainBundle.privateFrameworksURL URLByAppendingPathComponent:@"libReadyLauncherUI.dylib"];
}

/* Before the interface is loaded and before Ready starts another program: macOS refuses to hold a file that
 * runs already. READY_HOLD_INTERFACE=0 leaves everything to macOS. */
static int hold_interface(void)
{
    const char *wanted = getenv("READY_HOLD_INTERFACE");
    if (wanted && !strcmp(wanted, "0")) return EX_OK;
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const ReadyHeldCode held = ready_hold_code([NSBundle.mainBundle.bundlePath
        stringByAppendingPathComponent:@"Contents"].fileSystemRepresentation);
    fprintf(stderr, "READY_MEMORY held files=%u refused=%u mb=%zu of=%zu ms=%llu\n", held.files, held.refused,
            held.bytes >> 20, held.wanted >> 20, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000);
    return held.files && !held.refused && held.bytes == held.wanted ? EX_OK : EX_SOFTWARE;
}

static int run_resident_launcher(NSURL *library, const char *argv[], bool interface)
{
    __attribute__((objc_precise_lifetime)) NSURL *executable = NSBundle.mainBundle.executableURL;
    int error = ready_prepare_launcher_host(executable.fileSystemRepresentation, argv,
                                            NSBundle.mainBundle.bundleIdentifier.UTF8String);
    if (error == READY_HOST_HANDED_OVER) return EX_OK;
    if (error) {
        fprintf(stderr, "Ready: resident address layout unavailable (%s)\n", strerror(error));
        return EX_UNAVAILABLE;
    }
    if (interface) hold_interface();
    void *handle = dlopen(library.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (handle == NULL) {
        fprintf(stderr, "Ready: could not load resident launcher (%s)\n", dlerror());
        return EX_UNAVAILABLE;
    }
    int32_t (*launch)(void) = (int32_t (*)(void))dlsym(handle, "ready_launcher_run");
    if (!launch) {
        fputs("Ready: resident launcher entry missing\n", stderr);
        return EX_UNAVAILABLE;
    }
    fprintf(stderr, "READY_RESIDENT_LAUNCHER pid=%d page_size=%d\n", getpid(), getpagesize());
    return (int)launch();
}

static bool has_argument(int argc, const char *argv[], const char *name)
{
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], name)) return true;
    return false;
}

static NSURL *resident_display_module(void)
{
    return [NSBundle.mainBundle.privateFrameworksURL URLByAppendingPathComponent:@"libReadyResidentDisplay.dylib"];
}

// Use the very same installation read lease and pinned-file validator as
// ReadySessionHost. The resident process retains the lease through Wine exit.
struct linux_installation_lease {
    int *fds;
    size_t count;
};

__attribute__((visibility("default"), used))
void ready_linux_installation_release_v1(void *opaque)
{
    struct linux_installation_lease *lease = opaque;
    if (!lease) return;
    for (size_t i = 0; i < lease->count; ++i) close(lease->fds[i]);
    free(lease->fds);
    free(lease);
}

__attribute__((visibility("default"), used))
int ready_linux_installation_open_v1(const char *installation, const char *locks,
                                    const char *image, const char *sha256, void **owner)
{
    if (!installation || !locks || !image || !owner || !ready_steam_digest_valid(sha256)) return EX_USAGE;
    char root[PATH_MAX];
    if (!realpath(installation, root) || strcmp(root, installation) || !strcmp(root, "/")) return EX_USAGE;
    if (!*owner) {
        struct linux_installation_lease *lease = calloc(1, sizeof(*lease));
        if (!lease) return EX_OSERR;
        const int result = ready_installation_read_lease(root, locks, &lease->fds, &lease->count);
        if (result) { free(lease); return result; }
        *owner = lease;
    }
    return ready_steam_pinned_file(image, sha256, root, 0) ? 0 : EX_PROTOCOL;
}

// The launcher dylib supplies the existing WSD input endpoint. A Vulkan
// guest uses the resident executable as the authenticated local socket peer.
__attribute__((visibility("default"), used))
void *ready_resident_linux_window_open_v1(const char *directory, uint32_t width, uint32_t height, uint32_t hz)
{
    if (!NSThread.isMainThread || !directory || directory[0] != '/') return NULL;
    Class viewClass = NSClassFromString(@"ReadyLinuxGameView");
    if (!viewClass) return NULL;
    NSString *root = [NSFileManager.defaultManager stringWithFileSystemRepresentation:directory length:strlen(directory)];
    NSError *error = nil;
    ReadyLinuxGameView *view = [[viewClass alloc] initWithFrame:NSMakeRect(0, 0, width, height)
                                                socketDirectory:root
                                                  guestHostPath:NSBundle.mainBundle.executablePath error:&error];
    if (!view || ![view configureResidentDisplayWidth:width height:height refreshHz:hz]) {
        fprintf(stderr, "READY_LINUX_WSD setup failed code=%ld\n", (long)error.code);
        [view stop];
        return NULL;
    }
    view.requiresGameFrame = YES;
    view.inputOnly = YES;
    return (__bridge_retained void *)view;
}

__attribute__((visibility("default"), used))
void ready_resident_linux_window_state_v1(void *endpoint, int state)
{
    if (!NSThread.isMainThread || !endpoint) return;
    ReadyLinuxGameView *view = (__bridge ReadyLinuxGameView *)endpoint;
    if (state < 0) {
        [view stop];
        CFRelease(endpoint);
    } else {
        view.overlayVisible = state != 0;
        if (!state) [view residentDisplayDidPresent];
    }
}

static void configure_resident_display_paths(void)
{
    NSURL *frameworks = NSBundle.mainBundle.privateFrameworksURL;
    NSURL *assets = [NSBundle.mainBundle.resourceURL URLByAppendingPathComponent:@"ReadyExternalDisplay"];
    setenv("QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", "1", 0);
    setenv("QT_QPA_PLATFORM", "cocoa", 1);
    setenv("QT_VULKAN_LIB", [frameworks URLByAppendingPathComponent:@"libvulkan.1.dylib"].fileSystemRepresentation, 1);
    setenv("READY_DISPLAY_LIBRARY_BACKEND", ready_gpu_backend(frameworks).fileSystemRepresentation, 1);
    setenv("READY_DISPLAY_LIBRARY_PRESENT", [frameworks URLByAppendingPathComponent:@"ReadyVulkanPresent.dylib"].fileSystemRepresentation, 1);
    setenv("READY_DISPLAY_LIBRARY_SCENE", [assets URLByAppendingPathComponent:@"ReadyLibrary.qml"].fileSystemRepresentation, 1);
}

static void save_display_environment(NSMutableDictionary *saved, NSString *key)
{
    if (saved[key]) return;
    const char *old = getenv(key.UTF8String);
    saved[key] = old ? @(old) : NSNull.null;
}

static bool display_setting(NSString *key)
{
    return [key hasPrefix:@"READY_DISPLAY_"] || [@[@"READY_LINUX_GPU_PCI_ID", @"READY_LINUX_GPU_VENDOR", @"READY_GPU_SERVICE",
        @"READY_PRESENT_MODE", @"READY_SWAPCHAIN_IMAGES", @"READY_RENDER_QUEUE", @"READY_FRAMES_IN_FLIGHT",
        @"READY_PRESENT_ASYNC"] containsObject:key];
}

bool ready_display_environment(NSDictionary<NSString *, NSString *> *settings)
{
    for (NSString *key in settings)
        if (display_setting(key) && setenv(key.UTF8String, [settings[key] UTF8String], 1)) return false;
    configure_resident_display_paths();
    return true;
}

/* The AppKit library calls this while running in the provisioned Ready binary.
 * The callbacks transfer input and QML actions directly in the same process. */
__attribute__((visibility("default"), used)) int ready_run_embedded_display_v1(const char *model,
    const char *const *environment, size_t count, void *owner, ReadyResidentDisplayConnect connect,
    ReadyResidentDisplayReceive receive)
{
    if (!NSThread.isMainThread || getpagesize() != 4096 || !model || model[0] != '/' || !owner || !connect || !receive)
        return EX_USAGE;
    void *handle = dlopen(resident_display_module().fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!handle) return EX_UNAVAILABLE;
    ReadyResidentDisplayEmbed run = (ReadyResidentDisplayEmbed)dlsym(handle, "ready_resident_display_embed_v2");
    if (!run) return EX_UNAVAILABLE;
    NSMutableDictionary *saved = [NSMutableDictionary dictionary];
    for (size_t i = 0; i < count; ++i) {
        NSString *entry = @(environment[i]);
        NSRange separator = [entry rangeOfString:@"="];
        if (separator.location == NSNotFound) continue;
        NSString *key = [entry substringToIndex:separator.location];
        if (!display_setting(key)) continue;
        save_display_environment(saved, key);
        setenv(key.UTF8String, [[entry substringFromIndex:separator.location + 1] UTF8String], 1);
    }
    for (NSString *key in @[@"QT_MAC_DISABLE_FOREGROUND_APPLICATION_TRANSFORM", @"QT_QPA_PLATFORM", @"QT_VULKAN_LIB",
                            @"READY_DISPLAY_LIBRARY_MODEL", @"READY_DISPLAY_LIBRARY_BACKEND",
                            @"READY_DISPLAY_LIBRARY_PRESENT", @"READY_DISPLAY_LIBRARY_SCENE"])
        save_display_environment(saved, key);
    configure_resident_display_paths();
    /* The library draws in its own process on the card. Nothing of the card is opened here. */
    const char *direct = getenv("READY_DISPLAY_LIBRARY_DIRECT");
    if (direct && !strcmp(direct, "1")) {
        NSDictionary<NSString *, NSString *> *values = ready_gpu_owner_environment(true);
        if (!values) return EX_UNAVAILABLE;
        for (NSString *key in values) {
            save_display_environment(saved, key);
            if (values[key].length) setenv(key.UTF8String, values[key].UTF8String, 1);
            else unsetenv(key.UTF8String);
        }
    }
    const ReadyResidentDisplayClient client = {owner, connect, receive};
    const int status = run(NSBundle.mainBundle.executableURL.fileSystemRepresentation, model, &client);
    for (NSString *key in saved) {
        id value = saved[key];
        if (value == NSNull.null) unsetenv(key.UTF8String);
        else setenv(key.UTF8String, [value UTF8String], 1);
    }
    return status;
}

static int run_resident_display(int argc, const char *argv[])
{
    __attribute__((objc_precise_lifetime)) NSURL *executable = NSBundle.mainBundle.executableURL;
    const int error = ready_prepare_windows_host(executable.fileSystemRepresentation, argv);
    if (error) {
        fprintf(stderr, "Ready: resident display layout unavailable (%s)\n", strerror(error));
        return EX_UNAVAILABLE;
    }
    NSURL *module = resident_display_module();
    void *handle = dlopen(module.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!handle) {
        fprintf(stderr, "Ready: could not load resident display (%s)\n", dlerror());
        return EX_UNAVAILABLE;
    }
    ReadyResidentDisplayRun run = (ReadyResidentDisplayRun)dlsym(handle, "ready_resident_display_run");
    if (!run) return EX_UNAVAILABLE;
    const char *data_root = NULL;
    for (int i = 1; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--data-root")) data_root = argv[i + 1];
    if (!data_root || data_root[0] != '/' || !data_root[1]) {
        fputs("Ready: resident display validation requires an explicit --data-root\n", stderr);
        return EX_USAGE;
    }
    NSURL *library = resident_launcher();
    void *ui = dlopen(library.fileSystemRepresentation, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!ui) return EX_UNAVAILABLE;
    ReadyResidentModelOpen open_model = (ReadyResidentModelOpen)dlsym(ui, "ready_resident_model_open");
    ReadyResidentModelClose close_model = (ReadyResidentModelClose)dlsym(ui, "ready_resident_model_close");
    if (!open_model || !close_model) return EX_UNAVAILABLE;
    configure_resident_display_paths();
    fprintf(stderr, "READY_RESIDENT_DISPLAY pid=%d page_size=%d\n", getpid(), getpagesize());
    return run(argc, (char **)argv, data_root, open_model, close_model);
}

#include "ReadyLinuxSteam.inc"

int main(int argc, const char *argv[]) {
    if (argc >= 3 && !strcmp(argv[1], "--wine-title-root")) return ready_wine_title_root(argc, argv);
    if (argc == 2 && !strcmp(argv[1], "--linux-title-again")) return ready_linux_title_again(false);
    if (argc == 2 && !strcmp(argv[1], "--linux-title-mode")) return ready_linux_title_again(true);
    /* Its descendants open the driver for themselves, and Cocoa would spoil that for them. */
    if (argc == 3 && !strcmp(argv[1], "--linux-title-host") && (getenv("READY_SHARED_FAMILY") || ready_linux_title_apple())) {
        char executable[PROC_PIDPATHINFO_MAXSIZE];
        if (proc_pidpath(getpid(), executable, sizeof(executable)) <= 0 ||
            (getpagesize() != 4096 && setenv("MallocNanoZone", "0", 1))) return EX_OSERR;
        return ready_prepare_windows_host(executable, argv) ? EX_UNAVAILABLE : ready_linux_title_family(argv[2]);
    }
    @autoreleasepool {
        const bool linuxStoreServer = argc == 2 && getenv("READY_LINUX_STORE_FAMILY") &&
            (!strcmp(argv[1], "-k") || !strcmp(argv[1], "-w"));
        if (linuxStoreServer || (argc >= 3 && !strcmp(argv[1], "--ready-linux-store")))
            return ready_linux_store_main(argc, argv, linuxStoreServer);
        ready_engine_defaults();
        if (argc == 3 && !strcmp(argv[1], "--gpu-service")) return ready_enter_gpu_service(argv[2]);
        if (ready_wants_gpu_owner(argc, argv)) return ready_enter_gpu_owner(argc, argv);
        if (argc == 3 && !strcmp(argv[1], "--linux-title-host")) {
            __attribute__((objc_precise_lifetime)) NSURL *executable = NSBundle.mainBundle.executableURL;
            /* Same allocator and page size as a resident Linux title inside the launcher. */
            if (getpagesize() != 4096 && setenv("MallocNanoZone", "0", 1)) return EX_OSERR;
            if (ready_prepare_windows_host(executable.fileSystemRepresentation, argv)) return EX_UNAVAILABLE;
            return ready_linux_title_host(argv[2]);
        }
        /* Scripts/build_ready.py asks this of every app it has built. */
        if (argc == 2 && !strcmp(argv[1], "--held-code-probe")) return hold_interface();
        const bool displayProbe = has_argument(argc, argv, "--resident-display-probe");
        const char *linuxGuest = getenv("READY_DISPLAY_LIBRARY_LINUX_GUEST_TEST");
        const char *transfer = getenv("READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST");
        const bool launcher = argc == 1 || (argc > 1 && (!strcmp(argv[1], "--data-root") || !strcmp(argv[1], "--display-library") ||
                              !strcmp(argv[1], "--launch-installed-game")));
        const bool linuxApp = launcher && [NSFileManager.defaultManager isReadableFileAtPath:
            [NSBundle.mainBundle.privateFrameworksPath stringByAppendingPathComponent:@"libReadyLinuxResident.dylib"]];
        if (getpagesize() != 4096 && (linuxApp ||
            (displayProbe && ((linuxGuest && *linuxGuest) || getenv("READY_DISPLAY_LIBRARY_LINUX_TITLE_TEST")) &&
             transfer && !strcmp(transfer, "1")))) {
            // Darwin's nano zone can split the high virtual address range
            // required by Linux Wine. Select the allocator before the 4 KiB
            // re-exec. An existing host mapping must never be displaced.
            if (setenv("MallocNanoZone", "0", 1)) return EX_OSERR;
        }
        if (has_argument(argc, argv, "--frontend-self-test")) {
            NSURL *library = resident_launcher();
            if (access(library.fileSystemRepresentation, R_OK) == 0) {
                const int code = run_resident_launcher(library, argv, false);
                if (code || !displayProbe) return code;
            }
        }
        if (displayProbe) return run_resident_display(argc, argv);
        if (argc == 1 || !strcmp(argv[1], "--data-root") || !strcmp(argv[1], "--launch-installed-game") ||
            !strcmp(argv[1], "--import-epic-windows") || !strcmp(argv[1], "--verify-epic-windows") ||
            !strcmp(argv[1], "--diagnostics") || !strcmp(argv[1], "--display-library")) {
            NSURL *library = resident_launcher();
            if (access(library.fileSystemRepresentation, R_OK) == 0) return run_resident_launcher(library, argv, launcher);
        }
        /* The launcher validates and resolves the ready-wine symlink.
         * Accept the same Wine command line under the canonical executable,
         * and leave Wine's internal re-executions and host options intact. */
        if (argc > 1 && argv[1][0] != '-' && !getenv("WINELOADERNOEXEC")) {
            const char **shifted = calloc((size_t)argc + 2, sizeof(char *));
            if (!shifted) return EX_OSERR;
            shifted[0] = argv[0];
            shifted[1] = "--wine";
            for (int i = 1; i < argc; ++i) shifted[i + 1] = argv[i];
            argv = shifted;
            argc += 1;
        }
        BOOL hostProbe = argc == 2 && strcmp(argv[1], "--windows-host-probe") == 0;
        BOOL nvidiaProbe = argc == 2 && strcmp(argv[1], "--nvidia-host-probe") == 0;
        BOOL nvidiaDeviceProbe = argc == 2 && strcmp(argv[1], "--nvidia-device-probe") == 0;
        BOOL nvidiaPresentProbe = argc == 2 && strcmp(argv[1], "--nvidia-present-probe") == 0;
        BOOL lklAddressProbe = argc == 5 && strcmp(argv[1], "--lkl-address-space-probe") == 0;
        BOOL gameLaunch = argc > 1 && strcmp(argv[1], "--launch") == 0;
        BOOL bootstrap = argc > 1 && strcmp(argv[1], "--bootstrap-windows") == 0;
        BOOL wineLaunch = argc > 2 && strcmp(argv[1], "--wine") == 0;
        if (argc > 1 && argv[1][0] != '-' && getenv("READY_WINE_DIR") && getenv("WINELOADERNOEXEC"))
            return ready_wine_loader(argc, argv);
        if (hostProbe || nvidiaProbe || nvidiaDeviceProbe || nvidiaPresentProbe || lklAddressProbe || gameLaunch || bootstrap ||
            wineLaunch) {
            __attribute__((objc_precise_lifetime)) NSURL *executable = NSBundle.mainBundle.executableURL;
            int error = ready_prepare_windows_host(executable.fileSystemRepresentation, argv);
            if (error != 0) {
                fprintf(stderr, "Ready In Process: Windows host layout unavailable (%s).\n", strerror(error));
                return EX_UNAVAILABLE;
            }
            if (gameLaunch || bootstrap) {
                ReadyWindowsHost host = ready_inspect_windows_host();
                if (host.configured && (host.page_size != 4096 || host.map_result != 0)) {
                    fprintf(stderr, "Ready In Process: Windows shared-data slot is unavailable (Mach status %d).\n",
                            host.map_result);
                    return EX_UNAVAILABLE;
                }
            }
        }
        if (wineLaunch) return ready_wine_launch(argc, argv);
        if (hostProbe) return windows_host_probe();
        if (lklAddressProbe) return lkl_address_space_probe(argv);
        if (nvidiaProbe) return nvidia_host_probe();
        if (nvidiaDeviceProbe) return nvidia_device_probe();
#ifdef READY_NVIDIA_DEVICE_PROBE
        if (nvidiaPresentProbe) return ready_nvidia_present_probe();
#else
        if (nvidiaPresentProbe) { fputs("Ready In Process: no NVIDIA Vulkan backend is bundled.\n", stderr); return EX_SOFTWARE; }
#endif
        if (argc == 2 && strcmp(argv[1], "--probe") == 0) {
            NSData *data = diagnostic_data(inspect_runtime());
            if (!data) return EX_SOFTWARE;
            fwrite(data.bytes, 1, data.length, stdout);
            fputc('\n', stdout);
            return ferror(stdout) ? EX_IOERR : EX_OK;
        }
        if (argc == 3 && strcmp(argv[1], "--native-smoke") == 0) return native_smoke(argv[2]);
        if ((argc == 4 || argc == 5) && strcmp(argv[1], "--native-image-smoke") == 0) {
            uint32_t machine = READY_RUNTIME_PE_ARM64;
            if (argc == 5 && strcmp(argv[4], "amd64") == 0) machine = READY_RUNTIME_PE_AMD64;
            else if (argc == 5 && strcmp(argv[4], "arm64") != 0) return usage(argv[0]);
            return native_image_smoke(argv[2], argv[3], machine);
        }
        if (argc == 4 && strcmp(argv[1], "--native-dispatcher-smoke") == 0) {
            ReadyRuntimeStatus status = ready_runtime_native_dispatcher(runtime_provider().fileSystemRepresentation,
                                                                        argv[2], argv[3]);
            if (status.state != READY_RUNTIME_PROBED) {
                fprintf(stderr, "Ready In Process: %s\n", status.detail);
                return EX_UNAVAILABLE;
            }
            return ferror(stdout) ? EX_IOERR : EX_OK;
        }
        const bool startup = argc == 6 && strcmp(argv[1], "--native-startup-smoke") == 0;
        const bool fexBoundary = argc == 5 && strcmp(argv[1], "--native-fex-boundary-smoke") == 0;
        if (startup || fexBoundary) {
            NSURL *provider = runtime_provider();
            ReadyRuntimeStatus status;
            if (startup) {
                uint32_t machine;
                if (strcmp(argv[5], "arm64") == 0) machine = READY_RUNTIME_PE_ARM64;
                else if (strcmp(argv[5], "amd64") == 0) machine = READY_RUNTIME_PE_AMD64;
                else return usage(argv[0]);
                status = ready_runtime_native_startup(provider.fileSystemRepresentation, argv[2], argv[3], argv[4], machine);
            } else {
                status = ready_runtime_native_fex_boundary(provider.fileSystemRepresentation, argv[2], argv[3], argv[4]);
            }
            if (status.state != READY_RUNTIME_PROBED) {
                fprintf(stderr, "Ready In Process: %s\n", status.detail);
                return EX_UNAVAILABLE;
            }
            return ferror(stdout) ? EX_IOERR : EX_OK;
        }
        if (gameLaunch || bootstrap) return launch_game(argc, argv, bootstrap ?
            READY_RUNTIME_HEADLESS_BOOTSTRAP : READY_RUNTIME_DIRECT_GAME);
        if (argc != 1) return usage(argv[0]);

        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        __attribute__((objc_precise_lifetime)) ReadyInProcessDelegate *delegate = [[ReadyInProcessDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return EX_OK;
}

// SPDX-License-Identifier: GPL-3.0-only
// CPU-only roles of the signed Ready executable. The guardian still owns
// stdin, the status pipe, the lifetime channel and the exact-prefix lease.
#include "../LinuxWine/bridge/ReadyLinuxResident.h"
#include "ReadyLinuxFiles.h"

static int32_t linux_store_no_graphics(void *context, struct ReadyLinuxMessage *message)
{
    (void)context;
    (void)message;
    return -ENOTSUP;
}

static NSString *linux_store_directory(const char *key, bool userPrivate)
{
    const char *path = getenv(key);
    char canonical[PATH_MAX];
    struct stat info;
    if (!path || path[0] != '/' || !path[1] || !realpath(path, canonical) || strcmp(path, canonical) ||
        lstat(path, &info) || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() ||
        (info.st_mode & (userPrivate ? 077 : 022))) return nil;
    return [NSString stringWithUTF8String:path];
}

static bool linux_store_worker_pe_x64(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    unsigned char dos[64], pe[26];
    const bool header = pread(fd, dos, sizeof(dos), 0) == sizeof(dos) && dos[0] == 'M' && dos[1] == 'Z';
    const uint32_t offset = header ? (uint32_t)dos[60] | ((uint32_t)dos[61] << 8) |
        ((uint32_t)dos[62] << 16) | ((uint32_t)dos[63] << 24) : 0;
    const bool valid = offset >= sizeof(dos) && offset < (1u << 20) &&
        pread(fd, pe, sizeof(pe), offset) == sizeof(pe) && !memcmp(pe, "PE\0\0", 4) &&
        pe[4] == 0x64 && pe[5] == 0x86 && (pe[22] & 0x02) && !(pe[23] & 0x20) &&
        pe[24] == 0x0b && pe[25] == 0x02;
    close(fd);
    return valid;
}

static int ready_linux_store_main(int argc, const char *argv[], bool server)
{
    if (!getenv("READY_STEAM_WINE_BOUNDARY") || strcmp(getenv("READY_STEAM_WINE_BOUNDARY"), "session-seatbelt-v2") ||
        !getenv("READY_STEAM_WINE_PREFIX_NONCE") || !getenv("steam_master_ipc_name_override")) return EX_USAGE;
    if (getpagesize() != 4096) {
        if (setenv("MallocNanoZone", "0", 1) ||
            ready_prepare_windows_host(NSBundle.mainBundle.executablePath.fileSystemRepresentation, argv))
            return EX_UNAVAILABLE;
    }
    if (getpagesize() != 4096) return EX_UNAVAILABLE;
    NSString *prefix = linux_store_directory("WINEPREFIX", true);
    NSString *ipc = linux_store_directory("READY_LINUX_STORE_IPC", true);
    NSString *family = linux_store_directory("READY_LINUX_STORE_FAMILY", true);
    NSString *game = linux_store_directory("READY_LINUX_STORE_GAME", false);
    NSString *dotnet = linux_store_directory("READY_LINUX_STORE_DOTNET", false);
    NSString *client = linux_store_directory("READY_LINUX_STORE_CLIENT", false);
    NSString *worker = linux_store_directory("READY_LINUX_STORE_WORKER", false);
    const char *role = getenv("READY_LINUX_STORE_NATIVE_WORKER");
    const bool nativeWorker = role && !strcmp(role, "native-pe-v1");
    if (!nativeWorker) return EX_CONFIG;
    NSString *workerName = @"ReadySteamHost.exe";
    if (!prefix || !ipc || !family || !game || !dotnet || !client || !worker) return EX_CONFIG;
    const bool vulkan = [prefix.lastPathComponent isEqualToString:@"prefix-vulkan"];
    if (!vulkan && ![prefix.lastPathComponent isEqualToString:@"prefix"]) return EX_CONFIG;
    NSString *bundle = NSBundle.mainBundle.bundlePath;
    NSString *runtime = [bundle stringByAppendingPathComponent:@"Contents/Resources/ReadySupport/LinuxWine"];
    NSString *module = [bundle stringByAppendingPathComponent:@"Contents/Frameworks/libReadyLinuxResident.dylib"];
    NSData *manifest = [NSData dataWithContentsOfFile:[runtime stringByAppendingPathComponent:@"runtime.json"]];
    NSDictionary *receipt = manifest ? [NSJSONSerialization JSONObjectWithData:manifest options:0 error:nil] : nil;
    if (![receipt isKindOfClass:NSDictionary.class] ||
        ![receipt[@"residentModule"] isKindOfClass:NSDictionary.class]) return EX_CONFIG;
    NSString *digest = receipt[@"residentModule"][@"signedSHA256"];
    if (![digest isKindOfClass:NSString.class] || !ready_steam_digest_valid(digest.UTF8String) ||
        !ready_steam_pinned_file(module.fileSystemRepresentation, digest.UTF8String, bundle.fileSystemRepresentation, 0))
        return EX_PROTOCOL;
    const bool setup = !server && argc == 3 && !strcmp(argv[2], "bootstrap");
    const bool peer = !server && argc == 3 && !strcmp(argv[2], "--native-sdk-peer");
    const bool online = !server && (argc == 3 || argc == 5) && !strcmp(argv[2], "--native-online-host");
    const bool offline = !server && argc == 3 &&
        (!strcmp(argv[2], "--wine-lifeline-check") || !strcmp(argv[2], "--wine-resident-control-check"));
    if (!server && !setup && !peer && !online && !offline) return EX_USAGE;
    if (online && argc == 5 && strcmp(argv[3], "-private_ip_override")) return EX_USAGE;
    if (online || peer) {
        if (!ready_steam_digest_valid(getenv("READY_LINUX_STORE_IMAGE_SHA256")) ||
            !ready_steam_digest_valid(getenv("READY_STEAM_SDK_SHA256")) ||
            !ready_steam_validate_windows_images(game.fileSystemRepresentation,
                getenv("READY_LINUX_STORE_IMAGE"), getenv("READY_LINUX_STORE_IMAGE_SHA256"),
                getenv("READY_LINUX_STORE_SDK"), getenv("READY_STEAM_SDK_SHA256"))) return EX_PROTOCOL;
    }
    if (online || peer || offline) {
        const char *pin = getenv("READY_LINUX_STORE_WORKER_SHA256");
        NSString *workerImage = [worker stringByAppendingPathComponent:workerName];
        if (!ready_steam_digest_valid(pin) ||
            !ready_steam_pinned_file(workerImage.fileSystemRepresentation, pin, worker.fileSystemRepresentation, 0) ||
            (nativeWorker && !linux_store_worker_pe_x64(workerImage.fileSystemRepresentation)))
            return EX_PROTOCOL;
    }
    (void)ready_prepare_linux_files();
    void *handle = dlopen(module.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    ReadyLinuxResidentRun enter = handle ? (ReadyLinuxResidentRun)dlsym(handle, "ready_linux_guest_v2") : NULL;
    if (!enter) return EX_UNAVAILABLE;
    NSArray<NSString *> *command;
    if (server) {
        command = @[@"/opt/wine/bin/wineserver", @(argv[1])];
    } else if (setup && receipt[@"prefixGraphics"]) {
        NSDictionary *tool = receipt[@"prefixGraphics"];
        if (![tool isKindOfClass:NSDictionary.class] || ![tool[@"version"] isEqual:@1] ||
            ![tool[@"sha256"] isKindOfClass:NSString.class]) return EX_PROTOCOL;
        NSString *image = [runtime stringByAppendingPathComponent:@READY_LINUX_PREFIX_GRAPHICS];
        const char *pin = [tool[@"sha256"] UTF8String];
        if (!ready_steam_digest_valid(pin) ||
            !ready_steam_pinned_file(image.fileSystemRepresentation, pin, runtime.fileSystemRepresentation, 0))
            return EX_PROTOCOL;
        command = @[@"/opt/wine/bin/wine", @READY_LINUX_PREFIX_COMMAND, vulkan ? @"vulkan" : @"apple"];
    } else if (setup) {
        command = @[@"/opt/wine/bin/wine", @"reg", @"add", @"HKCU\\Software\\Wine\\Drivers",
                    @"/v", @"Graphics", @"/t", @"REG_SZ", @"/d", @"obelisk", @"/f"];
    } else {
        NSMutableArray<NSString *> *args = [@[@"/opt/wine/bin/wine"] mutableCopy];
        [args addObject:[@"Z:\\opt\\ready-steam\\host\\" stringByAppendingString:workerName]];
        [args addObject:@(argv[2])];
        if (peer || online) [args addObject:@"Z:\\opt\\ready-steam\\client"];
        if (peer) {
            NSString *sdk = @(getenv("READY_LINUX_STORE_SDK"));
            NSString *suffix = [sdk substringFromIndex:game.length];
            if ([suffix containsString:@":"] || [suffix containsString:@"\\"]) return EX_USAGE;
            [args addObject:[@"Z:\\game" stringByAppendingString:
                [suffix stringByReplacingOccurrencesOfString:@"/" withString:@"\\"]]];
        }
        if (online && argc == 5) [args addObjectsFromArray:@[@(argv[3]), @(argv[4])]];
        command = args;
    }
    NSMutableArray<NSString *> *environment = [@[
        @"HOME=/home", @"USER=user", @"LOGNAME=user", @"PATH=/opt/wine/bin:/usr/bin:/bin",
        @READY_LINUX_WINE_CTYPE, @READY_LINUX_WINE_ARCH,
        vulkan ? @"WINEPREFIX=/home/prefix-vulkan" : @"WINEPREFIX=/home/prefix",
        @"WINE_HOST_PAGE_SIZE=4096", @"WINEDEBUG=-all", @"WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock",
        @"WINEDLLOVERRIDES=mscoree=b;mshtml=d;winemenubuilder.exe=d;steamclient,steamclient64=n"
    ] mutableCopy];
    // Transport the original provider's selected namespace and policy.
    // The authentication frame is never converted to an argument or env var.
    for (NSString *key in @[@"READY_STEAM_WINE_BOUNDARY", @"READY_STEAM_WINE_PREFIX_NONCE",
                            @"steam_master_ipc_name_override", @"READY_STEAM_SDK_SHA256",
                            @"READY_STEAM_WINE_LOGIN_POLICY", @"READY_STEAM_WINE_CREDENTIAL_MODE"]) {
        const char *value = getenv(key.UTF8String);
        if (value) [environment addObject:[NSString stringWithFormat:@"%@=%s", key, value]];
    }
    const char *args[16], *env[24];
    if (command.count > 16 || environment.count > 24) return EX_USAGE;
    for (NSUInteger i = 0; i < command.count; ++i) args[i] = command[i].UTF8String;
    for (NSUInteger i = 0; i < environment.count; ++i) env[i] = environment[i].UTF8String;
    const struct ReadyLinuxSteamLibraries libraries = {client.fileSystemRepresentation,
        dotnet.fileSystemRepresentation, worker.fileSystemRepresentation};
    const struct ReadyLinuxSessionPaths paths = {.size = sizeof(paths), .ipc = ipc.fileSystemRepresentation,
        .vulkan = [runtime stringByAppendingPathComponent:(vulkan ? @"vulkan" : @"windows")].fileSystemRepresentation, .cwd = "/",
        .family = family.fileSystemRepresentation,
        .familyMode = setup ? READY_LINUX_FAMILY_CREATE :
                      (online || offline) ? READY_LINUX_FAMILY_SERVE : READY_LINUX_FAMILY_JOIN,
        .steam = &libraries};
    const struct ReadyLinuxLaunch call = {.size = sizeof(call), .argc = (uint32_t)command.count,
        .envc = (uint32_t)environment.count,
        .root = [runtime stringByAppendingPathComponent:@"rootfs"].fileSystemRepresentation,
        .wine = [runtime stringByAppendingPathComponent:@"wine"].fileSystemRepresentation,
        .home = prefix.stringByDeletingLastPathComponent.fileSystemRepresentation,
        .title = game.fileSystemRepresentation, .argv = args, .envp = env,
        .dispatch = linux_store_no_graphics, .session = &paths};
    int status = enter(&call);
    if (offline && status) {
        // The lifetime probe uses stderr as its read-only pipe. Emit only
        // a numeric result to its test harness. No online role logs here.
        printf("{\"stage\":\"linux_control_failure\",\"status\":%d}\n", status);
    }
    return status < 0 || status > 255 ? EX_SOFTWARE : status;
}

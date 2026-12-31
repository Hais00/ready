// SPDX-License-Identifier: GPL-3.0-only
/* Wine outside Ready, with a driver of its own.
 *
 *   Ready ─ starts ─> ReadyGPUOwner ─ starts ─> ReadyEngine: Wine, its ICD and VkDevice
 *
 * The owner is the only process with the PCI function, the Linux kernel and the
 * kernel driver. The Wine process is an ordinary client of it. Ready has neither:
 * it shows the picture of a remote layer and forwards input.
 *
 * READY_GPU_SERVICE=SOCKET names an owner that Ready already started, for the library
 * and every game. This process then becomes ReadyGPUOwner --join, which asks that owner
 * to start the engine as its child and ends with it.
 *
 * READY_SEPARATE_WINE=1 selects it for both profiles. Darwin Wine keeps its own
 * hosted presentation. A Linux title runs in --linux-title-host SOCKET, below.
 * With an owner the host is only the first of the title's processes, and each of them
 * opens the driver for itself (DisplayLibrary/ReadyLinuxFamily.h).
 * READY_SEPARATE_WINE=own runs that host without an owner, for a card or an output
 * the owner does not serve: the title's process then holds the card itself. */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <unistd.h>
#include "DisplayLibrary/ReadyLinuxFamily.h"
#include "DisplayLibrary/ReadyResidentDisplay.h"
#include "../LinuxWine/bridge/ReadyLinuxResident.h"
#include "../LinuxWine/cuda/ReadyLinuxCudaHost.h"
#include "ReadyLinuxFiles.h"
#include "ReadySeparateWine.h"
#include "ReadyWindowsHost.h"

extern char **environ;

static NSURL *in_contents(NSString *path)
{
    return [NSBundle.mainBundle.bundleURL URLByAppendingPathComponent:[@"Contents/" stringByAppendingString:path]];
}

bool ready_separate_wine_client(void)
{
    const char *owner = getenv("READY_SHARED_OWNER");
    return owner && *owner == '/';
}

NSURL *ready_gpu_backend(NSURL *frameworks)
{
    return [frameworks URLByAppendingPathComponent:
        ready_separate_wine_client() ? @"ReadyGPUClient.dylib" : @"ReadyGPU.dylib"];
}

static const char *running_owner(void)
{
    const char *path = getenv("READY_GPU_SERVICE");
    return path && *path == '/' ? path : NULL;
}

static NSString *profile_value(NSString *key)
{
    NSURL *engine = in_contents(@"Resources/Engine");
    NSString *text = [NSString stringWithContentsOfURL:[engine URLByAppendingPathComponent:@"linux-gpu-profile.conf"]
                                              encoding:NSUTF8StringEncoding error:NULL];
    NSString *prefix = [key stringByAppendingString:@"="];
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        if (![line hasPrefix:prefix]) continue;
        NSString *value = [line substringFromIndex:prefix.length];
        return [value hasPrefix:@"@/"] ? [engine URLByAppendingPathComponent:[value substringFromIndex:2]].path : value;
    }
    return nil;
}

bool ready_wants_gpu_owner(int argc, const char *argv[])
{
    const char *chosen = getenv("READY_SEPARATE_WINE"), *gpu = getenv("READY_WINE_GPU");
    if ((chosen ? strcmp(chosen, "1") != 0 : !running_owner()) || ready_separate_wine_client() || argc < 2) return false;
    if (!strcmp(argv[1], "--linux-title-host")) return argc == 3;
    const char *program = !strcmp(argv[1], "--wine") ? argc > 2 ? argv[2] : NULL :
        argv[1][0] != '-' && !getenv("WINELOADERNOEXEC") ? argv[1] : NULL;
    if (!program) return false;
    const char *name = program, *separator;
    if ((separator = strrchr(name, '\\'))) name = separator + 1;
    if ((separator = strrchr(name, '/'))) name = separator + 1;
    if (ready_wine_setup_program(name)) return false;
    /* Automatic choice without a card for it: nothing to separate. */
    return gpu && !strcmp(gpu, "1") ? true : (!gpu || !*gpu || !strcmp(gpu, "auto")) && getenv("READY_LINUX_GPU_PCI_ID");
}

NSDictionary<NSString *, NSString *> *ready_gpu_owner_environment(bool monitor)
{
    NSURL *helper = in_contents(@"Helpers/ReadyGPUOwner"), *backend = in_contents(@"Frameworks/ReadyGPUOwner.dylib");
    const char *vendor = getenv("READY_LINUX_GPU_VENDOR");
    /* AMD: amdgpu in the owner, RADV in every client (Engine/Backend/SharedLKL/AMDSession.inc). */
    const bool amd = vendor && (!strcasecmp(vendor, "amd") || !strcasecmp(vendor, "1002"));
    NSString *icd = profile_value(amd ? @"amd.icd" : @"nvidia.icd");
    if (!icd || access(helper.fileSystemRepresentation, X_OK) || access(backend.fileSystemRepresentation, R_OK) ||
        access(in_contents(@"Frameworks/ReadyGPUClient.dylib").fileSystemRepresentation, R_OK)) {
        fputs("READY_SEPARATE_WINE unavailable: the owner is not part of this app\n", stderr);
        return nil;
    }
    if (!getenv("READY_LINUX_GPU_PCI_ID") || (vendor && !amd && strcasecmp(vendor, "nvidia") && strcasecmp(vendor, "10de"))) {
        fputs("READY_SEPARATE_WINE unavailable: it needs one selected NVIDIA or AMD card\n", stderr);
        return nil;
    }
    NSMutableDictionary *values = amd ? [@{
        @"READY_LINUX_GPU_VENDOR": @"amd",
        @"READY_LINUX_GPU_PROFILE": in_contents(@"Resources/Engine/linux-gpu-profile.conf").path,
        @"READY_AMD_ICD": icd,
    } mutableCopy] : [@{
        @"READY_LINUX_GPU_VENDOR": @"nvidia",
        @"READY_LINUX_GPU_PROFILE": in_contents(@"Resources/Engine/linux-gpu-profile.conf").path,
        @"READY_NVIDIA_ICD": icd, @"READY_NVIDIA_UVM_MODULE": @"", /* empty: the engine's own. For the clients' CUDA */
        /* The driver's own page pools would hand one client's pages to another. */
        @"READY_NVIDIA_PARAMETERS": @"NVreg_EnableSystemMemoryPools=0",
    } mutableCopy];
    if (!amd) for (NSString *key in @[@"READY_NVIDIA_MODESET_MODULE", @"READY_NVIDIA_DRM_MODULE"])
        values[key] = monitor ? @"" : @"none"; /* empty: the engine's own module. The Mac needs no output. */
    values[@"READY_LIBRARY_SCANOUT"] = monitor ? @"1" : @"0";
    NSDictionary *unless_set = @{@"READY_LKL_EXPORT_MB": @"2048", @"READY_SHARED_QUIET": @"1"};
    for (NSString *key in unless_set) if (!getenv(key.UTF8String)) values[key] = unless_set[key];
    if (monitor) {
        values[@"READY_LIBRARY_OWNER"] = helper.path;
        values[@"READY_LIBRARY_OWNER_BACKEND"] = backend.path;
    }
    return values;
}

int ready_enter_gpu_service(const char *socket)
{
    NSDictionary<NSString *, NSString *> *values = ready_gpu_owner_environment(true);
    if (!values) return EX_UNAVAILABLE;
    for (NSString *key in values)
        if (values[key].length ? setenv(key.UTF8String, values[key].UTF8String, 1) : unsetenv(key.UTF8String)) return EX_OSERR;
    const char *args[] = {in_contents(@"Helpers/ReadyGPUOwner").fileSystemRepresentation, "--service", socket,
        in_contents(@"Frameworks/libvulkan.1.dylib").fileSystemRepresentation,
        in_contents(@"Frameworks/ReadyGPUOwner.dylib").fileSystemRepresentation, NULL};
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (!error) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETEXEC);
    if (!error) error = posix_spawn(NULL, args[0], NULL, &attributes, (char *const *)args, environ);
    fprintf(stderr, "READY_GPU_SERVICE failed=%s\n", strerror(error));
    return EX_OSERR;
}

static pid_t envoy;
static void pass_on(int number) { if (envoy > 0) (void)kill(envoy, number); }

static void *copy_report(void *file)
{
    char line[512];
    while (fgets(line, sizeof(line), file)) fputs(line, stderr);
    return NULL;
}

static const char wine_root_option[] = "--wine-title-root";

/* One of Wine's own programs (services, explorer, winedevice, rundll32...): it ends when the
 * title's last process has, and never decides how long the title lasts. */
static bool wine_own_program(const char *argument)
{
    static const char *const places[] = {"\\windows\\system32\\", "\\windows\\syswow64\\"};
    for (unsigned i = 0; i < 2; ++i)
        for (const char *at = argument; *at; ++at)
            if (!strncasecmp(at, places[i], strlen(places[i]))) return true;
    return false;
}

/* The processes of this title other than the first one: those that carry the family's door
 * (READY_SHARED_FAMILY, which every Wine process passes on) and are not Wine's own programs.
 * Read with sysctl, no process started. Returns how many, at most `most` in `found`. */
static uint64_t now_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1000000;
}

/* The Windows image of one of the title's arguments ("Z:\...\RocketLeague.exe" → "RocketLeague.exe"). */
static void image_name(const char *argument, char name[64])
{
    const size_t length = strlen(argument);
    if (length < 5 || strcasecmp(argument + length - 4, ".exe") || name[0]) return;
    const char *base = argument;
    for (const char *at = argument; *at; ++at) if (*at == '\\' || *at == '/') base = at + 1;
    if (strlen(base) < 64 && strspn(base, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._- ") == strlen(base))
        strlcpy(name, base, 64);
}

static int title_processes(const char *door, pid_t *found, char (*names)[64], int most)
{
    int argmax = 0, count = 0;
    size_t length = sizeof(argmax);
    int limits[] = {CTL_KERN, KERN_ARGMAX};
    if (sysctl(limits, 2, &argmax, &length, NULL, 0) || argmax <= 0) return -1;
    const int listed = proc_listpids(PROC_UID_ONLY, getuid(), NULL, 0); /* room for this many, in bytes or pids */
    const int room = (listed > 0 ? listed : 0) + 64;
    pid_t *pids = listed > 0 ? calloc((size_t)room, sizeof(pid_t)) : NULL;
    char *text = malloc((size_t)argmax);
    const int bytes = pids ? proc_listpids(PROC_UID_ONLY, getuid(), pids, room * (int)sizeof(pid_t)) : 0;
    const size_t prefix = strlen("READY_SHARED_FAMILY=");
    for (int i = 0; text && i < bytes / (int)sizeof(pid_t); ++i) {
        if (pids[i] <= 1 || pids[i] == getpid()) continue;
        int request[] = {CTL_KERN, KERN_PROCARGS2, pids[i]};
        size_t size = (size_t)argmax;
        if (sysctl(request, 3, text, &size, NULL, 0) || size <= sizeof(int)) continue; /* gone, or a zombie */
        int arguments;
        memcpy(&arguments, text, sizeof(arguments));
        const char *at = text + sizeof(int), *const end = text + size;
        const size_t path = strnlen(at, (size_t)(end - at)); /* the executable's path */
        const char *program = at;
        for (size_t c = 0; c < path; ++c) if (at[c] == '/') program = at + c + 1;
        /* wineserver inherits the door from the first Wine process: it is Wine's, not the title's,
         * and ends by itself once Wine's own programs have. */
        if (path < (size_t)(end - at) && !strcmp(program, "wineserver")) continue;
        at += path;
        while (at < end && !*at) ++at;
        bool own = false, ours = false;
        char name[64] = "";
        for (int n = 0; at < end && *at; ++n) {
            const size_t span = strnlen(at, (size_t)(end - at));
            if (at + span >= end) break;
            if (n < arguments) {
                own = own || wine_own_program(at);
                if (n) image_name(at, name);
            } else if (span > prefix && !strncmp(at, "READY_SHARED_FAMILY=", prefix) && !strcmp(at + prefix, door)) ours = true;
            at += span + 1;
        }
        if (ours && !own && count < most) {
            strlcpy(names[count], name, sizeof(names[count]));
            found[count++] = pids[i];
        }
    }
    free(text);
    free(pids);
    return text ? count : -1;
}

/* A Wine program of this title, as the owner starts one: in 4 KiB mode, with the signals that this
 * process only watches back at their default action and none blocked (both survive exec). With
 * `group`, in a process group of its own, inherited by every Wine process it starts: the session
 * host stops a session with SIGTERM to its whole group, which would end the game's processes at
 * once (a Wine process has no handler for it) instead of letting this process close them. This
 * process stays in that group, so the session still lasts until the title has ended. */
static int start_wine(const char *executable, const char *const *args, pid_t *pid, const sigset_t *watched, bool group)
{
    posix_spawnattr_t attributes;
    sigset_t none;
    sigemptyset(&none);
    int error = posix_spawnattr_init(&attributes);
    if (!error) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK |
                                                              (group ? POSIX_SPAWN_SETPGROUP : 0));
    if (!error && group) error = posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = posix_spawnattr_setsigdefault(&attributes, watched);
    if (!error) error = posix_spawnattr_setsigmask(&attributes, &none);
    if (!error) error = ready_4k_program(&attributes);
    /* The family's right is a task exception port: the spawn inherits it, as Wine's own children do. */
    if (!error) error = posix_spawn(pid, executable, NULL, &attributes, (char *const *)args, environ);
    posix_spawnattr_destroy(&attributes);
    return error;
}

/* Wine's taskkill for every image of the title: without /f it posts WM_CLOSE to their windows,
 * with /f it terminates them through Wine's exit path. Not waited for here. */
static void close_title(const char *executable, const sigset_t *watched, pid_t first, char (*names)[64], int count, bool force)
{
    const char *args[4 + 2 * 33] = {executable, "taskkill"};
    int n = 2, images = 0;
    if (force) args[n++] = "/f";
    char first_name[64] = "";
    if (first > 0) {
        int request[] = {CTL_KERN, KERN_PROCARGS2, first};
        static char text[1 << 16];
        size_t size = sizeof(text);
        if (!sysctl(request, 3, text, &size, NULL, 0) && size > sizeof(int)) {
            int arguments;
            memcpy(&arguments, text, sizeof(arguments));
            const char *at = text + sizeof(int), *const end = text + size;
            at += strnlen(at, (size_t)(end - at));
            while (at < end && !*at) ++at;
            for (int a = 0; a < arguments && at < end; ++a) {
                const size_t span = strnlen(at, (size_t)(end - at));
                if (a && at + span < end) image_name(at, first_name);
                at += span + 1;
            }
        }
    }
    for (int i = -1; i < count && images < 32; ++i) {
        const char *name = i < 0 ? first_name : names[i];
        bool seen = !*name;
        for (int j = 3 + force; !seen && j < n; j += 2) seen = !strcasecmp(args[j], name);
        if (seen) continue;
        args[n++] = "/im";
        args[n++] = name;
        ++images;
    }
    pid_t helper;
    if (images) (void)start_wine(executable, args, &helper, watched, false);
}

/* The first process of a Darwin Wine title. Wine's processes are programs of their own, so the
 * one Ready started can end while another it started goes on: a launcher that starts the game
 * and exits (Rocket League: Launcher.exe → RocketLeague_EAC.exe → RocketLeague.exe). The family
 * ends with its first program, and with it the door to the card, so this process is that
 * program: it starts the Wine process as the owner would have, and stays until the title's
 * last process has ended. Stop signals go to whatever of the title is still running. */
int ready_wine_title_root(int argc, const char *argv[])
{
    char executable[PROC_PIDPATHINFO_MAXSIZE];
    const char *door = getenv("READY_SHARED_FAMILY");
    if (argc < 3 || !door || *door != '/' || proc_pidpath(getpid(), executable, sizeof(executable)) <= 0) return EX_USAGE;
    const char **args = calloc((size_t)argc, sizeof(*args));
    if (!args) return EX_OSERR;
    args[0] = executable;
    for (int i = 2; i < argc; ++i) args[i - 1] = argv[i];
    const int queue = kqueue();
    struct kevent changes[4];
    const int stops[] = {SIGTERM, SIGINT, SIGHUP};
    sigset_t ours;
    sigemptyset(&ours);
    for (unsigned i = 0; i < 3; ++i) {
        signal(stops[i], SIG_IGN); /* kqueue still sees them */
        sigaddset(&ours, stops[i]);
        EV_SET(&changes[i], stops[i], EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    }
    pid_t first = 0;
    int error = queue < 0 || kevent(queue, changes, 3, NULL, 0, NULL) ? errno : start_wine(executable, args, &first, &ours, true);
    free(args);
    if (error) {
        fprintf(stderr, "READY_WINE_TITLE first failed=%s\n", strerror(error));
        return EX_OSERR;
    }
    EV_SET(&changes[0], first, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    (void)kevent(queue, changes, 1, NULL, 0, NULL); /* ESRCH: already gone, and waitpid() below sees it */
    /* The title lasts as long as its last process. A process that starts meanwhile is seen at
     * the next look, at most a second later; each exit is a reason to look again at once.
     * Stopping goes the way Windows closes a program, within the owner's 8 s (RK_GRACE_MS):
     * WM_CLOSE to its windows, so the game ends by itself and destroys its own devices; after
     * 4 s TerminateProcess, through Wine's own exit path; after 7 s SIGKILL. */
    enum { MOST = 256, FORCE_MS = 4000, KILL_MS = 7000 };
    pid_t found[MOST];
    char names[MOST][64];
    int status = 0, code = -1, rounds = 0, step = 0, count = 0;
    bool first_alive = true;
    uint64_t stop_at = 0;
    for (;;) {
        pid_t done;
        while ((done = waitpid(-1, &status, WNOHANG)) > 0) /* the first, and the closing helpers */
            if (done == first) {
                first_alive = false;
                code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            }
        count = title_processes(door, found, names, MOST);
        if (!first_alive && count <= 0) break;
        if (!first_alive && !rounds++) fprintf(stderr, "READY_WINE_TITLE first=%d status=%d waits=%d\n", first, code, count);
        for (int i = 0; i < count; ++i) {
            EV_SET(&changes[0], found[i], EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
            (void)kevent(queue, changes, 1, NULL, 0, NULL);
        }
        const uint64_t now = now_ms();
        if (stop_at && step < 3 && now >= stop_at + (step == 1 ? FORCE_MS : step == 2 ? KILL_MS : 0)) {
            if (step < 2) close_title(executable, &ours, first_alive ? first : 0, names, count, step == 1);
            else {
                if (first_alive) (void)kill(first, SIGKILL);
                for (int i = 0; i < count; ++i) (void)kill(found[i], SIGKILL);
            }
            fprintf(stderr, "READY_WINE_TITLE stop=%s after_ms=%llu processes=%d first=%d", step == 0 ? "close" : step == 1 ? "terminate" : "kill",
                    (unsigned long long)(now - stop_at), count + first_alive, first_alive);
            for (int i = 0; i < count && i < 8; ++i) fprintf(stderr, " %d:%s", found[i], *names[i] ? names[i] : "?");
            fputc('\n', stderr);
            ++step;
        }
        const uint64_t next = !stop_at || step >= 3 ? 1000 : stop_at + (step == 1 ? FORCE_MS : KILL_MS) - now;
        const struct timespec wait = {(time_t)(next / 1000), (long)(next % 1000) * 1000000};
        struct kevent event;
        if (kevent(queue, NULL, 0, &event, 1, first_alive && !stop_at ? NULL : &wait) == 1 &&
            event.filter == EVFILT_SIGNAL && !stop_at)
            stop_at = now_ms();
    }
    if (rounds || stop_at) fprintf(stderr, "READY_WINE_TITLE ended first=%d status=%d rounds=%d\n", first, code, rounds);
    close(queue);
    return code;
}

/* A Linux title without a running service gets one of its own, for as long as it lasts: its
 * processes come and go, which only a service can follow. This process stays between them
 * and Ready, and ends when the card is free again. */
static int run_with_own_service(int argc, const char *argv[])
{
    const char *monitor = getenv("READY_TITLE_MONITOR");
    NSDictionary<NSString *, NSString *> *values = ready_gpu_owner_environment(monitor && *monitor == '1');
    if (!values) return EX_UNAVAILABLE;
    for (NSString *key in values)
        if (values[key].length ? setenv(key.UTF8String, values[key].UTF8String, 1) : unsetenv(key.UTF8String)) return EX_OSERR;
    unsetenv("READY_IN_PROCESS_WINDOWS_REEXEC_PID");
    char folder[] = "/private/tmp/ready-gpu.XXXXXX", address[sizeof(folder) + 16], line[512] = "";
    int life[2], report[2];
    if (!mkdtemp(folder) || pipe(life) || pipe(report)) return EX_OSERR;
    snprintf(address, sizeof(address), "%s/gpu.sock", folder);
    const char *helper = in_contents(@"Helpers/ReadyGPUOwner").fileSystemRepresentation;
    const char *service[] = {helper, "--service", address, in_contents(@"Frameworks/libvulkan.1.dylib").fileSystemRepresentation,
                             in_contents(@"Frameworks/ReadyGPUOwner.dylib").fileSystemRepresentation, NULL};
    const char **title = calloc((size_t)argc + 6, sizeof(*title));
    const bool wine = strcmp(argv[1], "--linux-title-host") != 0; /* Darwin Wine: its first process is a root */
    posix_spawnattr_t alone;
    posix_spawn_file_actions_t ends;
    pid_t owner = 0;
    int status = -1, code = EX_UNAVAILABLE;
    if (!title || posix_spawnattr_init(&alone) || posix_spawnattr_setflags(&alone, POSIX_SPAWN_CLOEXEC_DEFAULT) ||
        posix_spawn_file_actions_init(&ends) || posix_spawn_file_actions_adddup2(&ends, life[0], STDIN_FILENO) ||
        posix_spawn_file_actions_adddup2(&ends, report[1], STDOUT_FILENO) ||
        posix_spawn_file_actions_addinherit_np(&ends, STDERR_FILENO) ||
        posix_spawn(&owner, helper, &ends, &alone, (char *const *)service, environ)) return EX_OSERR;
    close(life[0]);
    close(report[1]);
    (void)fcntl(life[1], F_SETFD, FD_CLOEXEC);
    (void)fcntl(report[0], F_SETFD, FD_CLOEXEC);
    FILE *said = fdopen(report[0], "r");
    while (said && fgets(line, sizeof(line), said) && strcmp(line, "RK_SERVICE ready\n")) fputs(line, stderr);
    if (!strcmp(line, "RK_SERVICE ready\n")) {
        pthread_t reader;
        const bool reads = !pthread_create(&reader, NULL, copy_report, said);
        title[0] = helper;
        title[1] = "--join";
        title[2] = address;
        title[3] = "family";
        title[4] = NSBundle.mainBundle.executableURL.fileSystemRepresentation;
        if (wine) title[5] = wine_root_option;
        for (int i = 1; i < argc; ++i) title[4 + wine + i] = argv[i];
        signal(SIGTERM, pass_on);
        signal(SIGINT, pass_on);
        code = posix_spawn(&envoy, helper, NULL, NULL, (char *const *)title, environ) ? EX_OSERR : 0;
        while (!code && waitpid(envoy, &status, 0) < 0 && errno == EINTR) {}
        if (!code) code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        envoy = 0;
        close(life[1]); /* the end of its input ends the service */
        if (reads) pthread_join(reader, NULL);
    } else close(life[1]);
    while (waitpid(owner, &status, 0) < 0 && errno == EINTR) {}
    fprintf(stderr, "READY_SEPARATE_WINE service-status=%d\n", status);
    unlink(address);
    rmdir(folder);
    free(title);
    return code;
}

/* The default: each process of a Linux title opens the driver for itself, as on Linux. A
 * process that calls execve starts again as a program (family_again): in a copy made by
 * fork() macOS keeps neither x18, which NVIDIA's code uses, nor Metal's compiler.
 * READY_LINUX_PER_PROCESS=0 goes back to one drawing process per title. */
static bool per_process(void)
{
    const char *value = getenv("READY_LINUX_PER_PROCESS");
    return !value || *value != '0';
}

/* Replaces this process with the owner, or with its envoy to a running one. The same
 * command starts again as the owner's client. The caller keeps the pid it waits for
 * and gets the client's exit status. Returns only on failure. */
int ready_enter_gpu_owner(int argc, const char *argv[])
{
    const bool family = per_process(); /* a title of either Wine: ready_wants_gpu_owner() let only those through */
    if (!running_owner() && family) return run_with_own_service(argc, argv);
    NSURL *helper = in_contents(@"Helpers/ReadyGPUOwner"), *loader = in_contents(@"Frameworks/libvulkan.1.dylib"),
          *backend = in_contents(@"Frameworks/ReadyGPUOwner.dylib");
    NSDictionary<NSString *, NSString *> *values = ready_gpu_owner_environment(false);
    if (!values) return EX_UNAVAILABLE;
    for (NSString *key in values) if (setenv(key.UTF8String, values[key].UTF8String, 1)) return EX_OSERR;
    unsetenv("READY_IN_PROCESS_WINDOWS_REEXEC_PID"); /* of the process that started this one */
    const char **args = calloc((size_t)argc + 6, sizeof(*args));
    if (!args) return EX_OSERR;
    args[0] = helper.fileSystemRepresentation;
    const char *service = running_owner();
    args[1] = service ? "--join" : "--program";
    args[2] = service ? service : loader.fileSystemRepresentation;
    args[3] = service ? family ? "family" : "game" : backend.fileSystemRepresentation;
    args[4] = NSBundle.mainBundle.executableURL.fileSystemRepresentation;
    /* A Darwin Wine family lasts as long as all of its title, as in run_with_own_service(). */
    const bool root = service && family && strcmp(argv[1], "--linux-title-host") != 0;
    if (root) args[5] = wine_root_option;
    for (int i = 1; i < argc; ++i) args[4 + root + i] = argv[i];
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (!error) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETEXEC);
    if (!error) error = posix_spawn(NULL, args[0], NULL, &attributes, (char *const *)args, environ);
    fprintf(stderr, "READY_SEPARATE_WINE owner failed=%s\n", strerror(error));
    return EX_OSERR;
}

@interface CAContext : NSObject
+ (instancetype)contextWithCGSConnection:(uint32_t)connection options:(NSDictionary *)options;
@property (readonly) uint32_t contextId;
@property (strong) CALayer *layer;
@end
extern uint32_t CGSMainConnectionID(void);

/* The frames go to a layer of this process. Ready shows it by its context id,
 * the way macOS shows one process's layers in another's window. */
static CAContext *remote_layer(CGSize view, CGSize picture)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    CAContext *context = [NSClassFromString(@"CAContext") contextWithCGSConnection:CGSMainConnectionID() options:@{}];
    if (!device || !context.contextId) return nil;
    const CGRect bounds = CGRectMake(0, 0, view.width, view.height);
    CALayer *root = [CALayer layer];
    root.bounds = bounds;
    root.anchorPoint = CGPointZero;
    root.geometryFlipped = NO;
    CAMetalLayer *frames = [CAMetalLayer layer];
    frames.device = device;
    frames.pixelFormat = MTLPixelFormatBGRA8Unorm;
    frames.framebufferOnly = NO;
    frames.displaySyncEnabled = YES;
    frames.allowsNextDrawableTimeout = YES;
    frames.maximumDrawableCount = 3;
    frames.opaque = YES;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    frames.colorspace = space;
    CGColorSpaceRelease(space);
    frames.frame = bounds;
    frames.drawableSize = picture;
    [root addSublayer:frames];
    context.layer = root;
    [CATransaction flush];
    return context;
}

/* Everything here belongs to the main thread, except `line` and `send`. */
@interface ReadyLinuxTitleHost : NSObject
@end

@implementation ReadyLinuxTitleHost {
@public
    int _socket;
    NSDictionary *_plan;
    NSData *_request, *_steam;
    int _pipes[2]; /* the Steam session: health, lifetime */
    NSString *_generation;
    void *_control;
    ReadyResidentDisplaySend _send;
    CAContext *_context;
    CALayer *_root;
    CAMetalLayer *_frames;
    dispatch_source_t _input;
    dispatch_queue_t _output;
    NSMutableData *_pending;
    bool _monitor, _mode, _ready, _allowed, _started, _stopping, _ended;
}

- (void)tell:(NSString *)line
{
    NSData *bytes = [[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    dispatch_async(_output, ^{
        const char *next = bytes.bytes;
        for (size_t left = bytes.length; left;) {
            const ssize_t n = write(self->_socket, next, left);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return; /* Ready is gone. Its end of the socket says so too. */
            next += n;
            left -= (size_t)n;
        }
    });
}

- (void *)entry:(const char *)name
{
    void *module = dlopen(in_contents(@"Frameworks/libReadyResidentDisplay.dylib").fileSystemRepresentation,
                          RTLD_NOLOAD | RTLD_LAZY | RTLD_FIRST);
    if (!module) return NULL;
    void *symbol = dlsym(module, name);
    dlclose(module);
    return symbol;
}

- (void)end
{
    if (_ended) return;
    _ended = true;
    if (_control) _send(_control, "quit");
}

- (void)fail:(NSString *)reason
{
    fprintf(stderr, "READY_TITLE_HOST failed=%s\n", reason.UTF8String);
    [self tell:[@"failed " stringByAppendingString:reason]];
    [self end];
}

- (void)stop
{
    if (_stopping) return;
    _stopping = true;
    void (*stop)(void *, const char *) = [self entry:"ready_resident_linux_stop_v1"];
    if (_started && _control && stop) stop(_control, _generation.UTF8String);
    else [self end];
}

- (int)bindLayer:(void *)layer rate:(uint32_t)rate chroma:(uint32_t)chroma
{
    int (*bind)(void *, const char *, void *, uint32_t, uint32_t) = [self entry:"ready_resident_linux_stream_v1"];
    return bind && _control ? bind(_control, _generation.UTF8String, layer, rate, chroma) : ENOTSUP;
}

- (bool)openLayer
{
    _context = remote_layer(CGSizeMake([_plan[@"viewWidth"] doubleValue], [_plan[@"viewHeight"] doubleValue]),
                            CGSizeMake([_plan[@"width"] doubleValue], [_plan[@"height"] doubleValue]));
    if (!_context) return false;
    _root = _context.layer;
    _frames = (CAMetalLayer *)_root.sublayers.firstObject;
    [self tell:[NSString stringWithFormat:@"context %u", _context.contextId]];
    return true;
}

- (void)startIfReady
{
    if (_started || _stopping || _ended || !_mode || !_ready || !_allowed || !_control) return;
    int (*start)(void *, const char *, const void *, size_t) = [self entry:"ready_resident_linux_start_v1"];
    int (*steam)(void *, const char *, const void *, size_t, const void *, size_t, int, int) =
        [self entry:"ready_resident_linux_steam_start_v1"];
    if (!start || (_steam && !steam)) { [self fail:@"module"]; return; }
    int status = 0;
    if (!_monitor) {
        if (![self openLayer]) { [self fail:@"layer"]; return; }
        status = [self bindLayer:(__bridge void *)_frames rate:[_plan[@"rate"] unsignedIntValue]
                          chroma:[_plan[@"chroma"] unsignedIntValue]];
    }
    if (status) { [self fail:[NSString stringWithFormat:@"stream %d", status]]; return; }
    status = _steam ? steam(_control, _generation.UTF8String, _request.bytes, _request.length, _steam.bytes, _steam.length,
                            _pipes[0], _pipes[1])
                    : start(_control, _generation.UTF8String, _request.bytes, _request.length);
    _request = _steam = nil;
    if (status) { [self fail:[NSString stringWithFormat:@"start %d", status]]; return; }
    _started = true;
    [self tell:[NSString stringWithFormat:@"started %d", getpid()]];
}

/* Events of the resident runtime, any thread. */
- (void)line:(NSString *)line
{
    NSString *event = [line hasPrefix:@"READY_DISPLAY_LIBRARY "] ? [line substringFromIndex:22] : line;
    if ([event isEqualToString:_monitor ? @"visible" : @"mac-ready"]) _ready = true;
    else if ([event hasPrefix:@"linux-mode "]) {
        _mode = true;
        if (_monitor && !_started) [self tell:event]; /* Ready sizes its input window, then says go */
    }
    else if ([event hasPrefix:@"linux-first-frame "]) [self tell:event];
    else if ([event isEqualToString:@"unavailable"]) { [self fail:@"gpu"]; return; }
    else if ([event hasPrefix:@"linux-exit "]) {
        _started = false;
        [self tell:event];
        [self end];
        return;
    }
    [self startIfReady];
}

- (void)command:(NSString *)line
{
    NSArray<NSString *> *part = [line componentsSeparatedByString:@" "];
    if ([part[0] isEqualToString:@"stop"]) [self stop];
    else if ([part[0] isEqualToString:@"go"]) { _allowed = true; [self startIfReady]; }
    else if ([part[0] isEqualToString:@"stream"] && part.count == 3)
        (void)[self bindLayer:NULL rate:(uint32_t)part[1].integerValue chroma:(uint32_t)part[2].integerValue];
    else if ([part[0] isEqualToString:@"size"] && part.count == 3 && _root) {
        const CGRect bounds = CGRectMake(0, 0, part[1].doubleValue, part[2].doubleValue);
        if (bounds.size.width < 1 || bounds.size.height < 1) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        _root.bounds = bounds;
        _frames.frame = bounds;
        [CATransaction commit];
    } else if ([part[0] isEqualToString:@"counters"] && part.count == 4) {
        int (*bind)(void *, const char *, const char *, const char *, int) = [self entry:"ready_resident_linux_stats_v1"];
        NSString *(^path)(NSString *) = ^(NSString *coded) {
            NSData *bytes = [[NSData alloc] initWithBase64EncodedString:coded options:0];
            return bytes ? [[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding] : nil;
        };
        NSString *file = path(part[1]), *layers = path(part[2]);
        const int status = bind && _control && file && layers
            ? bind(_control, _generation.UTF8String, file.fileSystemRepresentation, layers.fileSystemRepresentation,
                   part[3].intValue) : EINVAL;
        fprintf(stderr, "READY_TITLE_HOST counters=%d\n", status);
    }
}

- (void)listen
{
    _pending = [NSMutableData data];
    _input = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)_socket, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(_input, ^{
        char bytes[4096];
        const ssize_t n = read(self->_socket, bytes, sizeof(bytes));
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
        if (n <= 0) { /* Ready closed the session, or ended without saying so. */
            dispatch_source_cancel(self->_input);
            [self stop];
            return;
        }
        [self->_pending appendBytes:bytes length:(NSUInteger)n];
        for (;;) {
            const char *start = self->_pending.bytes, *stop = memchr(start, '\n', self->_pending.length);
            if (!stop) break;
            NSString *line = [[NSString alloc] initWithBytes:start length:(NSUInteger)(stop - start) encoding:NSUTF8StringEncoding];
            [self->_pending replaceBytesInRange:NSMakeRange(0, (NSUInteger)(stop - start) + 1) withBytes:NULL length:0];
            if (line.length) [self command:line];
        }
        if (self->_pending.length > 1 << 16) { dispatch_source_cancel(self->_input); [self stop]; }
    });
    dispatch_activate(_input);
}
@end

static bool read_all(int fd, void *bytes, size_t count)
{
    for (char *next = bytes; count;) {
        const ssize_t n = read(fd, next, count);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        next += n;
        count -= (size_t)n;
    }
    return true;
}

/* One JSON object with its length before it: the settings, the title's request
 * and the size of the window. It can hold a store's one-time token, so it
 * travels on the private socket and never in the arguments or the environment. */
static bool receive_length(int fd, int pipes[2], uint32_t *length)
{
    *length = 0;
    struct iovec word = {length, sizeof(*length)};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(2 * sizeof(int))]; } rights = {0};
    struct msghdr message = {.msg_iov = &word, .msg_iovlen = 1, .msg_control = rights.bytes, .msg_controllen = sizeof(rights)};
    pipes[0] = pipes[1] = -1;
    if (recvmsg(fd, &message, MSG_WAITALL) != sizeof(*length) || message.msg_flags & MSG_CTRUNC) return false;
    const struct cmsghdr *item = CMSG_FIRSTHDR(&message);
    if (item) {
        if (item->cmsg_level != SOL_SOCKET || item->cmsg_type != SCM_RIGHTS || item->cmsg_len != CMSG_LEN(2 * sizeof(int))) return false;
        memcpy(pipes, CMSG_DATA(item), 2 * sizeof(int));
        (void)fcntl(pipes[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pipes[1], F_SETFD, FD_CLOEXEC);
    }
    return *length && *length <= 4 * 1024 * 1024;
}

static int connect_ready(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (strlcpy(address.sun_path, path, sizeof(address.sun_path)) >= sizeof(address.sun_path)) return -1;
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    uid_t user = (uid_t)-1;
    gid_t group;
    if (fd < 0 || connect(fd, (struct sockaddr *)&address, sizeof(address)) || getpeereid(fd, &user, &group) || user != geteuid()) {
        if (fd >= 0) close(fd);
        return -1;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)fcntl(fd, F_SETNOSIGPIPE, 1);
    return fd;
}

static NSDictionary *receive_plan(int fd, int pipes[2])
{
    uint32_t length;
    if (!receive_length(fd, pipes, &length)) return nil;
    NSMutableData *bytes = [NSMutableData dataWithLength:length];
    if (!read_all(fd, bytes.mutableBytes, length)) return nil;
    id plan = [NSJSONSerialization JSONObjectWithData:bytes options:0 error:NULL];
    memset_s(bytes.mutableBytes, length, 0, length);
    return [plan isKindOfClass:NSDictionary.class] ? plan : nil;
}

static void connected(void *owner, void *control, ReadyResidentDisplaySend send)
{
    ReadyLinuxTitleHost *host = (__bridge ReadyLinuxTitleHost *)owner;
    host->_control = control;
    host->_send = send;
    if (control && (host->_ended || host->_stopping)) send(control, "quit");
}

static void received(void *owner, const char *line)
{
    ReadyLinuxTitleHost *host = (__bridge ReadyLinuxTitleHost *)owner;
    NSString *text = @(line);
    dispatch_async(dispatch_get_main_queue(), ^{ [host line:text]; });
}

/* ---- The host of a title whose processes draw by themselves ---- */

/* The host itself is plain C. Cocoa, even its property lists and its log, leaves marks in
 * a process that its copies cannot clean up, so what needs it runs in a copy too. */
typedef struct {
    int ready, lines[2]; /* Ready's socket; what the drawing processes say */
    ReadyLinuxFamilyState *state;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    bool allowed;
} FamilyControl;

static void family_say(FamilyControl *c, const char *line, size_t length)
{
    char text[512];
    if (length > sizeof(text) - 1) return;
    memcpy(text, line, length);
    text[length++] = '\n';
    pthread_mutex_lock(&c->lock);
    for (const char *next = text; length;) {
        const ssize_t n = write(c->ready, next, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break; /* Ready is gone. Its end of the socket says so too. */
        next += n;
        length -= (size_t)n;
    }
    pthread_mutex_unlock(&c->lock);
}

static bool family_path(const char *coded, char target[1024])
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t length = 0;
    uint32_t held = 0;
    for (unsigned bits = 0; *coded && *coded != '='; ++coded) {
        const char *digit = strchr(digits, *coded);
        if (!digit || length >= 1023) return false;
        held = held << 6 | (uint32_t)(digit - digits);
        if ((bits += 6) < 8) continue;
        bits -= 8;
        if (!(target[length++] = (char)(held >> bits))) return false;
    }
    target[length] = 0;
    return length != 0;
}

static void family_stop(FamilyControl *c)
{
    __atomic_store_n(&c->state->stop, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&c->lock);
    pthread_cond_broadcast(&c->changed);
    pthread_mutex_unlock(&c->lock);
}

static void family_command(FamilyControl *c, const char *line)
{
    ReadyLinuxFamilyState *s = c->state, next = *s;
    char first[1400], second[1400];
    if (!strcmp(line, "stop")) { family_stop(c); return; }
    if (!strcmp(line, "go")) {
        pthread_mutex_lock(&c->lock);
        c->allowed = true;
        pthread_cond_broadcast(&c->changed);
        pthread_mutex_unlock(&c->lock);
        return;
    }
    if (sscanf(line, "size %lf %lf", &next.width, &next.height) == 2) {
        if (next.width < 1 || next.height < 1) return;
    } else if (sscanf(line, "counters %1399s %1399s %u", first, second, &next.sensors) == 3) {
        if (!family_path(first, next.counters) || !family_path(second, next.layers)) return;
        next.counted = 1;
    } else if (sscanf(line, "stream %u %u", &next.rate, &next.chroma) != 2) return;
    __atomic_add_fetch(&s->change, 1, __ATOMIC_SEQ_CST);
    const size_t from = offsetof(ReadyLinuxFamilyState, rate);
    memcpy((char *)s + from, (char *)&next + from, sizeof(next) - from);
    __atomic_add_fetch(&s->change, 1, __ATOMIC_SEQ_CST);
}

static void *family_listen(void *context)
{
    FamilyControl *c = context;
    char pending[1 << 13], line[512];
    size_t held = 0;
    struct pollfd wait[] = {{c->ready, POLLIN, 0}, {c->lines[0], POLLIN, 0}};
    pthread_setname_np("Ready Linux title");
    for (;;) {
        if (poll(wait, 2, -1) < 0) { if (errno == EINTR) continue; return NULL; }
        if (wait[1].revents) {
            const ssize_t n = recv(c->lines[0], line, sizeof(line), 0);
            if (n > 0) family_say(c, line, (size_t)n);
        }
        if (!wait[0].revents) continue;
        const ssize_t n = read(c->ready, pending + held, sizeof(pending) - held);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) { /* Ready closed the session, or ended without saying so. */
            family_stop(c);
            wait[0].fd = -1;
            continue;
        }
        held += (size_t)n;
        for (char *stop; (stop = memchr(pending, '\n', held));) {
            *stop++ = 0;
            family_command(c, pending);
            held -= (size_t)(stop - pending);
            memmove(pending, stop, held);
        }
        if (held == sizeof(pending)) { family_stop(c); wait[0].fd = -1; }
    }
}

static void *family_layer(void *owner, double width, double height, uint32_t *context)
{
    const CGSize *picture = owner;
    CAContext *remote = remote_layer(CGSizeMake(width, height), *picture);
    /* Without a Cocoa loop nothing else asks macOS not to slow this process down. */
    (void)(__bridge_retained void *)[NSProcessInfo.processInfo
        beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical reason:@"Playing a Wine Linux title"];
    if (!remote) return NULL;
    *context = remote.contextId;
    (void)(__bridge_retained void *)remote;
    return (__bridge void *)remote.layer.sublayers.firstObject;
}

static void family_resize(void *layer, double width, double height)
{
    CAMetalLayer *frames = (__bridge CAMetalLayer *)layer;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    frames.superlayer.bounds = CGRectMake(0, 0, width, height);
    frames.frame = CGRectMake(0, 0, width, height);
    [CATransaction commit];
    [CATransaction flush];
}

/* The title draws on the Mac's own GPU. Ready says so to the first process, and the others inherit it: as for
 * a title in the Darwin Wine (ReadyWineLauncher.m). No owner of a card is between them and Ready. */
bool ready_linux_title_apple(void)
{
    const char *value = getenv("READY_APPLE_VULKAN");
    return value && !strcmp(value, "1");
}

/* Not a static initializer anywhere: loaded in the copies only, when they need it. */
static const ReadyLinuxFamily *title_family;
static void *display_symbol(const char *name)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/Frameworks/libReadyResidentDisplay.dylib", title_family->contents);
    void *module = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    if (!module) fprintf(stderr, "READY_TITLE_HOST display=%s\n", dlerror());
    return module ? dlsym(module, name) : NULL;
}

/* CUDA in the same process as its Vulkan: the libcuda beside the ICD of the backend this
 * process opens (ReadyLinuxCudaHost.c), pages shown to the guest by the engine's alias. */
static void *cuda_backend(const char *name)
{
    static void *module;
    const char *path = getenv("READY_DISPLAY_LIBRARY_BACKEND");
    if (!module && path && path[0] == '/') module = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
    return module ? dlsym(module, name) : NULL;
}
static int cuda_open(void)
{
    int (*open)(void) = (int (*)(void))cuda_backend("ready_linux_cuda_open_v1");
    return open ? open() : -1;
}
static void *cuda_symbol(const char *name)
{
    void *(*find)(const char *) = (void *(*)(const char *))cuda_backend("ready_linux_cuda_symbol_v1");
    return find ? find(name) : NULL;
}
static int cuda_alias(uint64_t guest, uint64_t bytes, void *native, int attach)
{
    static int (*alias)(uint64_t, uint64_t, void *, int);
    if (!alias) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/Frameworks/libReadyLinuxResident.dylib", title_family->contents);
        void *module = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST | RTLD_NOLOAD);
        alias = module ? (int (*)(uint64_t, uint64_t, void *, int))dlsym(module, "ready_linux_alias_v1") : NULL;
    }
    return alias && alias(guest, bytes, native, attach);
}
static const struct ReadyLinuxCudaHost cuda_host = {cuda_open, cuda_symbol, cuda_alias};

/* In whichever process of the title calls Vulkan or CUDA. These are copied with it, so a
 * process that came out of one with a driver finds another's number here: the copy gets
 * neither, the driver does not run in a fork() copy (Docs/SHARED_LKL.md). */
static int32_t family_vulkan(void *context, struct ReadyLinuxMessage *message, const struct ReadyLinuxMemory *memory)
{
    static pid_t holder, told;
    static bool failed, display;
    static int32_t (*_Atomic call)(const ReadyLinuxFamily *, struct ReadyLinuxMessage *, const struct ReadyLinuxMemory *);
    enum { INCOMPATIBLE_DRIVER = -9 };
    const bool cuda = message->operation == READY_LINUX_CUDA;
    const pid_t self = getpid();
    pid_t seen = 0;
    if (!__atomic_compare_exchange_n(&holder, &seen, self, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) && seen != self) {
        if (__atomic_exchange_n(&told, self, __ATOMIC_SEQ_CST) != self)
            fprintf(stderr, "READY_LINUX_RENDERER pid=%d refused=copy-of-renderer holder=%d\n", self, seen);
        return cuda ? READY_CUDA_NO_DRIVER : INCOMPATIBLE_DRIVER;
    }
    if (cuda) return title_family->apple ? READY_CUDA_NO_DRIVER : ready_linux_cuda_dispatch_v1(&cuda_host, message, memory);
    if (!__atomic_exchange_n(&display, true, __ATOMIC_SEQ_CST)) {
        call = display_symbol("ready_linux_family_vulkan_v1");
        if (!call) __atomic_store_n(&failed, true, __ATOMIC_SEQ_CST);
    }
    while (!call) {
        if (__atomic_load_n(&failed, __ATOMIC_SEQ_CST)) return INCOMPATIBLE_DRIVER;
        usleep(500);
    }
    return call(title_family, message, memory);
}

static int32_t family_device(void *context, struct ReadyLinuxMessage *message) { return -8; /* no such feature */ }
static int family_cancelled(void *state)
{
    return (int)__atomic_load_n(&((ReadyLinuxFamilyState *)state)->stop, __ATOMIC_RELAXED);
}

/* Between the host and its copies, and the programs that some of them become. The text
 * after it holds what the plan says, its last part the places of the latest orders. */
typedef struct {
    ReadyLinuxFamilyState state;
    int32_t read, result; /* the plan is in order; the title's status */
    char generation[40];
    uint32_t monitor, request, requestBytes, steam, steamBytes, settings, settingsBytes; /* offsets in the text */
    double width, height;
    pid_t owner;            /* the first process of Linux */
    int page, events, pipes[2]; /* descriptors, the same in every process */
    uint32_t orders;        /* how many so far */
    char text[];
} FamilyPage;
enum { FAMILY_PLAN = 4 << 20, FAMILY_PAGE = 4 * FAMILY_PLAN, FAMILY_PLACES = 16 << 10, FAMILY_ORDERS = 16 };
typedef struct {
    ReadyLinuxOrder order; /* without arguments and environment: those go from image to image */
    char text[FAMILY_PLACES - sizeof(ReadyLinuxOrder)];
} FamilyPlaces;
static FamilyPage *title_page;
static FamilyPlaces *family_places(uint32_t number)
{
    return (FamilyPlaces *)((char *)title_page + FAMILY_PAGE) - FAMILY_ORDERS + number % FAMILY_ORDERS;
}

static const char again_option[] = "--linux-title-again", mode_option[] = "--linux-title-mode", page_variable[] = "READY_LINUX_TITLE_PAGE";

/* A descendant of the first process is a copy made by fork(), and macOS does not give such a
 * copy all that a program has: NVIDIA's code loses x18, Metal its compiler. When the guest
 * calls execve Linux starts a program, so this does too. The pid stays, and with it the
 * right to the card that the family was given. */
static int start_program(const char *option, pid_t *pid)
{
    extern char **environ;
    char path[PATH_MAX], number[16];
    const FamilyPage *page = title_page;
    const int kept[] = {page->page, page->events, page->pipes[0], page->pipes[1]};
    for (unsigned i = 0; i < 4; ++i) if (kept[i] >= 0) (void)fcntl(kept[i], F_SETFD, 0);
    snprintf(path, sizeof(path), "%s/MacOS/ReadyEngine", title_family->contents);
    snprintf(number, sizeof(number), "%d", page->page);
    char *const arguments[] = {path, (char *)option, NULL};
    posix_spawnattr_t attributes;
    int error = setenv(page_variable, number, 1) ? errno : posix_spawnattr_init(&attributes);
    if (!error) error = posix_spawnattr_setflags(&attributes, pid ? 0 : POSIX_SPAWN_SETEXEC);
    if (!error) error = ready_4k_program(&attributes);
    if (!error) error = posix_spawn(pid, path, NULL, &attributes, arguments, environ);
    (void)unsetenv(page_variable);
    for (unsigned i = 0; i < 4; ++i) if (kept[i] >= 0) (void)fcntl(kept[i], F_SETFD, FD_CLOEXEC);
    return error;
}

static void family_again(void *context)
{
    (void)context;
    fprintf(stderr, "READY_TITLE_HOST again=%s\n", strerror(start_program(again_option, NULL)));
}

/* What the launch wants to have run, in this process: the first of Linux. Or, with
 * `again`, what a descendant of it became. */
static int32_t run_order(ReadyLinuxResidentRun enter, ReadyLinuxResidentAgain again, const ReadyLinuxOrder *order, char *text)
{
    const size_t count = READY_LINUX_ORDER_PATHS + (size_t)order->argc + order->envc;
    const char **strings = calloc(count, sizeof(*strings)), *const end = text + order->bytes;
    if (!strings) return -ENOMEM;
    char *at = text;
    for (size_t i = 0; i < count; ++i, at += strlen(at) + 1) {
        if (at >= end) { free(strings); return -EPROTO; }
        strings[i] = i < READY_LINUX_ORDER_PATHS && (order->absent >> i & 1) ? NULL : at;
    }
    const struct ReadyLinuxSteamLibraries steam = {strings[8], strings[9], strings[10]};
    const struct ReadyLinuxSessionPaths paths = {.size = sizeof(paths), .ipc = strings[4], .vulkan = strings[5], .cwd = strings[6],
        .cancelled = family_cancelled, .family = strings[7], .familyMode = order->familyMode, .perProcess = 1,
        .steam = steam.client ? &steam : NULL, .again = family_again};
    const struct ReadyLinuxLaunch launch = {.size = sizeof(launch), .argc = order->argc, .envc = order->envc, .root = strings[0],
        .wine = strings[1], .home = strings[2], .title = strings[3], .argv = strings + READY_LINUX_ORDER_PATHS,
        .envp = strings + READY_LINUX_ORDER_PATHS + order->argc, .context = title_family->state, .dispatch = family_device,
        .vulkan = family_vulkan, .session = &paths};
    const int32_t status = at != end ? -EPROTO : again ? again(&launch, title_page->owner) : enter(&launch);
    free(strings);
    return status;
}

/* For the programs that its descendants become, for as long as they live. */
static bool note_places(const ReadyLinuxOrder *order, const char *text)
{
    const char *end = text;
    for (unsigned i = 0; i < READY_LINUX_ORDER_PATHS; ++i) end += strlen(end) + 1;
    const uint32_t next = title_page->orders;
    FamilyPlaces *places = family_places(next);
    const size_t bytes = (size_t)(end - text);
    if (bytes > sizeof(places->text)) return false;
    places->order = *order;
    places->order.argc = places->order.envc = 0;
    places->order.bytes = (uint32_t)bytes;
    memcpy(places->text, text, bytes);
    __atomic_store_n(&title_page->orders, next + 1, __ATOMIC_RELEASE);
    return true;
}

static int wait_copy(pid_t pid);
static int follow_launch(int launch, pid_t pid)
{
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/Frameworks/libReadyLinuxResident.dylib", title_family->contents);
    ReadyLinuxResidentRun enter = NULL;
    ReadyLinuxResidentReserve release = NULL;
    ReadyLinuxDisplayWindow hold = NULL;
    ReadyLinuxOrder order;
    while (read_all(launch, &order, sizeof(order))) {
        char *text = order.bytes && order.bytes <= READY_LINUX_ORDER_BYTES && order.argc <= 4096 && order.envc <= 4096
            ? malloc(order.bytes) : NULL;
        if (!text || !read_all(launch, text, order.bytes) || text[order.bytes - 1]) { free(text); break; }
        int32_t status = 0;
        if (!enter) { /* the launch has checked the file by now */
            void *module = dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST);
            enter = module ? (ReadyLinuxResidentRun)dlsym(module, "ready_linux_guest_v2") : NULL;
            release = module ? (ReadyLinuxResidentReserve)dlsym(module, "ready_linux_guest_release_v2") : NULL;
            hold = module ? (ReadyLinuxDisplayWindow)dlsym(module, "ready_linux_display_window_v1") : NULL;
            /* Leaves room above the guest for what the drawing processes map. */
            status = enter && release && hold ? hold(1) : -ENOTSUP;
            (void)ready_prepare_linux_files();
        }
        if (!status && !note_places(&order, text)) status = -ENAMETOOLONG;
        if (!status) status = run_order(enter, NULL, &order, text);
        memset_s(text, order.bytes, 0, order.bytes); /* a store's arguments */
        free(text);
        if (send(launch, &status, sizeof(status), 0) != sizeof(status)) break;
    }
    (void)wait_copy(pid);
    const int released = release ? release() : 0;
    if (released) fprintf(stderr, "READY_LINUX_TITLE release=%d\n", released);
    return released;
}

/* In a copy. The plan is JSON, at the start of the text. */
static bool read_plan(FamilyPage *page, uint32_t length)
{
    @autoreleasepool {
        char **const before = environ;
        NSMutableSet<NSString *> *known = [NSMutableSet set];
        for (char **entry = before; *entry; ++entry) [known addObject:@(*entry)];
        NSDictionary *plan = [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:page->text length:length] options:0 error:NULL];
        if (![plan isKindOfClass:NSDictionary.class] || ![plan[@"environment"] isKindOfClass:NSDictionary.class]) return false;
        NSString *generation = plan[@"generation"], *coded = plan[@"request"], *steam = plan[@"steam"];
        NSData *request = coded ? [[NSData alloc] initWithBase64EncodedString:coded options:0] : nil;
        NSData *session = steam ? [[NSData alloc] initWithBase64EncodedString:steam options:0] : nil;
        if (generation.length != 36 || !request.length || (steam && !session.length) ||
            !ready_display_environment(plan[@"environment"])) return false;
        NSMutableData *settings = [NSMutableData data];
        for (char **entry = environ; *entry; ++entry)
            if (![known containsObject:@(*entry)]) [settings appendBytes:*entry length:strlen(*entry) + 1];
        strlcpy(page->generation, generation.UTF8String, sizeof(page->generation));
        page->state = (ReadyLinuxFamilyState){.rate = [plan[@"rate"] unsignedIntValue], .chroma = [plan[@"chroma"] unsignedIntValue],
            .width = [plan[@"viewWidth"] doubleValue], .height = [plan[@"viewHeight"] doubleValue]};
        page->monitor = [plan[@"monitor"] boolValue];
        page->width = [plan[@"width"] doubleValue];
        page->height = [plan[@"height"] doubleValue];
        memset_s(page->text, length, 0, length); /* it can hold a store's token */
        uint32_t at = 0;
        NSData *const parts[] = {request, session, settings};
        uint32_t *const places[][2] = {{&page->request, &page->requestBytes}, {&page->steam, &page->steamBytes},
                                       {&page->settings, &page->settingsBytes}};
        if (request.length + session.length + settings.length > FAMILY_PAGE - sizeof(*page) - FAMILY_ORDERS * FAMILY_PLACES) return false;
        for (unsigned i = 0; i < 3; ++i) {
            *places[i][0] = at;
            *places[i][1] = (uint32_t)parts[i].length;
            memcpy(page->text + at, parts[i].bytes, parts[i].length);
            at += (uint32_t)parts[i].length;
        }
        return true;
    }
}

static int wait_copy(pid_t pid)
{
    int status = -1;
    while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return status;
}

static bool know_family(void)
{
    static CGSize picture;
    static ReadyLinuxFamily family;
    static char contents[PATH_MAX];
    FamilyPage *page = title_page;
    if (proc_pidpath(getpid(), contents, sizeof(contents)) <= 0) return false;
    for (int i = 0; i < 2; ++i) { /* MacOS/ReadyEngine */
        char *name = strrchr(contents, '/');
        if (!name) return false;
        *name = 0;
    }
    picture = CGSizeMake(page->width, page->height);
    family = (ReadyLinuxFamily){.contents = contents, .generation = page->generation, .request = page->text + page->request,
        .requestBytes = page->requestBytes, .steam = page->steamBytes ? page->text + page->steam : NULL, .steamBytes = page->steamBytes,
        .pipes = {page->pipes[0], page->pipes[1]}, .state = &page->state, .events = page->events, .monitor = (int)page->monitor,
        .apple = ready_linux_title_apple(), .owner = &picture, .layer = family_layer, .resize = family_resize};
    title_family = &family;
    return true;
}

/* Memory of its own kind, with no name and not on a disk: the plan can hold a store's token. */
static FamilyPage *open_page(int fd)
{
    struct stat info;
    if (fstat(fd, &info) || info.st_uid != geteuid() || info.st_size < FAMILY_PAGE) return NULL;
    void *page = mmap(NULL, FAMILY_PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    return page == MAP_FAILED ? NULL : page;
}

static FamilyPage *make_page(int *fd)
{
    char name[32];
    snprintf(name, sizeof(name), "/ready-title-%08x%08x", arc4random(), arc4random());
    *fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (*fd < 0) return NULL;
    (void)shm_unlink(name);
    return ftruncate(*fd, FAMILY_PAGE) || fcntl(*fd, F_SETFD, FD_CLOEXEC) ? NULL : open_page(*fd);
}

/* The program that a descendant of the first process became. Its guest has not started yet.
 * Or, with `mode`, the one that asks for the monitor's. */
int ready_linux_title_again(bool mode)
{
    const char *number = getenv(page_variable);
    const int fd = number ? atoi(number) : -1;
    (void)unsetenv(page_variable);
    title_page = fd > 2 ? open_page(fd) : NULL;
    if (getpagesize() != 4096 || !title_page || title_page->page != fd || !know_family()) return EX_USAGE;
    const uint32_t orders = __atomic_load_n(&title_page->orders, __ATOMIC_ACQUIRE);
    const int kept[] = {fd, title_page->events, title_page->pipes[0], title_page->pipes[1]};
    for (unsigned i = 0; i < 4; ++i) if (kept[i] >= 0) (void)fcntl(kept[i], F_SETFD, FD_CLOEXEC);
    if (mode) { /* before the first of Linux: only says what the monitor shows */
        int (*say)(const ReadyLinuxFamily *) = display_symbol("ready_linux_family_mode_v1");
        return say ? say(title_family) : 1;
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/Frameworks/libReadyLinuxResident.dylib", title_family->contents);
    void *module = orders ? dlopen(path, RTLD_LOCAL | RTLD_NOW | RTLD_FIRST) : NULL;
    ReadyLinuxResidentAgain again = module ? (ReadyLinuxResidentAgain)dlsym(module, "ready_linux_guest_again_v1") : NULL;
    ReadyLinuxDisplayWindow hold = module ? (ReadyLinuxDisplayWindow)dlsym(module, "ready_linux_display_window_v1") : NULL;
    FamilyPlaces *places = family_places(orders - 1);
    const int status = again && hold && !hold(1) ? run_order(NULL, again, &places->order, places->text) : -ENOTSUP;
    if (status < 0) fprintf(stderr, "READY_TITLE_HOST pid=%d went-on=%d\n", getpid(), status);
    return status < 0 ? 126 : status;
}

int ready_linux_title_family(const char *path)
{
    static FamilyControl control = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
    int pipes[2], launch[2], memory;
    uint32_t length;
    if (getpagesize() != 4096) return EX_USAGE;
    (void)close(3); /* an admission that this process does not use */
    (void)close(4);
    const int fd = connect_ready(path);
    if (fd < 0) return EX_UNAVAILABLE;
    FamilyPage *page = title_page = make_page(&memory);
    if (!page || socketpair(AF_UNIX, SOCK_DGRAM, 0, control.lines) || socketpair(AF_UNIX, SOCK_STREAM, 0, launch))
        return EX_OSERR;
    for (int i = 0; i < 2; ++i) {
        (void)fcntl(launch[i], F_SETNOSIGPIPE, 1);
        (void)fcntl(control.lines[i], F_SETNOSIGPIPE, 1);
    }
    if (!receive_length(fd, pipes, &length) || !read_all(fd, page->text, length)) return EX_DATAERR;
    pid_t pid = fork();
    if (!pid) {
        page->read = read_plan(page, length);
        _exit(0);
    }
    (void)wait_copy(pid);
    if (!page->read || (page->steamBytes != 0) != (pipes[0] >= 0)) return EX_DATAERR;
    for (uint32_t at = 0; at < page->settingsBytes;) {
        char *entry = page->text + page->settings + at, *value = strchr(entry, '=');
        at += (uint32_t)strlen(entry) + 1;
        if (!value) return EX_DATAERR;
        *value = 0;
        if (setenv(entry, value + 1, 1)) return EX_OSERR;
    }
    control.ready = fd;
    control.state = &page->state;
    page->result = -EIO;
    page->owner = getpid();
    page->page = memory;
    page->events = control.lines[1];
    memcpy(page->pipes, pipes, sizeof(pipes));
    if (!know_family()) return EX_OSERR;
    if (title_family->monitor && start_program(mode_option, &pid)) return EX_OSERR; /* it needs the driver */
    pthread_t listener;
    if (pthread_create(&listener, NULL, family_listen, &control)) return EX_OSERR;
    if (title_family->monitor) { /* Ready sizes its input window, then says go */
        if (wait_copy(pid)) { family_say(&control, "failed gpu", 10); return EX_UNAVAILABLE; }
        pthread_mutex_lock(&control.lock);
        while (!control.allowed && !__atomic_load_n(&control.state->stop, __ATOMIC_RELAXED))
            pthread_cond_wait(&control.changed, &control.lock);
        pthread_mutex_unlock(&control.lock);
    }
    if (!(pid = fork())) {
        int (*title)(const ReadyLinuxFamily *, int) = display_symbol("ready_linux_family_title_v1");
        close(launch[0]);
        page->result = title ? title(title_family, launch[1]) : -ENOENT;
        _exit(0);
    }
    close(launch[1]);
    if (pid < 0) { family_say(&control, "failed start", 12); return EX_OSERR; }
    char line[128];
    family_say(&control, line, (size_t)snprintf(line, sizeof(line), "started %d", getpid()));
    const int released = follow_launch(launch[0], pid), status = released ? released : page->result;
    fprintf(stderr, "READY_TITLE_HOST ended=%d\n", status);
    family_say(&control, line, (size_t)snprintf(line, sizeof(line), "linux-exit %s %d", title_family->generation, status));
    return 0;
}

int ready_linux_title_host(const char *path)
{
    const char *alone = getenv("READY_SEPARATE_WINE");
    if (getpagesize() != 4096 || (!ready_separate_wine_client() && (!alone || strcmp(alone, "own")))) return EX_USAGE;
    /* Ready's own library runs while it starts this process. These are its, not a title's. */
    for (const char *const *key = (const char *const[]){"READY_LIBRARY_OWNER", "READY_LIBRARY_OWNER_BACKEND", "READY_LIBRARY_SCANOUT",
         "READY_DISPLAY_LIBRARY_DIRECT", "READY_DISPLAY_LIBRARY_STREAM", "READY_DISPLAY_LIBRARY_LOCAL", NULL}; *key; ++key) unsetenv(*key);
    const int fd = connect_ready(path);
    if (fd < 0) return EX_UNAVAILABLE;
    __attribute__((objc_precise_lifetime)) ReadyLinuxTitleHost *host = [ReadyLinuxTitleHost new];
    host->_socket = fd;
    host->_plan = receive_plan(fd, host->_pipes);
    NSString *request = host->_plan[@"request"], *generation = host->_plan[@"generation"], *model = host->_plan[@"model"];
    NSDictionary<NSString *, NSString *> *environment = host->_plan[@"environment"];
    host->_request = request ? [[NSData alloc] initWithBase64EncodedString:request options:0] : nil;
    host->_generation = generation;
    host->_monitor = [host->_plan[@"monitor"] boolValue];
    host->_allowed = !host->_monitor;
    NSString *steam = host->_plan[@"steam"];
    host->_steam = steam ? [[NSData alloc] initWithBase64EncodedString:steam options:0] : nil;
    if (!!steam != (host->_pipes[0] >= 0)) return EX_DATAERR;
    if (!host->_request.length || generation.length != 36 || !model.isAbsolutePath || ![environment isKindOfClass:NSDictionary.class])
        return EX_DATAERR;
    host->_output = dispatch_queue_create("app.ready.title-host", DISPATCH_QUEUE_SERIAL);
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyProhibited; /* no Dock icon, no focus taken from Ready */
    __attribute__((objc_precise_lifetime)) id activity = [NSProcessInfo.processInfo
        beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical reason:@"Playing a Wine Linux title"];
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    [environment enumerateKeysAndObjectsUsingBlock:^(NSString *key, NSString *value, BOOL *stop) {
        [lines addObject:[NSString stringWithFormat:@"%@=%@", key, value]];
    }];
    const char **entries = calloc(lines.count + 1, sizeof(*entries));
    for (NSUInteger i = 0; entries && i < lines.count; ++i) entries[i] = lines[i].UTF8String;
    if (!entries) return EX_OSERR;
    [host listen];
    const int status = ready_run_embedded_display_v1(model.fileSystemRepresentation, entries, lines.count, (__bridge void *)host,
        connected, received);
    free(entries);
    fprintf(stderr, "READY_TITLE_HOST ended=%d\n", status);
    [host tell:[NSString stringWithFormat:@"ended %d", status]];
    dispatch_sync(host->_output, ^{});
    [NSProcessInfo.processInfo endActivity:activity];
    close(fd);
    return status;
}

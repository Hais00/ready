// SPDX-License-Identifier: GPL-3.0-only
// Included after the runner's private RunWithLkd entry point.
static void readyStartHost(pid_t owner, const ReadyLinuxLaunch *launch)
{
    readyOwner = owner;
    readyRoot = launch->root;
    readyWine = launch->wine;
    G = new Host();
    G->Pid = getpid();
    ReadyStallLog::Start();
    LogMan::Throw::InstallHandler(AssertHandler);
    LogMan::Msg::InstallHandler(MsgHandler);
    FEXCore::Threads::Thread::SetInternalPointers({.CreateThread = CreateFexThread, .CleanupAfterFork = CleanupAfterFork});
    std::string features;
    G->Features = GetDarwinHostFeatures(&features);
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "1");
}

extern "C" __attribute__((visibility("default")))
int ready_linux_guest_again_v1(const ReadyLinuxLaunch *launch, int32_t owner)
{
    if (getpagesize() != 4096) return -ENOTSUP;
    const auto *session = launch && launch->size == sizeof(*launch) ? launch->session : nullptr;
    if (!session || session->size != sizeof(*session) || !session->perProcess || !session->again || !session->cancelled ||
        session->childVulkan || !launch->dispatch || owner <= 1 || owner == getpid() || !lkd_reexec_pending() ||
        !readyDirectory(launch->root) || !readyDirectory(launch->wine) || !readyDirectory(launch->title) ||
        !readyDirectory(launch->home) || !readyDirectory(session->ipc) || !readyDirectory(session->vulkan)) return -EINVAL;
    if (readyBusy.test_and_set() || readyOwner) return -EBUSY;
    if (const int error = readyReserveWindow()) return error;
    for (int sig : readySignals)
        if (sigaction(sig, nullptr, &readySaved[sig])) return -errno;
    readyStartHost(owner, launch);
    static ReadyGuestLifetime lifetime;
    if (!lifetime.start()) return -ENOMEM;
    readyLaunch = launch;
    Args args;
    args.Reexec = true;
    const int status = RunWithLkd(args, G->Opt);
    ReadyStopHelpers();
    return status;
}

extern "C" __attribute__((visibility("default")))
int ready_linux_guest_v2(const ReadyLinuxLaunch *launch)
{
    if (getpagesize() != 4096) return -ENOTSUP;
    if (!launch || (launch->size != sizeof(*launch) && launch->size != offsetof(ReadyLinuxLaunch, session) &&
        launch->size != offsetof(ReadyLinuxLaunch, vulkan)) || launch->reserved ||
        !launch->dispatch || !launch->argc || launch->argc > 4096 || launch->envc > 4096 ||
        !launch->argv || (launch->envc && !launch->envp) ||
        !readyDirectory(launch->root) || !readyDirectory(launch->wine) ||
        !readyDirectory(launch->title) || !readyDirectory(launch->home)) return -EINVAL;
    if (readyBusy.test_and_set()) return -EBUSY;
    struct Release {
        ~Release() { readyBusy.clear(); }
    } release;
    Args args;
    if (launch->size == sizeof(*launch) && launch->session) {
        const auto *session = launch->session;
        if ((session->size != sizeof(*session) && session->size != offsetof(ReadyLinuxSessionPaths, childVulkan) &&
            session->size != offsetof(ReadyLinuxSessionPaths, family)) ||
            session->reserved ||
            !readyDirectory(session->ipc) || !readyDirectory(session->vulkan) ||
            !session->cwd || session->cwd[0] != '/') return -EINVAL;
        if (session->size >= offsetof(ReadyLinuxSessionPaths, childVulkan) && (session->perProcess > 1 ||
            (session->perProcess && session->size == sizeof(*session) && session->childVulkan) ||
            (!session->perProcess && session->size == sizeof(*session) && session->again) ||
            session->familyMode > READY_LINUX_FAMILY_SERVE ||
            (session->familyMode ? !readyDirectory(session->family) : session->family != nullptr))) return -EINVAL;
        if (session->size >= offsetof(ReadyLinuxSessionPaths, childVulkan)) {
            const auto *store = session->steam;
            if (store && (!readyDirectory(store->client) || !readyDirectory(store->dotnet) ||
                          !readyDirectory(store->worker))) return -EINVAL;
            if (session->family) {
                // Never expose the process registry and synchronization
                // tables through a guest bind, even read-only.
                const auto exposed = [&](const char *mount) {
                    char path[PATH_MAX];
                    if (!realpath(mount, path)) return true;
                    const size_t n = strlen(path);
                    return !strncmp(path, session->family, n) &&
                        (!session->family[n] || session->family[n] == '/');
                };
                if (exposed(launch->root) || exposed(launch->wine) || exposed(launch->home) ||
                    exposed(launch->title) || exposed(session->ipc) || exposed(session->vulkan) ||
                    (store && (exposed(store->client) || exposed(store->worker) || exposed(store->dotnet)))) return -EINVAL;
            }
        }
        args.Cwd = session->cwd;
    }
    for (unsigned i = 0; i < launch->argc; ++i) {
        if (!launch->argv[i]) return -EINVAL;
        args.GuestArgv.emplace_back(launch->argv[i]);
    }
    args.ElfPath = args.GuestArgv.front();
    if (args.ElfPath.empty() || args.ElfPath.front() != '/') return -EINVAL;
    for (unsigned i = 0; i < launch->envc; ++i) {
        if (!launch->envp[i] || !strchr(launch->envp[i], '=')) return -EINVAL;
        args.Env.emplace_back(launch->envp[i]);
    }
    if (readyOwner && (!ReadyIsOwner() || readyRoot != launch->root || readyWine != launch->wine))
        return -EXDEV;
    if (const int error = readyReserveWindow()) return error;
    if (!readyWindowIntact()) {
        std::fprintf(stderr, "READY_LINUX_LAYOUT window_changed=1\n");
        return -EADDRINUSE;
    }
    if (!ready_lkd_idle() || (readyConfigured && ready_lkd_end_process())) return -EBUSY;
    for (int sig : readySignals)
        if (sigaction(sig, nullptr, &readySaved[sig])) return -errno;
    if (!readyOwner) {
        readyStartHost(getpid(), launch);
    }
    ReadyGuestLifetime lifetime;
    const auto *paths = launch->size == sizeof(*launch) ? launch->session : nullptr;
    if (paths && paths->cancelled && !lifetime.start()) return -ENOMEM;
    readyLaunch = launch;
    ReadyChildServer children;
    if (paths && paths->size == sizeof(*paths) && paths->childVulkan) {
        if (!launch->vulkan || !children.start(launch->context, paths->childVulkan)) {
            readyLaunch = nullptr;
            return -EIO;
        }
    }
    const auto run = [](const Args &invocation) {
        int status = RunWithLkd(invocation, G->Opt);
        ReadyStopHelpers();
        lkd_set_current(nullptr);
        for (int sig : readySignals)
            if (sigaction(sig, &readySaved[sig], nullptr)) status = -errno;
        // Drop translations before another image can reuse its addresses.
        G->CTX.reset();
        G->Signals.reset();
        G->Syscalls.reset();
        return status;
    };
    int status = run(args);
    // The alternate loader execs Wine in this same guest. Its bootstrap
    // and wineserver can outlive it and need the normal Wine exit barrier.
    const bool wineTitle = args.ElfPath == "/opt/wine/bin/wine" ||
        args.ElfPath == "/opt/ready-vulkan/ready-child";
    if (wineTitle && readyFamilyMode() != READY_LINUX_FAMILY_JOIN &&
        ready_lkd_idle() && readyConfigured && ready_lkd_end_process() > 0) {
        // Same family, mounts and prefix. Let Wine retire its own services.
        // Never wait on an arbitrary Darwin child of the GUI.
        args.ElfPath = "/opt/wine/bin/wineserver";
        args.GuestArgv = {args.ElfPath, "-w"};
        args.Cwd = "/";
        readyWaitingServer = true;
        const int server = run(args);
        readyWaitingServer = false;
        if (server) status = -EIO;
    }
    // A joining game may outlive its bootstrap by hours. The provider
    // owns wineserver, so only wait for our own LKD process tree. Keep
    // the graphics channels, prefix and store lifetime open throughout.
    const bool joinedTitle = readyFamilyMode() == READY_LINUX_FAMILY_JOIN && readyStopWord;
    if (readyConfigured && ready_lkd_drain_children(joinedTitle ? readyRelayStop : nullptr)) {
        ready_lkd_report_live("drain");
        status = -EBUSY;
    }
    if (!status && readyStopWord && readyStopWord->load()) status = -ECANCELED;
    children.stop();
    readyLaunch = nullptr;
    if (!ready_lkd_idle() || (readyConfigured && ready_lkd_end_process())) {
        ready_lkd_report_live(ready_lkd_idle() ? "end" : "window");
        return -EBUSY;
    }
    return status;
}

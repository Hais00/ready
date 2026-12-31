// SPDX-License-Identifier: GPL-3.0-only
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace Ready.SteamHost;

// Default probes use C exports only. Bounded token authentication is separate
// and gates selected private/public member calls against the exact embedded ABI.
internal static unsafe class FactoryProbe
{
    [StructLayout(LayoutKind.Sequential)] internal struct Callback { public int User, Id; public nint Payload; public int Bytes; }
    [StructLayout(LayoutKind.Sequential)] internal struct Guarded { public ulong Before; public Callback Value; public ulong After; }
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate nint Factory(nint name, nint code);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int CreateUser(ref int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int CreatePipe();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int ConnectUser(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void ReleaseUser(int pipe, int user);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte ReleasePipe(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] internal delegate byte GetCallback(int pipe, Callback* value);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] internal delegate void FreeCallback(int pipe);
    public static int Run(string root, TextWriter output, string mode, NativeCredential? credential = null)
    {
        Program.Event(output,new{stage="native_factory_entered",candidate=WineBoundary.CachedFirstCandidate,credentialsRead=credential is not null});
        bool x64 = RuntimeInformation.ProcessArchitecture == Architecture.X64;
        if (!x64 && RuntimeInformation.ProcessArchitecture != Architecture.X86) return 2;
        string[] names = x64 ? ["steamclient64.dll", "tier0_s64.dll", "vstdlib_s64.dll"] : ["steamclient.dll", "tier0_s.dll", "vstdlib_s.dll"];
        using var admission = NativeSteamAbi.AdmitProvider(root);
        string? ipc = Environment.GetEnvironmentVariable("steam_master_ipc_name_override");
        if (ipc is null || !ipc.StartsWith("ReadyNative-", StringComparison.Ordinal) || ipc.Length > 96) return 2;
        int size = Marshal.SizeOf<Callback>();
        if (size != (x64 ? 24 : 16) || Marshal.OffsetOf<Callback>(nameof(Callback.Payload)).ToInt32() != 8 || Marshal.OffsetOf<Callback>(nameof(Callback.Bytes)).ToInt32() != (x64 ? 16 : 12)) return 2;
        Program.Event(output, new { stage = "preload", architecture = RuntimeInformation.ProcessArchitecture.ToString(), callbackBytes = size, credentialsRead = credential is not null, authenticationAttempted = false });
        if (WineBoundary.Selected && mode != "--ipc-consumer" || mode is "--native-online-host" or "--authenticate-online-bounded" or "--native-user-diagnostic")
        {
            Environment.SetEnvironmentVariable("SteamGameId", null); Environment.SetEnvironmentVariable("SteamAppId", null);
            PrivateSteamRegistry.Configure(root, Path.Combine(root, names[0]), (uint)Environment.ProcessId);
            if(WineBoundary.CachedFirstCandidate)Directory.SetCurrentDirectory(@"C:\ReadySteam");
        }
        else if (WineBoundary.Selected || Environment.GetEnvironmentVariable("READY_STEAM_PRIVATE_REGISTRY") is not null) PrivateSteamRegistry.Attach();
        nint module = LoadLibraryExW(Path.Combine(root, names[0]), 0, 0x00000900); // DLL_LOAD_DIR | SYSTEM32 only.
        if (module == 0) { Program.Event(output, new { stage = "load_failed", code = Marshal.GetLastPInvokeError() }); return 4; }
        bool matched = admission.MatchesLoadedModules(module);
        Program.Event(output, new { stage = "loaded", matchedModules = matched }); if (!matched) return 4;
        NativeLogonInstance.Verify(output);
        if(mode=="--wine-instance-policy-probe")return 0;
        var abi = new NativeSteamAbi(admission, module, output);
        T Export<T>(string name) where T : Delegate => Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(module, name));
        var factory = Export<Factory>("CreateInterface"); nint engine = 0, client = 0; var found = new Dictionary<string, bool>();
        foreach (string name in new[] { "CLIENTENGINE_INTERFACE_VERSION005", "SteamClient023", "SteamClient022", "SteamClient021", "SteamClient020" })
        { nint text = Marshal.StringToCoTaskMemUTF8(name); try { nint value = factory(text, 0); found[name] = value != 0; if (name == "CLIENTENGINE_INTERFACE_VERSION005") engine = value; if (name == "SteamClient023") client = value; } finally { Marshal.FreeCoTaskMem(text); } }
        Program.Event(output, new { stage = "factory", interfaces = found });
        var create = Export<CreateUser>("Steam_CreateGlobalUser"); var release = Export<ReleaseUser>("Steam_ReleaseUser"); var releasePipe = Export<ReleasePipe>("Steam_BReleaseSteamPipe");
        var fetch = Export<GetCallback>("Steam_BGetCallback"); var free = Export<FreeCallback>("Steam_FreeLastCallback");
        if (mode == "--ipc-consumer")
        {
            int connection = Export<CreatePipe>("Steam_CreateSteamPipe")(), connected = connection > 0 ? Export<ConnectUser>("Steam_ConnectToGlobalUser")(connection) : 0;
            if (connected > 0) release(connection, connected); bool closed = connection <= 0 || releasePipe(connection) != 0;
            Program.Event(output, new { stage = "consumer", connected = connected > 0, pipeCreated = connection > 0, pipeClosed = closed, globalUserCreated = false, authenticationAttempted = false });
            Program.Event(output, new { stage = "module_retained_until_process_exit" }); return closed ? 0 : 4;
        }
        int pipe = 0, user = 0, callbacks = 0, frees = 0; bool guards = true, released = false, authReady = false; uint thread = GetCurrentThreadId();
        try
        {
            Program.Event(output, new { stage = "create_user_entered" }); user = create(ref pipe);
            Program.Event(output, new { stage = "disconnected_user", userCreated = user > 0, pipeCreated = pipe > 0 });
            if (user <= 0 || pipe <= 0) return 4;
            if(mode=="--wine-empty-cache-probe"&&!NativeAuthentication.VerifyEmptyCachedAbi(abi,module,engine,user,pipe,output))return 4;
            if (mode=="--wine-abi-probe") NativeAuthentication.VerifyDisconnectedAbi(abi,module,engine,client,user,pipe,output);
            if (credential is not null)
            {
                nint lifeline = 0;
                bool persistent = mode is "--native-online-host" or "--native-user-diagnostic";
                if (persistent && (!long.TryParse(Environment.GetEnvironmentVariable("READY_STEAM_LIFELINE"), out long value) || value <= 0)) return 2;
                else if (persistent) lifeline = (nint)long.Parse(Environment.GetEnvironmentVariable("READY_STEAM_LIFELINE")!);
                var result = NativeAuthentication.Run(abi, module, engine, client, user, pipe, credential, output,
                    mode is "--authenticate-online-bounded" or "--native-online-host" or "--native-user-diagnostic", lifeline);
                authReady = persistent ? result.Authenticated && result.ParentClosed : result.Ready;
                guards = result.Guards; callbacks = result.Callbacks; frees = result.Frees;
            }
            else
            {
                if (mode == "--ipc-host") Program.Event(output, new { stage = "ipc_ready", authenticated = false });
                var clock = Stopwatch.StartNew(); bool signalled = false;
                while (clock.ElapsedMilliseconds < (mode == "--ipc-host" ? 15000 : 500))
                {
                    var item = new Guarded { Before = 0x1248124812481248, After = 0x8765876587658765 };
                    if (fetch(pipe, &item.Value) != 0)
                    {
                        callbacks++; guards &= item.Before == 0x1248124812481248 && item.After == 0x8765876587658765 && item.Value.Bytes is >= 0 and <= 4 * 1024 * 1024 && GetCurrentThreadId() == thread;
                        free(pipe); frees++;
                    }
                    else Thread.Sleep(10);
                    if (mode == "--ipc-host")
                    {
                        nint input = GetStdHandle(-10);
                        if (!PeekNamedPipe(input, 0, 0, 0, out uint available, 0)) { signalled = true; break; }
                        if (available > 0) { signalled = true; break; }
                    }
                }
                if (mode == "--ipc-host") Program.Event(output, new { stage = "ipc_released_by_parent", signalled });
            }
        }
        finally { if (user > 0) release(pipe, user); if (pipe > 0) released = releasePipe(pipe) != 0; }
        Program.Event(output, new { stage = "released", released, callbackCount = callbacks, callbackFreeCount = frees, callbackGuards = guards, payloadInspected = false, steamUILoaded = GetModuleHandleW("SteamUI.dll") != 0,
            genuineAuthenticatedHostVerified = false, gameLaunchAttempted = false });
        bool shutdown = true;
        if (credential is not null && mode is not ("--native-online-host" or "--native-user-diagnostic"))
        {
            shutdown = NativeAuthentication.Shutdown(abi, client, output);
            Program.Event(output, new { stage = "public_shutdown", allPipesClosed = shutdown });
        }
        else if (credential is not null)
        {
            // The global engine owns native background threads. This dedicated
            // host's lifetime ends at process exit after user/pipe release, as on
            // macOS; do not destroy that singleton while its threads are alive.
            // Bounded offline ABI probes still exercise the public shutdown call.
            Program.Event(output, new { stage = "engine_retained_until_process_exit", userPipeReleased = released, callbackCount = callbacks, callbackFreeCount = frees });
        }
        // Dedicated worker owns module lifetime. Background native threads may outlive
        // user/pipe release; do not unload their code. The supervisor requires exit zero.
        Program.Event(output, new { stage = "module_retained_until_process_exit" });
        return released && guards && callbacks == frees && shutdown && found["CLIENTENGINE_INTERFACE_VERSION005"] && (credential is null || authReady) ? 0 : 4;
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern nint LoadLibraryExW(string path, nint reserved, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern nint GetModuleHandleW(string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern uint GetModuleFileNameW(nint module, System.Text.StringBuilder text, uint size);
    [DllImport("kernel32.dll")] private static extern uint GetCurrentThreadId();
    [DllImport("kernel32.dll")] private static extern nint GetStdHandle(int kind);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool PeekNamedPipe(nint pipe, nint buffer, uint length, nint read, out uint available, nint remaining);
}

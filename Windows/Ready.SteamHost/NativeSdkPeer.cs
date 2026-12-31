// SPDX-License-Identifier: GPL-3.0-only
using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;
using Ready.SteamBootstrap;

namespace Ready.SteamHost;

// An independently initialized genuine game SDK in the host's private namespace.
// Its registry view belongs to this AppContainer, never the desktop Steam key.
internal static class NativeSdkPeer
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte Initialize();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int InitializeEx(nint versions, nint error);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void VoidCall();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate nint Accessor();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte Logged(nint self);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate ulong Identity(nint self);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte Subscribed(nint self, uint app);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate uint AppIdentity(nint self);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int CreatePipe();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int ConnectUser(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void ReleaseUser(int pipe, int user);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte ReleasePipe(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.StdCall)] private delegate uint PrepareDiscovery(ref BootstrapRequest request);

    internal static async Task<int> Run(string root, string sdk, TextWriter output)
    {
        string phase = "peer_input";
        try
        {
            if (WineBoundary.Selected) { if (!WineBoundary.Validate()) return 2; }
            else
            {
            if (!OpenProcessToken(GetCurrentProcess(), 8, out var token)) return 2;
            using (token) if (!GetTokenInformation(token, 29, out int lowbox, 4, out _) || lowbox != 1 && Environment.GetEnvironmentVariable("READY_STEAM_PRIVATE_REGISTRY") is null) return 2;
            }
            if (Environment.GetEnvironmentVariable("steam_master_ipc_name_override") is not { } ns || !ns.StartsWith("ReadyNative-", StringComparison.Ordinal)) return 2;
            bool externalBootstrap = Environment.GetEnvironmentVariable("READY_STEAM_EXTERNAL_BOOTSTRAP") == "1";
            Program.Event(output, new { stage = "native_sdk_waiting_for_context", externalBootstrap, sdkLoaded = false });
            using var budget = new CancellationTokenSource(TimeSpan.FromSeconds(externalBootstrap ? 20 : 3));
            byte[] frame = new byte[16]; var input = Console.OpenStandardInput(); await input.ReadExactlyAsync(frame, budget.Token);
            if (await input.ReadAsync(new byte[1], budget.Token) != 0) return 2;
            ulong expected = BinaryPrimitives.ReadUInt64BigEndian(frame); uint app = BinaryPrimitives.ReadUInt32BigEndian(frame.AsSpan(8)); uint host = BinaryPrimitives.ReadUInt32BigEndian(frame.AsSpan(12));
            CryptographicOperations.ZeroMemory(frame);
            if (expected == 0 || app is 0 or uint.MaxValue || host == 0) return 2;
            Environment.SetEnvironmentVariable("SteamGameId", null);
            Environment.SetEnvironmentVariable("SteamAppId", app.ToString(System.Globalization.CultureInfo.InvariantCulture));
            root = Path.GetFullPath(root); sdk = Path.GetFullPath(sdk);
            if ((!WineBoundary.Selected && !Path.GetDirectoryName(sdk)!.Equals(root, StringComparison.OrdinalIgnoreCase))
                || Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(sdk))) != Environment.GetEnvironmentVariable("READY_STEAM_SDK_SHA256")) return 2;
            string client = Path.Combine(root, nint.Size == 8 ? "steamclient64.dll" : "steamclient.dll");
            using var admission = NativeSteamAbi.AdmitProvider(root);
            phase = "private_registry";
            bool bootstrapDiscovery = Environment.GetEnvironmentVariable("READY_STEAM_BOOTSTRAP_SHA256") is { };
            if (bootstrapDiscovery && externalBootstrap)
            {
                string bootstrap = Path.Combine(root, "ReadySteamBootstrap.dll");
                var location = new System.Text.StringBuilder(32768); nint attachment = GetModuleHandleW("ReadySteamBootstrap.dll");
                bool loaded = attachment != 0 && GetModuleFileNameW(attachment, location, (uint)location.Capacity) != 0
                    && Path.GetFullPath(location.ToString()).Equals(bootstrap, StringComparison.OrdinalIgnoreCase)
                    && Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(bootstrap))) == Environment.GetEnvironmentVariable("READY_STEAM_BOOTSTRAP_SHA256");
                using var mapped = Registry.CurrentUser.OpenSubKey(@"Software\Valve\Steam\ActiveProcess", false);
                bool bound = mapped?.GetValue("pid") is int pid && unchecked((uint)pid) == host
                    && mapped.GetValue("ActiveUser") is int account && unchecked((uint)account) == (uint)expected
                    && mapped.GetValue(nint.Size == 8 ? "SteamClientDll64" : "SteamClientDll") is string path && Path.GetFullPath(path).Equals(client, StringComparison.OrdinalIgnoreCase);
                Program.Event(output, new { stage = "native_sdk_bootstrap", attached = loaded && bound, externalBootstrap = true, providerPreloaded = false, credentialsRead = false });
                if (!loaded || !bound) return 4;
            }
            else if (bootstrapDiscovery)
            {
                string bootstrap = Path.Combine(root, "ReadySteamBootstrap.dll");
                if (Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(bootstrap))) != Environment.GetEnvironmentVariable("READY_STEAM_BOOTSTRAP_SHA256")) return 2;
                nint attachment = LoadLibraryExW(bootstrap, 0, 0x900);
                if (attachment == 0) throw new InvalidDataException("bootstrap_load_failed");
                var prepare = Marshal.GetDelegateForFunctionPointer<PrepareDiscovery>(NativeLibrary.GetExport(attachment, "ReadySteamPrepare"));
                var request = new BootstrapRequest { Magic = BootstrapProtocol.Magic, Bytes = (uint)Marshal.SizeOf<BootstrapRequest>(), Target = (uint)Environment.ProcessId, Host = host, App = app, SteamID = expected };
                uint result = prepare(ref request); request = default;
                Program.Event(output, new { stage = "native_sdk_bootstrap", attached = result == 1, result, credentialsRead = false, providerPreloaded = false });
                if (result != 1) return 4;
            }
            else PrivateSteamRegistry.Configure(root, client, host);
            phase = "sdk_load";
            bool nativeDiscovery = bootstrapDiscovery || WineBoundary.Selected;
            nint provider = nativeDiscovery ? 0 : LoadLibraryExW(client, 0, 0x900);
            nint api = nativeDiscovery || provider != 0 ? LoadLibraryExW(sdk, 0, 0x900) : 0;
            if (api == 0) { Program.Event(output, new { stage = "native_sdk_peer", phase, initialized = false, nativeCode = Marshal.GetLastPInvokeError() }); return 4; }
            T Export<T>(string name) where T : Delegate => Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(api, name));
            phase = "sdk_initialize";
            byte[] errorBytes = new byte[1024]; int? initResult = null; bool? legacyInitResult = null; string initApi;
            if (NativeLibrary.TryGetExport(api, "SteamInternal_SteamAPI_Init", out var init))
            {
                initApi = "SteamInternal_SteamAPI_Init";
                var pin = GCHandle.Alloc(errorBytes, GCHandleType.Pinned);
                try { initResult = Marshal.GetDelegateForFunctionPointer<InitializeEx>(init)(0, pin.AddrOfPinnedObject()); }
                finally { pin.Free(); }
            }
            else
            {
                initApi = "SteamAPI_Init";
                legacyInitResult = Export<Initialize>(initApi)() != 0;
            }
            string errorText = System.Text.Encoding.UTF8.GetString(errorBytes).Split('\0')[0];
            string[] known = ["ConnectToGlobalUser failed", "Cannot create IPC pipe", "No appID found", "Can't determine AppID", "not running", "not subscribed", "not own", "Failed to load"];
            string[] reasons = known.Where(value => errorText.Contains(value, StringComparison.OrdinalIgnoreCase)).ToArray();
            errorText = ""; CryptographicOperations.ZeroMemory(errorBytes);
            bool initialized = initResult == 0 || legacyInitResult == true;
            if (nativeDiscovery) provider = GetModuleHandleW(Path.GetFileName(client));
            var providerPath = new System.Text.StringBuilder(32768);
            bool providerMatches = provider != 0 && GetModuleFileNameW(provider, providerPath, (uint)providerPath.Capacity) != 0
                && Path.GetFullPath(providerPath.ToString()).Equals(client, StringComparison.OrdinalIgnoreCase);
            // Preserve genuine failed-init/discovery diagnostics and retry policy.
            // A successful SDK must additionally resolve the complete pinned set.
            if (initialized) providerMatches = providerMatches && admission.MatchesLoadedModules(provider);
            else admission.ValidateStableFiles();
            bool running = Export<Initialize>("SteamAPI_IsSteamRunning")() != 0;
            T Provider<T>(string name) where T : Delegate => Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(provider, name));
            int connection = providerMatches ? Provider<CreatePipe>("Steam_CreateSteamPipe")() : 0, connected = connection > 0 ? Provider<ConnectUser>("Steam_ConnectToGlobalUser")(connection) : 0;
            if (connected > 0) Provider<ReleaseUser>("Steam_ReleaseUser")(connection, connected);
            bool pipeClosed = connection <= 0 || Provider<ReleasePipe>("Steam_BReleaseSteamPipe")(connection) != 0;
            bool logged = false, identity = false, subscribed = false, appMatches = false;
            try
            {
                if (initialized && providerMatches)
                {
                    phase="sdk_accessors";
                    bool Has(string name)=>NativeLibrary.TryGetExport(api,name,out _);
                    string userAccessor=NativeSdkInterfaces.User(Has)??throw new EntryPointNotFoundException();
                    string appsAccessor=NativeSdkInterfaces.Apps(Has)??throw new EntryPointNotFoundException();
                    string utilsAccessor=NativeSdkInterfaces.Utils(Has)??throw new EntryPointNotFoundException();
                    nint user = Export<Accessor>(userAccessor)(), apps = Export<Accessor>(appsAccessor)();
                    if (user != 0 && apps != 0)
                    {
                        Export<VoidCall>("SteamAPI_RunCallbacks")();
                        logged = Export<Logged>("SteamAPI_ISteamUser_BLoggedOn")(user) != 0;
                        identity = Export<Identity>("SteamAPI_ISteamUser_GetSteamID")(user) == expected;
                        subscribed = Export<Subscribed>("SteamAPI_ISteamApps_BIsSubscribedApp")(apps, app) != 0;
                        nint utils = Export<Accessor>(utilsAccessor)();
                        appMatches = utils != 0 && Export<AppIdentity>("SteamAPI_ISteamUtils_GetAppID")(utils) == app;
                    }
                }
                Program.Event(output, new { stage = "native_sdk_peer", initialized, initApi, initResult, legacyInitResult, reasons, running, factoryPipeCreated = connection > 0, factoryConnected = connected > 0, pipeClosed,
                    bootstrapDiscovery, providerPreloaded = !nativeDiscovery, providerMatches,
                    loggedOn = logged, identityMatchesExpected = identity,
                    publicAppSubscribed = subscribed, appMatches, privateRegistry = true, privateNamespace = true, credentialsRead = false, desktopSteamContacted = false });
                return initialized && providerMatches && logged && identity && subscribed && appMatches ? 0 : 4;
            }
            finally { if (initialized) Export<VoidCall>("SteamAPI_Shutdown")(); }
        }
        catch (Exception error)
        { Program.Event(output, new { stage = "native_sdk_peer_failure", phase, error = error.GetType().Name, nativeCode = error.HResult & 0xffff }); return 4; }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern nint LoadLibraryExW(string path, nint file, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern nint GetModuleHandleW(string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern uint GetModuleFileNameW(nint module, System.Text.StringBuilder path, uint capacity);
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("advapi32.dll")] private static extern bool OpenProcessToken(nint process, uint access, out SafeFileHandle token);
    [DllImport("advapi32.dll")] private static extern bool GetTokenInformation(SafeFileHandle token, int type, out int value, uint size, out uint needed);
}

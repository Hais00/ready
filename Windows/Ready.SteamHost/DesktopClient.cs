// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Ready.SteamHost;

// Explicit native desktop connection. Public flat SDK calls target the genuine
// installed client; no token login, saved credentials, or global user creation.
internal static class DesktopClient
{
    internal sealed record Binding(string Client, string Api, Dictionary<string, string> Files, uint[] Apps);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate nint Factory(nint version, nint result);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int CreatePipe();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int ConnectUser(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void ReleaseUser(int pipe, int user);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte ReleasePipe(int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte LoggedOn(int user, int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate nint Interface(nint self, int user, int pipe, nint version);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate ulong Identity(nint self);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte Subscribed(nint self, uint app);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate uint InstallDirectory(nint self, uint app, nint path, uint bytes);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate nint Persona(nint self);
    internal static async Task<int> Observe(TextWriter output, bool persistent = false)
    {
        Binding binding;
        try
        {
            string text = await Task.Run(() =>
            {
                var value = new StringBuilder(); int next;
                while ((next = Console.In.Read()) is >= 0 && next != '\n')
                { if (value.Length >= 65536) throw new InvalidDataException(); value.Append((char)next); }
                if (!persistent && next == '\n' && Console.In.Read() != -1) throw new InvalidDataException();
                return value.ToString();
            }).WaitAsync(TimeSpan.FromSeconds(3));
            binding = JsonSerializer.Deserialize<Binding>(text) ?? throw new InvalidDataException();
            if (binding.Files.Count is < 4 or > 4 || binding.Apps.Length > 32 || binding.Apps.Any(a => a is 0 or >= int.MaxValue)) throw new InvalidDataException();
            foreach (var file in binding.Files)
                if (!Path.IsPathFullyQualified(file.Key) || (File.GetAttributes(file.Key) & FileAttributes.ReparsePoint) != 0
                    || Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(file.Key))).ToLowerInvariant() != file.Value) throw new InvalidDataException();
            if (!binding.Files.ContainsKey(binding.Client) || !binding.Files.ContainsKey(binding.Api)) throw new InvalidDataException();
        }
        catch (Exception) { Program.Event(output, new { stage = "desktop_rejected", code = "binding_invalid", valveLoaded = false }); return 2; }
        return Run(binding, output, persistent);
    }
    private static int Run(Binding binding, TextWriter output, bool persistent)
    {
        if (RuntimeInformation.ProcessArchitecture is not (Architecture.X64 or Architecture.X86)) return 2;
        var holds = new List<FileStream>(); nint module, api;
        try
        {
            foreach (var file in binding.Files)
            {
                var handle = new FileStream(file.Key, FileMode.Open, FileAccess.Read, FileShare.Read); holds.Add(handle);
                if (Convert.ToHexString(SHA256.HashData(handle)).ToLowerInvariant() != file.Value) throw new InvalidDataException("desktop_image_changed");
            }
            module = LoadLibraryExW(binding.Client, 0, 0x900);
            api = module == 0 ? 0 : LoadLibraryExW(binding.Api, 0, 0x900);
        }
        finally { foreach (var file in holds) file.Dispose(); }
        if (module == 0 || api == 0) { Program.Event(output, new { stage = "desktop_load_failed", code = Marshal.GetLastPInvokeError() }); return 4; }
        bool matched = binding.Files.Keys.All(path =>
        {
            nint loaded = GetModuleHandleW(Path.GetFileName(path)); var actual = new StringBuilder(32768);
            return loaded != 0 && GetModuleFileNameW(loaded, actual, (uint)actual.Capacity) != 0
                && Path.GetFullPath(actual.ToString()).Equals(Path.GetFullPath(path), StringComparison.OrdinalIgnoreCase);
        });
        Program.Event(output, new { stage = "desktop_loaded", matchedModules = matched }); if (!matched) return 4;
        T Export<T>(nint dll, string name) where T : Delegate => Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(dll, name));
        var factory = Export<Factory>(module, "CreateInterface");
        nint Version(string value, Func<nint, nint> call)
        { nint text = Marshal.StringToCoTaskMemUTF8(value); try { return call(text); } finally { Marshal.FreeCoTaskMem(text); } }
        nint client = Version("SteamClient023", version => factory(version, 0));
        if (client == 0) return 4;
        int pipe = Export<CreatePipe>(module, "Steam_CreateSteamPipe")();
        int user = pipe > 0 ? Export<ConnectUser>(module, "Steam_ConnectToGlobalUser")(pipe) : 0;
        try
        {
            if (user <= 0) { Program.Event(output, new { stage = "desktop_session", connected = false, online = false, globalUserCreated = false }); return 0; }
            var getUser = Export<Interface>(api, "SteamAPI_ISteamClient_GetISteamUser");
            var getApps = Export<Interface>(api, "SteamAPI_ISteamClient_GetISteamApps");
            nint currentUser = Version("SteamUser023", version => getUser(client, user, pipe, version));
            nint apps = Version("STEAMAPPS_INTERFACE_VERSION009", version => getApps(client, user, pipe, version));
            nint friends = Version("SteamFriends017", version => Export<Interface>(api, "SteamAPI_ISteamClient_GetISteamFriends")(client, user, pipe, version));
            if (currentUser == 0 || apps == 0) return 4;
            var logged = Export<LoggedOn>(module, "Steam_BLoggedOn");
            var identity = Export<Identity>(api, "SteamAPI_ISteamUser_GetSteamID");
            var subscribed = Export<Subscribed>(api, "SteamAPI_ISteamApps_BIsSubscribedApp");
            var install = Export<InstallDirectory>(api, "SteamAPI_ISteamApps_GetAppInstallDir");
            var close = persistent ? Task.Run(() => Console.In.Read()) : null;
            do
            {
                bool online = logged(user, pipe) != 0; ulong id = identity(currentUser);
                string displayName = "";
                if (friends != 0)
                {
                    nint name = Export<Persona>(api, "SteamAPI_ISteamFriends_GetPersonaName")(friends);
                    if (name != 0)
                    { var bytes = new List<byte>(); for (int i = 0; i < 512; i++) { byte b = Marshal.ReadByte(name, i); if (b == 0) break; bytes.Add(b); } displayName = new string(Encoding.UTF8.GetString(bytes.ToArray()).Where(c => !char.IsControl(c)).ToArray()); }
                }
                bool valid = id >> 56 == 1 && (id >> 52 & 15) == 1 && (id >> 32 & 0xfffff) == 1 && (uint)id != 0;
                var results = new List<object>();
                foreach (uint app in binding.Apps)
                {
                    byte[] bytes = new byte[32768]; uint length;
                    var pin = GCHandle.Alloc(bytes, GCHandleType.Pinned);
                    try { length = install(apps, app, pin.AddrOfPinnedObject(), (uint)bytes.Length); } finally { pin.Free(); }
                    int end = Array.IndexOf(bytes, (byte)0);
                    string? directory = length > 0 && length < bytes.Length && end >= 0 ? Encoding.UTF8.GetString(bytes, 0, end) : null;
                    results.Add(new { appID = app, subscribed = online && valid && subscribed(apps, app) != 0, installDirectory = directory });
                }
                Program.Event(output, new { stage = "desktop_session", connected = true, online, identityValid = valid, steamID = id.ToString(System.Globalization.CultureInfo.InvariantCulture), displayName,
                    applications = results, globalUserCreated = false, credentialsRead = false, authenticationAttempted = false, gameLaunchAttempted = false });
                if (close is null || close.Wait(500)) break;
            }
            while (true);
            return 0;
        }
        finally
        {
            if (user > 0) Export<ReleaseUser>(module, "Steam_ReleaseUser")(pipe, user);
            bool closed = pipe <= 0 || Export<ReleasePipe>(module, "Steam_BReleaseSteamPipe")(pipe) != 0;
            Program.Event(output, new { stage = "desktop_released", pipeClosed = closed, moduleRetainedUntilProcessExit = true });
        }
    }
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern nint LoadLibraryExW(string path, nint file, uint flags);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern nint GetModuleHandleW(string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern uint GetModuleFileNameW(nint module, StringBuilder name, uint size);
}

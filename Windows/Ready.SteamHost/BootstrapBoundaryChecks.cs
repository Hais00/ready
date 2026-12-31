// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;
using Ready.SteamBootstrap;

namespace Ready.SteamHost;

internal static class BootstrapBoundaryChecks
{
    [UnmanagedFunctionPointer(CallingConvention.StdCall)] private delegate uint Prepare(ref BootstrapRequest request);
    [UnmanagedFunctionPointer(CallingConvention.StdCall)] private delegate uint Observe(nint argument);
    internal static int Run(string library, string report)
    {
        string key = @"Software\Ready\BootstrapBoundary\" + Guid.NewGuid().ToString("N");
        string sentinel = Guid.NewGuid().ToString("N");
        if (!OperatingSystem.IsWindows() || !OpenProcessToken(GetCurrentProcess(), 8, out var token)) return 2;
        using (token) if (!GetTokenInformation(token, 29, out int lowbox, 4, out _) || lowbox != 0) return 2;
        try
        {
            using (var own = Registry.CurrentUser.CreateSubKey(key, true)) own.SetValue("sentinel", sentinel);
            string hash = Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(library)));
            nint module = LoadLibraryExW(Path.GetFullPath(library), 0, 0x900);
            if (module == 0) return 2;
            var prepare = Marshal.GetDelegateForFunctionPointer<Prepare>(NativeLibrary.GetExport(module, "ReadySteamPrepare"));
            var observe = Marshal.GetDelegateForFunctionPointer<Observe>(NativeLibrary.GetExport(module, "ReadySteamObserve"));
            uint before = observe(0);
            var request = new BootstrapRequest { Magic = BootstrapProtocol.Magic, Bytes = (uint)Marshal.SizeOf<BootstrapRequest>(),
                Target = (uint)Environment.ProcessId, Host = (uint)Environment.ProcessId + 4, App = 480, SteamID = 76561198000000001 };
            uint result = prepare(ref request);
            uint after = observe(0);
            using var verify = Registry.CurrentUser.OpenSubKey(key, false);
            bool unchanged = verify?.GetValue("sentinel") as string == sentinel;
            bool passed = result == 0 && before == 0 && after == 0 && unchanged;
            Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(report))!);
            File.WriteAllText(report, JsonSerializer.Serialize(new { passed, architecture = RuntimeInformation.ProcessArchitecture.ToString(), bootstrapSHA256 = hash,
                refusedOutsideAppContainer = result == 0, observationRefusedBeforePreparation = before == 0, observationRefusedAfterRejectedPreparation = after == 0,
                ownOriginalRegistrySentinelPreserved = unchanged, realAccountUsed = false, steamClientCreated = false,
                scope = "Actual NativeAOT export rejects a normal-user process; only this test's own nonce registry key is read/written. No Steam account, Valve module or game." }, new JsonSerializerOptions { WriteIndented = true }));
            return passed ? 0 : 1;
        }
        finally { Registry.CurrentUser.DeleteSubKeyTree(key, false); }
    }
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("advapi32.dll")] private static extern bool OpenProcessToken(nint process, uint access, out SafeFileHandle token);
    [DllImport("advapi32.dll")] private static extern bool GetTokenInformation(SafeFileHandle token, int type, out int value, uint bytes, out uint needed);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] private static extern nint LoadLibraryExW(string path, nint file, uint flags);
}

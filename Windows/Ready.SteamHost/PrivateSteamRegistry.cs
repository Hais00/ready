// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using Microsoft.Win32;
using Microsoft.Win32.SafeHandles;

namespace Ready.SteamHost;

// Per-process HKCU mapping to this AppContainer's own hive. The user's original
// Steam registration is never opened, changed or used as a fallback.
internal static class PrivateSteamRegistry
{
    private static RegistryKey? rootKey;
    private static RegistryKey Root()
    {
        if (rootKey is not null) return rootKey;
        if (WineBoundary.Selected) return rootKey = WineBoundary.PrefixRoot();
        if (Environment.GetEnvironmentVariable("READY_STEAM_PRIVATE_REGISTRY") is { } selected)
        {
            const string prefix = @"Software\Ready\NativeHostResearch\";
            if (!selected.StartsWith(prefix, StringComparison.Ordinal) || !Guid.TryParseExact(selected[prefix.Length..], "N", out _)) throw new InvalidDataException("private_registry_selector_invalid");
            return rootKey = Registry.CurrentUser.OpenSubKey(selected, true) ?? throw new InvalidDataException("private_registry_missing");
        }
        int result = GetAppContainerRegistryLocation(0x2001f, out var registry);
        if (result < 0) Marshal.ThrowExceptionForHR(result);
        return rootKey = RegistryKey.FromHandle(registry);
    }
    internal static bool ActiveUserMatches(ulong steamID)
    {
        using (var active = Root().OpenSubKey(@"Software\Valve\Steam\ActiveProcess", false))
        {
            return active?.GetValue("ActiveUser") is int value && unchecked((uint)value) == (uint)steamID;
        }
    }
    internal static void Attach()
    {
        if (WineBoundary.Selected) { _ = Root(); return; }
        if (RegOverridePredefKey(new nint(unchecked((int)0x80000001)), Root().Handle.DangerousGetHandle()) != 0) throw new InvalidOperationException("private_registry_unavailable");
    }
    internal static void Configure(string root, string client, uint host)
    {
        var key = Root();
        // DLL bytes are shared/versioned centrally, but Steam's writable client
        // state belongs to this game/profile prefix. Never make the provider
        // directory writable to accommodate caches.
        string stateRoot = WineBoundary.Selected ? @"C:\ReadySteam" : root;
        if (WineBoundary.Selected) Directory.CreateDirectory(stateRoot);
        {
            using (var steam = key.CreateSubKey(@"Software\Valve\Steam", true)) steam.SetValue("SteamPath", stateRoot.Replace('\\', '/'), RegistryValueKind.String);
            using (var active = key.CreateSubKey(@"Software\Valve\Steam\ActiveProcess", true))
            {
                active.SetValue(nint.Size == 8 ? "SteamClientDll64" : "SteamClientDll", client, RegistryValueKind.String);
                active.SetValue("pid", unchecked((int)host), RegistryValueKind.DWord);
            }
            Attach();
        }
    }
    [DllImport("userenv.dll")] private static extern int GetAppContainerRegistryLocation(uint access, out SafeRegistryHandle key);
    [DllImport("advapi32.dll")] private static extern int RegOverridePredefKey(nint key, nint replacement);
}

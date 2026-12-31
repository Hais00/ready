// SPDX-License-Identifier: GPL-3.0-only
using System.Diagnostics;

namespace Ready.SteamHost;

// Read-only acceptance helper matching the target module architecture. The
// parent admits only its live job member; creation time rejects PID recycling.
internal static class DesktopGameModules
{
    internal static int Run(int pid, long start, TextWriter output)
    {
        using var process = Process.GetProcessById(pid);
        if (process.StartTime.ToUniversalTime().Ticks != start) return 2;
        var names = process.Modules.Cast<ProcessModule>().Select(m => m.ModuleName).ToHashSet(StringComparer.OrdinalIgnoreCase);
        Program.Event(output, new { stage = "desktop_game_modules", creationTimeMatches = true,
            steamApiLoaded = names.Contains("steam_api64.dll") || names.Contains("steam_api.dll"), steamClientLoaded = names.Contains("steamclient64.dll") || names.Contains("steamclient.dll") });
        return 0;
    }
}

// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;

namespace Ready.SteamBootstrap;

// Public discovery metadata only. This request is not an ownership credential.
internal static class BootstrapProtocol
{
    internal const ulong Magic = 0x3150414d54534452; // RDSTMAP1
    internal const uint ObservedReady = 255;
}

[StructLayout(LayoutKind.Sequential, Pack = 8, Size = 32)]
internal struct BootstrapRequest
{
    internal ulong Magic;
    internal uint Bytes, Target, Host, App;
    internal ulong SteamID;
}

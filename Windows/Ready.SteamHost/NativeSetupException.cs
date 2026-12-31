// SPDX-License-Identifier: GPL-3.0-only
namespace Ready.SteamHost;

// App-defined CUSTOMER HRESULTs. These encode only fixed failure kind and an
// ABI slot, never an address, token, identity, account name or exception text.
internal sealed class NativeSetupException : Exception
{
    private const uint Prefix = 0xA0520000;
    private NativeSetupException(uint code) { HResult = unchecked((int)(Prefix | code)); }
    internal static NativeSetupException TableMismatch(int slot) => new(0x100u | Slot(slot));
    internal static NativeSetupException MethodMismatch(int slot) => new(0x200u | Slot(slot));
    internal static NativeSetupException CachedBooleanInvalid() => new(0x301u);
    internal static NativeSetupException CachedSelectionFailed() => new(0x302u);
    internal static NativeSetupException CachedUnavailableForReuse() => new(0x303u);
    internal static NativeSetupException CachedModeUnknown() => new(0x304u);
    private static uint Slot(int value) => value is >= 0 and <= 255 ? (uint)value : 255u;
}

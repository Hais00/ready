// SPDX-License-Identifier: GPL-3.0-only
using System.Buffers.Binary;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;

namespace Ready.SteamHost;

// Explicit read-only developer observation in this worker's own address space.
// Exact primary/secondary vtables identify the object; no identity, token,
// license bytes, addresses or heap contents enter the event channel.
internal static class NativeLicenseState
{
    [StructLayout(LayoutKind.Explicit, Size = 48)] private struct Region
    {
        [FieldOffset(0)] public ulong Base;
        [FieldOffset(24)] public ulong Bytes;
        [FieldOffset(32)] public uint State;
        [FieldOffset(36)] public uint Protect;
        [FieldOffset(40)] public uint Type;
    }
    internal static void Observe(nint module, JsonElement? descriptor, TextWriter output)
    {
        if (nint.Size != 8 || descriptor is not { } spec) return;
        ulong Value(string key) => ulong.Parse(spec.GetProperty(key).GetString()![2..], NumberStyles.HexNumber, CultureInfo.InvariantCulture);
        ulong primary = unchecked((ulong)module) + Value("primaryVtableRVA"), secondary = unchecked((ulong)module) + Value("secondaryVtableRVA");
        uint adjustment = spec.GetProperty("secondaryOffset").GetUInt32();
        byte[] buffer = new byte[65536], header = new byte[0x2420]; int objects = 0; long scanned = 0; List<object> observations = [];
        var watch = Stopwatch.StartNew(); nint process = GetCurrentProcess();
        try
        {
            for (ulong address = 65536; address < 0x00007fffffff0000 && watch.Elapsed < TimeSpan.FromSeconds(3) && scanned < 256L * 1024 * 1024;)
            {
                if (VirtualQueryEx(process, (nint)address, out var region, 48) == 0 || region.Bytes == 0 || region.Base + region.Bytes <= address) break;
                ulong end = region.Base + region.Bytes;
                if (region.State == 0x1000 && region.Type == 0x20000 && (region.Protect & 0x100) == 0 && (region.Protect & 0xff) is 4 or 8 or 0x40)
                    for (ulong at = region.Base; at < end && watch.Elapsed < TimeSpan.FromSeconds(3) && scanned < 256L * 1024 * 1024; at += (ulong)buffer.Length)
                    {
                        nuint length = (nuint)Math.Min((ulong)buffer.Length, end - at);
                        if (!ReadProcessMemory(process, (nint)at, buffer, length, out nuint read)) continue;
                        scanned += (long)read;
                        for (int i = 0; i + 8 <= (int)read; i += 8)
                        {
                            if (BinaryPrimitives.ReadUInt64LittleEndian(buffer.AsSpan(i)) != secondary || at + (ulong)i < adjustment) continue;
                            ulong candidate = at + (ulong)i - adjustment;
                            if (!ReadProcessMemory(process, (nint)candidate, header, (nuint)header.Length, out nuint bytes) || bytes != (nuint)header.Length || BinaryPrimitives.ReadUInt64LittleEndian(header) != primary) continue;
                            int first = BinaryPrimitives.ReadInt32LittleEndian(header.AsSpan(0x23f0)), second = BinaryPrimitives.ReadInt32LittleEndian(header.AsSpan(0x2414));
                            observations.Add(new { field23f0 = first is >= 0 and <= 20000 ? (int?)first : null, field2414 = second is >= 0 and <= 20000 ? (int?)second : null });
                            objects++;
                        }
                        CryptographicOperations.ZeroMemory(buffer); CryptographicOperations.ZeroMemory(header);
                    }
                address = end;
            }
            Program.Event(output, new { stage = "native_license_state", readOnly = true, exactObjectMatches = objects, observations, scanMilliseconds = watch.ElapsedMilliseconds,
                bytesScanned = scanned, heapContentsPublished = false, memoryChanged = false });
        }
        finally { CryptographicOperations.ZeroMemory(buffer); CryptographicOperations.ZeroMemory(header); }
    }
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("kernel32.dll")] private static extern nuint VirtualQueryEx(nint process, nint address, out Region region, nuint bytes);
    [DllImport("kernel32.dll")] private static extern bool ReadProcessMemory(nint process, nint address, [Out] byte[] output, nuint bytes, out nuint read);
}

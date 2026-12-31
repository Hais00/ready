// SPDX-License-Identifier: GPL-3.0-only
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace Ready.SteamHost;

// File hashes gate loading; exact relocated vtable/function addresses gate each
// selected call. The static map belongs only to these pinned external images.
internal sealed class NativeSteamAbi(NativeProviderAdmission proof, nint module, TextWriter output)
{
    private static readonly JsonDocument[] Maps = new[] { "steam-probe-abi.json", "steam-client-abi.json" }.Select(name => JsonDocument.Parse(
        typeof(NativeSteamAbi).Assembly.GetManifestResourceStream("Ready.SteamHost." + name) ?? throw new InvalidDataException("native_abi_resource_missing"))).ToArray();
    internal static NativeProviderAdmission AdmitProvider(string root) => NativeProviderAdmission.Open(root, Maps, nint.Size * 8);
    private readonly JsonElement image = proof.ImageForLoadedModule(module);
    internal JsonElement? DiagnosticUser => image.TryGetProperty("diagnosticUser", out var value) ? value : null;

    internal T Bind<T>(nint instance, string type, int slot) where T : Delegate
    {
        var table = image.GetProperty("tables").EnumerateArray().Single(t => t.GetProperty("class").GetString() == type);
        var method = table.GetProperty("methods").EnumerateArray().Single(m => m.GetProperty("slot").GetInt32() == slot);
        static int Rva(JsonElement value) => int.Parse(value.GetString()![2..], NumberStyles.HexNumber, CultureInfo.InvariantCulture);
        bool tableMatches = instance != 0 && Marshal.ReadIntPtr(instance) == module + Rva(table.GetProperty("vtableRVA"));
        nint target = tableMatches ? Marshal.ReadIntPtr(Marshal.ReadIntPtr(instance), slot * nint.Size) : 0;
        bool methodMatches = tableMatches && target == module + Rva(method.GetProperty("RVA"));
        Program.Event(output, new { stage = "abi_binding", type, slot, tableMatches, methodMatches });
        if (!tableMatches) throw NativeSetupException.TableMismatch(slot);
        if (!methodMatches) throw NativeSetupException.MethodMismatch(slot);
        return Marshal.GetDelegateForFunctionPointer<T>(target);
    }
}

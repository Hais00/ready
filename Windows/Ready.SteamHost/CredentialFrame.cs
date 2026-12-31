// SPDX-License-Identifier: GPL-3.0-only
using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

namespace Ready.SteamHost;

// Owns only Ready's private mutable input buffers. Valve may keep its own copies.
internal sealed class NativeCredential(byte[] account, byte[] token, ulong steamID, uint appID) : IDisposable
{
    internal byte[] Account { get; } = account;
    internal byte[] Token { get; } = token;
    internal ulong SteamID { get; } = steamID;
    internal uint AppID { get; } = appID;
    public void Dispose()
    {
        CryptographicOperations.ZeroMemory(Account);
        CryptographicOperations.ZeroMemory(Token);
    }
    internal bool OwnedBuffersCleared => Account.All(b => b == 0) && Token.All(b => b == 0);
    public override string ToString() => "[private Steam credential]";
}

// RDYAUTH1 is framing, not writer/ticket authentication. Complete EOF precedes
// any genuine DLL load. The trusted caller must separately authorize the game.
internal static class CredentialFrame
{
    public static async Task<int> Check()
    {
        using var credential = await Receive(Console.Out);
        return credential is null ? 2 : 0;
    }

    internal static async Task<NativeCredential?> Receive(TextWriter output)
    {
        if (GetFileType(GetStdHandle(-10)) != 3)
        {
            Program.Event(output, new { stage = "credential", accepted = false, code = "pipe_required", valveLoaded = false });
            return null;
        }
        using var budget = new CancellationTokenSource(TimeSpan.FromSeconds(3));
        var input = Console.OpenStandardInput();
        Task<NativeCredential?> read = Read(input, budget.Token);
        try
        {
            var value = await read.WaitAsync(budget.Token);
            Program.Event(output, new { stage = "credential", accepted = value is not null,
                code = value is not null ? "parsed" : "invalid_frame", valveLoaded = false, authenticationAttempted = false });
            return value;
        }
        catch (OperationCanceledException)
        {
            Program.Event(output, new { stage = "credential", accepted = false, code = "timeout",
                valveLoaded = false, buffersQuiescent = read.IsCompleted });
            Environment.Exit(2); return null; // Pre-DLL hard stop if native pipe I/O cannot cancel.
        }
        finally { input.Dispose(); }
    }

    private static async Task<NativeCredential?> Read(Stream input, CancellationToken cancellation)
    {
        byte[] header = new byte[28], account = [], token = [], extra = new byte[1];
        try
        {
            await input.ReadExactlyAsync(header, cancellation);
            if (!header.AsSpan(0, 8).SequenceEqual("RDYAUTH1"u8)) return null;
            uint a = BinaryPrimitives.ReadUInt32BigEndian(header.AsSpan(8)), t = BinaryPrimitives.ReadUInt32BigEndian(header.AsSpan(12));
            ulong id = BinaryPrimitives.ReadUInt64BigEndian(header.AsSpan(16)); uint app = BinaryPrimitives.ReadUInt32BigEndian(header.AsSpan(24));
            if (a is < 1 or > 64 || t is < 1 or > 8192 || app is 0 or uint.MaxValue
                || id >> 56 != 1 || (id >> 52 & 15) != 1 || (id >> 32 & 0xfffff) != 1 || (uint)id == 0) return null;
            // Extra byte is an owned NUL terminator for native calls, never read from the wire.
            account = new byte[a + 1]; token = new byte[t + 1];
            await input.ReadExactlyAsync(account.AsMemory(0, (int)a), cancellation);
            await input.ReadExactlyAsync(token.AsMemory(0, (int)t), cancellation);
            for (int i = 0; i < a; i++)
                if (!(account[i] is >= (byte)'a' and <= (byte)'z' or >= (byte)'A' and <= (byte)'Z'
                    or >= (byte)'0' and <= (byte)'9' or (byte)'_')) return null;
            for (int i = 0; i < t; i++) if (token[i] is < 33 or > 126) return null;
            if (await input.ReadAsync(extra, cancellation) != 0) return null;
            var value = new NativeCredential(account, token, id, app);
            account = []; token = []; // Transfer only after validation and final EOF.
            return value;
        }
        catch (EndOfStreamException) { return null; }
        finally
        {
            CryptographicOperations.ZeroMemory(header); CryptographicOperations.ZeroMemory(account);
            CryptographicOperations.ZeroMemory(token); CryptographicOperations.ZeroMemory(extra);
        }
    }
    [DllImport("kernel32.dll")] private static extern nint GetStdHandle(int kind);
    [DllImport("kernel32.dll")] private static extern uint GetFileType(nint handle);
}

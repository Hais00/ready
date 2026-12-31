// SPDX-License-Identifier: GPL-3.0-only
using System.Buffers.Binary;
using System.IO.Pipes;

namespace Ready.SteamHost;

// Wine's named-pipe namespace belongs to the selected prefix. The additional
// unpredictable per-owner nonce prevents attaching a stale command endpoint.
// Commands contain no credential, never create a global user, and can only ask
// the existing native user to log on again with its retained genuine state.
internal sealed class NativeResidentControl : IDisposable
{
    private readonly CancellationTokenSource stop = new();
    private int requested;
    private static string Name()
    {
        if (!WineBoundary.Validate()) throw new InvalidDataException();
        return "ReadyResident-" + Environment.GetEnvironmentVariable("steam_master_ipc_name_override")
            + "-" + Environment.GetEnvironmentVariable("READY_STEAM_WINE_PREFIX_NONCE");
    }
    internal NativeResidentControl(ulong expected)
    {
        string name = Name();
        _ = Task.Run(async () => {
            while (!stop.IsCancellationRequested)
            {
                try
                {
                    using var server = new NamedPipeServerStream(name, PipeDirection.InOut, 1,
                        PipeTransmissionMode.Byte, PipeOptions.Asynchronous);
                    await server.WaitForConnectionAsync(stop.Token);
                    using var budget = CancellationTokenSource.CreateLinkedTokenSource(stop.Token);
                    budget.CancelAfter(5000);
                    byte[] bytes = new byte[12];
                    await server.ReadExactlyAsync(bytes, budget.Token);
                    int command = bytes.AsSpan(0,4).SequenceEqual("RDYR"u8) ? 1 : bytes.AsSpan(0,4).SequenceEqual("RDYP"u8) ? 2 : 0;
                    bool accepted = command != 0
                        && BinaryPrimitives.ReadUInt64BigEndian(bytes.AsSpan(4)) == expected;
                    Array.Clear(bytes);
                    if (accepted) Interlocked.Exchange(ref requested, command);
                    await server.WriteAsync(new byte[] { accepted ? (byte)1 : (byte)0 }, budget.Token);
                }
                catch (Exception error) when (error is IOException or OperationCanceledException or UnauthorizedAccessException)
                { if (!stop.IsCancellationRequested) await Task.Delay(100); }
            }
        });
    }
    internal bool TakeRequest() => Interlocked.Exchange(ref requested,0) != 0;
    internal int TakeCommand() => Interlocked.Exchange(ref requested,0);
    public void Dispose() { stop.Cancel(); }
    internal static async Task<int> Request(TextWriter output, bool park = false)
    {
        try
        {
            using var budget = new CancellationTokenSource(8000);
            byte[] bytes = new byte[12]; if (park) "RDYP"u8.CopyTo(bytes); else "RDYR"u8.CopyTo(bytes);
            await Console.OpenStandardInput().ReadExactlyAsync(bytes.AsMemory(4,8),budget.Token);
            using var client = new NamedPipeClientStream(".",Name(),PipeDirection.InOut,PipeOptions.Asynchronous);
            await client.ConnectAsync(budget.Token);
            await client.WriteAsync(bytes,budget.Token);Array.Clear(bytes);
            byte[] response = new byte[1]; await client.ReadExactlyAsync(response,budget.Token);
            bool accepted = response[0]==1;
            Program.Event(output,new{stage="resident_activation_requested",accepted,credentialsRead=false});
            return accepted?0:4;
        }
        catch(Exception error) when(error is IOException or OperationCanceledException or UnauthorizedAccessException)
        {Program.Event(output,new{stage="resident_activation_requested",accepted=false,credentialsRead=false});return 4;}
    }
}

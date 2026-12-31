// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;

namespace Ready.SteamHost;

internal static class NativeMessageLoop
{
    internal static Task<int> Run(Func<int> action, TextWriter? diagnostics = null)
    {
        var result = new TaskCompletionSource<int>(TaskCreationOptions.RunContinuationsAsynchronously);
        var thread = new Thread(() =>
        {
            int com = CoInitializeEx(0, 2);
            try {
                if(com<0)Marshal.ThrowExceptionForHR(com);
                if(diagnostics is not null)Program.Event(diagnostics,new{stage="message_loop_initialized",entered=true,nativeCode=com});
                result.TrySetResult(action());
            }
            catch(Exception error){if(diagnostics is not null)Program.ReportFailure(diagnostics,com<0?"apartment":"native_action",error);result.TrySetException(error);}
            finally
            {
                if (com >= 0)
                {
                    if (diagnostics is not null)
                        try { Program.Event(diagnostics, new { stage = "native_apartment_cleanup", entered = true }); }
                        catch (Exception error) when (error is IOException or ObjectDisposedException) { }
                    CoUninitialize();
                }
            }
        }) { Name = "Ready native Steam engine", IsBackground = true };
        // Main awaits the action's result. After that owned action has released
        // its user/pipes, apartment/native singleton cleanup must not retain the
        // dedicated worker beyond its process lifetime.
        thread.SetApartmentState(ApartmentState.STA); thread.Start(); return result.Task;
    }
    internal static bool Pump()
    {
        if (Marshal.SizeOf<Message>() != (nint.Size == 8 ? 48 : 32)) throw new InvalidDataException("native_message_layout");
        for (int i = 0; i < 64 && PeekMessageW(out var message, 0, 0, 0, 1); i++)
        {
            if (message.Kind == 0x12) return false;
            TranslateMessage(ref message); DispatchMessageW(ref message);
        }
        return true;
    }
    [StructLayout(LayoutKind.Sequential)] private struct Message
    { public nint Window; public uint Kind; public nuint WParam; public nint LParam; public uint Time; public int X, Y; public uint Private; }
    [DllImport("user32.dll")] private static extern bool PeekMessageW(out Message message, nint window, uint first, uint last, uint flags);
    [DllImport("user32.dll")] private static extern bool TranslateMessage(ref Message message);
    [DllImport("user32.dll")] private static extern nint DispatchMessageW(ref Message message);
    [DllImport("ole32.dll")] private static extern int CoInitializeEx(nint reserved, uint flags);
    [DllImport("ole32.dll")] private static extern void CoUninitialize();
}

// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using System.Text.Json;
using Microsoft.Win32.SafeHandles;

namespace Ready.SteamHost;

internal static class Program
{
    private static int failureReported;
    private static async Task<int> Main(string[] args)
    {
        string phase="entry";StreamWriter? startup=null;
        try
        {
            // Keep the flag on the real Windows process command line for
            // SteamStdLib, while parsing only our two host arguments below.
            // A distinct native-client logon instance must not replace macOS's
            // desktop session when a game or its SDK connects on this machine.
            if(args.Length==4 && args[0]is("--native-online-host" or "--wine-instance-policy-probe") && args[2]=="-private_ip_override")
            {
                var parts=args[3].Split('.');
                if(!WineBoundary.Selected || parts.Length!=4 || parts[0]!="10" || parts[1]!="253"
                    || !byte.TryParse(parts[2],out byte a) || !byte.TryParse(parts[3],out byte b)
                    || a is 0 or 255 || b is 0 or 255) return 2;
                args=args[..2];
            }
            if (args.Length == 3 && args[0] == "--bootstrap-boundary-check") return BootstrapBoundaryChecks.Run(args[1], args[2]);
            if (args.SequenceEqual(new[] { "--wine-lifeline-check" }))
            {
                nint life = WineBoundary.CaptureLifeline(); using var boundaryStatus = CaptureStatus();
                return WineBoundary.CheckLifeline(life,boundaryStatus);
            }
            if (args.Length==1 && args[0] is ("--wine-resident-reconnect" or "--wine-resident-park"))
            { using var controlStatus = CaptureStatus(); return await NativeResidentControl.Request(controlStatus,args[0]=="--wine-resident-park"); }
            if (args.Length==1 && args[0] is ("--wine-resident-control-check" or "--wine-resident-control-reject-check"))
            {
                using var controlStatus=CaptureStatus();
                using var control=new NativeResidentControl(76561197960265729UL);
                int code=await NativeResidentControl.Request(controlStatus);
                bool requested=control.TakeRequest(),reject=args[0]=="--wine-resident-control-reject-check";
                bool passed=reject ? code==4&&!requested : code==0&&requested;
                Event(controlStatus,new{stage="resident_control_check",passed,requested,credentialsRead=false,valveLoaded=false,gameLaunchAttempted=false});
                return passed?0:4;
            }
            if (args.SequenceEqual(new[] { "--parse-credential" })) return await CredentialFrame.Check();
            if (args.Length == 3 && args[0] == "--native-sdk-peer")
            { using var peerStatus = CaptureStatus(); return await NativeSdkPeer.Run(args[1], args[2], peerStatus); }
            if (args.Length == 3 && args[0] == "--desktop-game-modules")
            { using var modules = CaptureStatus(); return DesktopGameModules.Run(int.Parse(args[1]), long.Parse(args[2]), modules); }
            if (args.SequenceEqual(new[] { "--desktop-client-observe" }) || args.SequenceEqual(new[] { "--desktop-client-lease" }))
            { using var desktopStatus = CaptureStatus(); return await DesktopClient.Observe(desktopStatus, args[0] == "--desktop-client-lease"); }
            if (args.Length != 2 || args[0] is not ("--factory-probe" or "--wine-abi-probe" or "--wine-empty-cache-probe" or "--wine-instance-policy-probe" or "--ipc-host" or "--ipc-consumer" or "--authenticate-bounded" or "--authenticate-online-bounded" or "--native-online-host" or "--native-user-diagnostic")) return 2;
            phase="boundary";
            if (WineBoundary.Selected)
            {
                if (!WineBoundary.Validate() || args[0] is not ("--factory-probe" or "--wine-abi-probe" or "--wine-empty-cache-probe" or "--wine-instance-policy-probe" or "--ipc-consumer" or "--native-online-host")) return 2;
                phase="lifeline";
                if (args[0] == "--native-online-host") Environment.SetEnvironmentVariable("READY_STEAM_LIFELINE", WineBoundary.CaptureLifeline().ToString(System.Globalization.CultureInfo.InvariantCulture));
            }
            else
            {
            if (!OpenProcessToken(GetCurrentProcess(), 8, out var token)) return 2;
            using (token)
                if (!GetTokenInformation(token, 29, out int appContainer, 4, out _) || appContainer != 1
                    && !(Environment.GetEnvironmentVariable("READY_STEAM_PRIVATE_REGISTRY") is not null && args[0] is "--native-user-diagnostic" or "--ipc-consumer")) return 2;
            }
            phase="status";var status=CaptureStatus();startup=status;
            Event(status,new{stage="worker_starting",candidate=WineBoundary.CachedFirstCandidate,credentialsRead=false});
            phase="credential"; // Valve/native stdout and stderr cannot become trusted events.
            bool authentication = args[0] is "--authenticate-bounded" or "--authenticate-online-bounded" or "--native-online-host" or "--native-user-diagnostic";
            using var credential = authentication ? await CredentialFrame.Receive(status) : null;
            if (authentication && credential is null) return 2;
            phase="apartment";
            if (args[0] is "--native-online-host" or "--authenticate-online-bounded" or "--native-user-diagnostic" or "--wine-empty-cache-probe" or "--wine-instance-policy-probe")
                return await NativeMessageLoop.Run(() => FactoryProbe.Run(Path.GetFullPath(args[1]), status, args[0], credential), status);
            phase="factory";return FactoryProbe.Run(Path.GetFullPath(args[1]), status, args[0], credential);
        }
        catch (Exception error)
        {
            try { startup??=CaptureStatus();ReportFailure(startup,phase,error); }catch{}
            return 3; // Fixed diagnostics only; never exception/account/token text.
        }
        finally{startup?.Dispose();}
    }
    internal static void ReportFailure(TextWriter output,string phase,Exception error)
    {
        if(Interlocked.Exchange(ref failureReported,1)!=0)return;
        string kind=error switch{NativeSetupException=>"abi",COMException=>"com",PlatformNotSupportedException=>"unsupported",InvalidDataException=>"abi",IOException=>"io",_=>"other"};
        Event(output,new{stage="worker_setup_failure",phase,errorKind=kind,nativeCode=error.HResult});
    }
    private static StreamWriter CaptureStatus()
    {
        nint original = GetStdHandle(-11);
        if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), out var copy, 0, false, 2)) throw new IOException();
        var status = new StreamWriter(new FileStream(copy, FileAccess.Write, 4096, false), new System.Text.UTF8Encoding(false)) { AutoFlush = true };
        using var nul = CreateFileW("NUL", 0x40000000, 3, 0, 3, 0, 0);
        foreach (int kind in new[] { -11, -12 })
        {
            if (!DuplicateHandle(GetCurrentProcess(), nul.DangerousGetHandle(), GetCurrentProcess(), out var redirect, 0, false, 2)) throw new IOException();
            nint old = GetStdHandle(kind); if (!SetStdHandle(kind, redirect.DangerousGetHandle())) throw new IOException();
            redirect.SetHandleAsInvalid(); if (old != 0 && old != -1) CloseHandle(old);
        }
        return status;
    }
    internal static void Event(TextWriter output, object value) { try { output.WriteLine(JsonSerializer.Serialize(value)); output.Flush(); }
        catch (IOException) when (WineBoundary.Selected) { /* UI exited; independent game keeper still owns lifetime. */ } }
    [DllImport("kernel32.dll")] private static extern nint GetCurrentProcess();
    [DllImport("advapi32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool OpenProcessToken(nint process, uint access, out SafeFileHandle token);
    [DllImport("advapi32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool GetTokenInformation(SafeFileHandle token, int type, out int value, uint size, out uint needed);
    [DllImport("kernel32.dll")] private static extern nint GetStdHandle(int kind);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool SetStdHandle(int kind, nint handle);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool CloseHandle(nint handle);
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool DuplicateHandle(nint sourceProcess, nint source, nint targetProcess, out SafeFileHandle target, uint access, [MarshalAs(UnmanagedType.Bool)] bool inherit, uint options);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] private static extern SafeFileHandle CreateFileW(string path, uint access, uint share, nint security, uint creation, uint flags, nint template);
}

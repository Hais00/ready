// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;
using Microsoft.Win32;

namespace Ready.SteamHost;

// Prefix HKCU supplies discovery/configuration isolation, NOT an AppContainer.
// The macOS supervisor must impose the separately measured Seatbelt policy and
// hold the exact game/profile prefix lease. No desktop-registry fallback.
internal static class WineBoundary
{
    internal static bool CachedExplicitReuse => CachedFirstCandidate && Environment.GetEnvironmentVariable("READY_STEAM_WINE_CREDENTIAL_MODE")=="reuse";
    internal static bool CachedFreshCredential => CachedFirstCandidate && Environment.GetEnvironmentVariable("READY_STEAM_WINE_CREDENTIAL_MODE")=="fresh";
    internal static bool CachedFirstCandidate => Selected && Environment.GetEnvironmentVariable("READY_STEAM_WINE_LOGIN_POLICY")=="cached-first-candidate-v1";
    internal static bool Selected => Environment.GetEnvironmentVariable("READY_STEAM_WINE_BOUNDARY") == "session-seatbelt-v2";
    internal static bool Validate()
    {
        if (!Selected || Environment.GetEnvironmentVariable("READY_STEAM_PRIVATE_REGISTRY") is not null) return false;
        nint ntdll = GetModuleHandleW("ntdll.dll");
        return ntdll != 0 && NativeLibrary.TryGetExport(ntdll, "wine_get_version", out _)
            && Environment.GetEnvironmentVariable("steam_master_ipc_name_override") is { } ns
            && ns.StartsWith("ReadyNative-", StringComparison.Ordinal) && Guid.TryParseExact(ns[12..], "N", out _)
            && Environment.GetEnvironmentVariable("READY_STEAM_WINE_PREFIX_NONCE") is { } nonce && Guid.TryParseExact(nonce, "N", out _);
    }
    // Capture before Program redirects native stderr to NUL. Only the inherited
    // READ end is available to Valve/game; none can keep its own lifeline alive.
    internal static nint CaptureLifeline()
    {
        if (!Validate() || GetFileType(GetStdHandle(-12)) != 3) throw new InvalidDataException();
        // Wine initially imports Unix stderr with GENERIC_WRITE even when FD2
        // actually refers to the read end of our anonymous pipe. Import that
        // same inherited descriptor with explicit READ rights; duplicating the
        // standard handle would preserve the wrong Win32 access mask.
        int status=wine_server_fd_to_handle(2,0x80100000,0,out nint handle); // GENERIC_READ | SYNCHRONIZE
        if(status!=0 || handle==0 || handle==-1 || GetFileType(handle)!=3)throw new IOException();
        return handle;
    }
    [DllImport("ntdll.dll",CallingConvention=CallingConvention.Cdecl)] private static extern int wine_server_fd_to_handle(int fd,uint access,uint attributes,out nint handle);
    internal static int CheckLifeline(nint handle,TextWriter output)
    {
        bool closed=false;
        for (int i=0;i<20;i++) {closed|=LifelineClosed(handle);Thread.Sleep(10);}
        Program.Event(output,new {stage="wine_lifeline_observing",readableAndInitiallyAlive=!closed,credentialsRead=false,valveLoaded=false});
        if (closed) return 4;
        var watch=System.Diagnostics.Stopwatch.StartNew();
        while (watch.ElapsedMilliseconds<8000 && !LifelineClosed(handle)) Thread.Sleep(10);
        bool eof=LifelineClosed(handle);
        Program.Event(output,new {stage="wine_lifeline_end",parentEOFObserved=eof,credentialsRead=false,valveLoaded=false});
        return eof ? 0:4;
    }
    private static int lifetimeReadStarted,lifetimeEnded;
    internal static bool LifelineClosed(nint handle)
    {
        // Wine imports a Unix pipe as a Win32 pipe but PeekNamedPipe need not
        // support that imported transport. One blocking READ on a background
        // thread observes EOF without polling or confusing unsupported Peek with
        // a dead parent. It never reads credentials (different anonymous pipe).
        if (Interlocked.Exchange(ref lifetimeReadStarted,1)==0)
            new Thread(()=>{try { _ = ReadFile(handle,new byte[1],1,out _,0); } finally { Volatile.Write(ref lifetimeEnded,1); }}) {IsBackground=true,Name="Ready Wine lifetime"}.Start();
        return Volatile.Read(ref lifetimeEnded)!=0;
    }
    [DllImport("kernel32.dll",SetLastError=true)] [return:MarshalAs(UnmanagedType.Bool)] private static extern bool ReadFile(nint file,[Out]byte[] buffer,uint bytes,out uint read,nint overlapped);
    internal static RegistryKey PrefixRoot()
    {
        if (!Validate()) throw new InvalidDataException();
        // Fresh handle (never map HKCU onto itself with RegOverridePredefKey).
        return RegistryKey.OpenBaseKey(RegistryHive.CurrentUser, RegistryView.Default);
    }
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)] private static extern nint GetModuleHandleW(string name);
    [DllImport("kernel32.dll")] private static extern nint GetStdHandle(int kind);
    [DllImport("kernel32.dll")] private static extern uint GetFileType(nint handle);
}

// SPDX-License-Identifier: GPL-3.0-only
using System.Diagnostics;
using System.Runtime.InteropServices;

namespace Ready.SteamHost;

// Selected, pinned Windows member ABI. No direct EXE launch or ownership
// emulation: readiness needs the genuine engine's logged-on/identity/app results.
// This bounded candidate does not verify the caller's broker authorization.
internal static unsafe class NativeAuthentication
{
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte HasCached(nint self,nint account);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte SelectCached(nint self,nint account,byte opaqueFlag);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate nint GetUser(nint self, int user, int pipe);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate void SetInformation(nint self, nint account, nint password, byte remember);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate void SetToken(nint self, nint token, nint account);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate nint GetIdentity(nint self, ulong* output);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate nint GetApps(nint self, int user, int pipe, nint version);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte IsSubscribed(nint self, uint app);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte UpdateOwnership(nint self, uint app, byte force);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte RequestInfo(nint self, uint* apps, int count);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate int GetData(nint self, uint app, nint key, nint output, int bytes);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate void RunFrame(nint self);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate int SubscribedApps(nint self, uint* apps, int count, byte includeFree);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate byte ShutdownClient(nint self);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate int LogOn(int user, int pipe, ulong steamID);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate void LogOff(int user, int pipe);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)] private delegate byte LoggedOn(int user, int pipe);
    [StructLayout(LayoutKind.Sequential)] private struct GuardedIdentity { public ulong Before, Value, After; }
    internal readonly record struct Observation(bool Ready, bool Guards, int Callbacks, int Frees, bool Authenticated = false, bool ParentClosed = false);

    internal static void VerifyDisconnectedAbi(NativeSteamAbi abi,nint module,nint engine,nint client,int user,int pipe,TextWriter output)
    {
        nint mapped=abi.Bind<GetUser>(engine,"CSteamClient",8)(engine,user,pipe);
        _=abi.Bind<SetInformation>(mapped,"IClientUserMap",54);
        _=abi.Bind<SetToken>(mapped,"IClientUserMap",56);
        var identity=abi.Bind<GetIdentity>(mapped,"IClientUserMap",10);
        _=abi.Bind<UpdateOwnership>(mapped,"IClientUserMap",69);
        _=abi.Bind<IsSubscribed>(mapped,"IClientUserMap",181);
        _=abi.Bind<SubscribedApps>(mapped,"IClientUserMap",182);
        nint version=Marshal.StringToCoTaskMemUTF8("STEAMAPPS_INTERFACE_VERSION009"),apps;
        try {apps=abi.Bind<GetApps>(client,"CAdapterSteamClient023",15)(client,user,pipe,version);}finally{Marshal.FreeCoTaskMem(version);}
        _=abi.Bind<IsSubscribed>(apps,"CAdapterSteamApps009",6);
        nint info=abi.Bind<GetUser>(engine,"CSteamClient",17)(engine,user,pipe);
        _=abi.Bind<RequestInfo>(info,"IClientAppsMap",7);_=abi.Bind<GetData>(info,"IClientAppsMap",0);
        var run=abi.Bind<RunFrame>(engine,"CSteamClient",19);run(engine);
        var value=new GuardedIdentity{Before=0x1248124812481248,After=0x8765876587658765};
        nint returned=identity(mapped,&value.Value);
        bool guards=returned==(nint)(&value.Value)&&value.Before==0x1248124812481248&&value.After==0x8765876587658765;
        Program.Event(output,new{stage="disconnected_abi_verified",identityReturnGuards=guards,credentialSettersCalled=false,logOnCalled=false,ownershipRequested=false});
        if(!guards)throw new InvalidDataException();
    }

    internal static bool VerifyEmptyCachedAbi(NativeSteamAbi abi,nint module,nint engine,int user,int pipe,TextWriter output)
    {
        nint mapped=abi.Bind<GetUser>(engine,"CSteamClient",8)(engine,user,pipe);
        var available=abi.Bind<HasCached>(mapped,"IClientUserMap",49);
        var select=abi.Bind<SelectCached>(mapped,"IClientUserMap",50);
        byte[] name=System.Text.Encoding.ASCII.GetBytes("ready_owned_empty_cache_fixture\0");
        byte before,selected,after;
        fixed(byte* text=name){before=available(mapped,(nint)text);selected=select(mapped,(nint)text,1);after=available(mapped,(nint)text);}
        bool accountUnchanged=name.AsSpan().SequenceEqual("ready_owned_empty_cache_fixture\0"u8);
        System.Security.Cryptography.CryptographicOperations.ZeroMemory(name);
        bool guards=before<=1&&selected<=1&&after<=1&&accountUnchanged;
        Program.Event(output,new{stage="empty_cached_abi",cacheAvailableBefore=before!=0,cacheSelectionReturned=selected!=0,cacheAvailableAfter=after!=0,
            windowsOpaqueFlag=1,accountBufferUnchanged=accountUnchanged,returnValuesBounded=guards,credentialSettersCalled=false,logOnCalled=false,ownershipRequested=false});
        return guards&&before==0&&after==0;
    }

    internal static Observation Run(NativeSteamAbi abi, nint module, nint engine, nint client, int user, int pipe, NativeCredential credential, TextWriter output, bool requestOwnership = false, nint lifeline = 0)
    {
        T Export<T>(string name) where T : Delegate => Marshal.GetDelegateForFunctionPointer<T>(NativeLibrary.GetExport(module, name));
        nint mapped = abi.Bind<GetUser>(engine, "CSteamClient", 8)(engine, user, pipe);
        var setInformation = abi.Bind<SetInformation>(mapped, "IClientUserMap", 54);
        var setToken = abi.Bind<SetToken>(mapped, "IClientUserMap", 56);
        var identity = abi.Bind<GetIdentity>(mapped, "IClientUserMap", 10);
        var apps = abi.Bind<GetApps>(client, "CAdapterSteamClient023", 15);
        nint version = Marshal.StringToCoTaskMemUTF8("STEAMAPPS_INTERFACE_VERSION009"), appInterface;
        try { appInterface = apps(client, user, pipe, version); } finally { Marshal.FreeCoTaskMem(version); }
        var subscribed = abi.Bind<IsSubscribed>(appInterface, "CAdapterSteamApps009", 6);
        var updateOwnership = requestOwnership ? abi.Bind<UpdateOwnership>(mapped, "IClientUserMap", 69) : null;
        var nativeSubscribed = requestOwnership ? abi.Bind<IsSubscribed>(mapped, "IClientUserMap", 181) : null;
        nint appMetadata = requestOwnership ? abi.Bind<GetUser>(engine, "CSteamClient", 17)(engine, user, pipe) : 0;
        var requestInfo = requestOwnership ? abi.Bind<RequestInfo>(appMetadata, "IClientAppsMap", 7) : null;
        var getData = requestOwnership ? abi.Bind<GetData>(appMetadata, "IClientAppsMap", 0) : null;
        var runFrame = requestOwnership ? abi.Bind<RunFrame>(engine, "CSteamClient", 19) : null;
        var listSubscriptions = requestOwnership ? abi.Bind<SubscribedApps>(mapped, "IClientUserMap", 182) : null;
        var logOn = Export<LogOn>("Steam_LogOn"); var logOff = Export<LogOff>("Steam_LogOff"); var logged = Export<LoggedOn>("Steam_BLoggedOn");
        var fetch = Export<FactoryProbe.GetCallback>("Steam_BGetCallback"); var free = Export<FactoryProbe.FreeCallback>("Steam_FreeLastCallback");
        ulong expected = credential.SteamID; uint appID = credential.AppID;

        bool cachedSelected=false,useCached=false,previouslyAdmittedCacheAttempt=false;
        byte cachedAvailable=0,selectionReturned=0;
        try
        {
            if(WineBoundary.CachedFirstCandidate)
            {
                NativeCachedLoginPath path;
                if(WineBoundary.CachedFreshCredential)path=NativeCachedLoginPath.Fresh;
                else
                {
                    if(!WineBoundary.CachedExplicitReuse)throw NativeSetupException.CachedModeUnknown();
                    var available=abi.Bind<HasCached>(mapped,"IClientUserMap",49);
                    var select=abi.Bind<SelectCached>(mapped,"IClientUserMap",50);
                    fixed(byte* account=credential.Account)
                    {
                        cachedAvailable=available(mapped,(nint)account);
                        if(cachedAvailable>1)throw NativeSetupException.CachedBooleanInvalid();
                        if(cachedAvailable==1)selectionReturned=select(mapped,(nint)account,1);
                    }
                    path=NativeCachedLoginPolicy.Choose(false,true,cachedAvailable,selectionReturned);
                }
                cachedSelected=path==NativeCachedLoginPath.SelectedCache;
                useCached=path!=NativeCachedLoginPath.Fresh;
                previouslyAdmittedCacheAttempt=path==NativeCachedLoginPath.PreviouslyAdmittedCache;
                Program.Event(output,new{stage="cached_login_selection",candidateOnly=true,availableAndSelected=cachedSelected,
                    freshCredentialRevision=WineBoundary.CachedFreshCredential,cachedAvailable=cachedAvailable==1,
                    selectionReturned=selectionReturned==1,explicitReuse=WineBoundary.CachedExplicitReuse,previouslyAdmittedCacheAttempt,
                    windowsOpaqueFlag=1,credentialSettersCalled=false,realAccountCompatibilityVerified=false});
            }
            if(!useCached)
            {
                Program.Event(output,new{stage="token_dispatch_entered",inputSource="private_pipe",authenticationAttempted=true});
                fixed(byte* account=credential.Account,token=credential.Token)
                {
                    byte empty=0;setInformation(mapped,(nint)account,(nint)(&empty),1);setToken(mapped,(nint)token,(nint)account);
                }
            }
        }
        finally {credential.Dispose();}
        Program.Event(output,new{stage="owned_credential_buffers_released",cleared=credential.OwnedBuffersCleared,
            cachedSelected,useCached,previouslyAdmittedCacheAttempt,credentialSettersCalled=!useCached,valveCopiesNotCovered=true,forensicZeroizationClaim=false});
        int dispatch = logOn(user, pipe, expected);
        var watch = Stopwatch.StartNew(); int callbacks = 0, frees = 0; bool guards = true, ready = false, nativeLogged = false;
        Dictionary<int, int> callbackKinds = []; int? connectionResult = null;
        bool ownershipRequested = false, ownershipDispatched = false, ownershipReceived = false; int? ownershipResult = null;
        bool appInfoRequested = false, appInfoDispatched = false, appInfoAvailable = false;
        bool? activeUserInitiallyMatched = null;
        bool identityMatches = false, identityGuards = false, owns = false; uint thread = GetCurrentThreadId();
        bool nativeOwns = false; int loginBudget = requestOwnership ? 60000 : 25000, engineFrames = 0;
        int? subscriptionCount = null; bool subscriptionIncludesApp = false, subscriptionBufferGuards = true;
        int? alternateSubscriptionCount = null; bool alternateSubscriptionIncludesApp = false;
        void Observe()
        {
            var value = new GuardedIdentity { Before = 0x1248124812481248, After = 0x8765876587658765 };
            nint returned = identity(mapped, &value.Value);
            identityGuards = returned == (nint)(&value.Value) && value.Before == 0x1248124812481248 && value.After == 0x8765876587658765;
            identityMatches = value.Value == expected;
            owns = subscribed(appInterface, appID) != 0;
            nativeOwns = nativeSubscribed is not null && nativeSubscribed(mapped, appID) != 0;
            if (getData is not null)
            {
                byte[] buffer = new byte[1024];
                fixed (byte* name = "common/name\0"u8, data = buffer) appInfoAvailable = getData(appMetadata, appID, (nint)name, (nint)data, buffer.Length) > 0;
                System.Security.Cryptography.CryptographicOperations.ZeroMemory(buffer);
            }
            ready = nativeLogged && identityMatches && identityGuards && owns && guards && callbacks == frees;
        }
        while (watch.ElapsedMilliseconds < loginBudget && guards)
        {
            if (requestOwnership && !NativeMessageLoop.Pump()) { guards = false; break; }
            if (runFrame is not null) { runFrame(engine); engineFrames++; }
            for (int batch = 0; batch < 128 && watch.ElapsedMilliseconds < loginBudget; batch++)
            {
                var item = new FactoryProbe.Guarded { Before = 0x1248124812481248, After = 0x8765876587658765 };
                if (fetch(pipe, &item.Value) == 0) break;
                callbacks++;
                guards &= item.Before == 0x1248124812481248 && item.After == 0x8765876587658765
                    && item.Value.Bytes is >= 0 and <= 4 * 1024 * 1024 && (item.Value.Bytes == 0 || item.Value.Payload != 0)
                    && GetCurrentThreadId() == thread;
                if (callbackKinds.Count < 64 || callbackKinds.ContainsKey(item.Value.Id)) callbackKinds[item.Value.Id] = callbackKinds.GetValueOrDefault(item.Value.Id) + 1;
                if (guards && item.Value.Id is 102 or 103 && item.Value.Bytes >= 4) connectionResult = Marshal.ReadInt32(item.Value.Payload);
                if (guards && item.Value.Id == 1020028 && item.Value.Bytes == 8 && unchecked((uint)Marshal.ReadInt32(item.Value.Payload, 4)) == appID)
                { ownershipReceived = true; ownershipResult = Marshal.ReadInt32(item.Value.Payload); }
                free(pipe); frees++;
            }
            nativeLogged = logged(user, pipe) != 0;
            if (nativeLogged)
            {
                if (requestOwnership && activeUserInitiallyMatched is null) activeUserInitiallyMatched = PrivateSteamRegistry.ActiveUserMatches(expected);
                if (!ownershipRequested && updateOwnership is not null)
                { ownershipRequested = true; ownershipDispatched = updateOwnership(mapped, appID, 0) != 0; }
                if (!appInfoRequested && requestInfo is not null)
                { appInfoRequested = true; uint requested = appID; appInfoDispatched = requestInfo(appMetadata, &requested, 1) != 0; }
                Observe(); if (ready && (!requestOwnership || ownershipReceived && ownershipResult == 1)) break;
            }
            Thread.Sleep(20);
        }
        nativeLogged = logged(user, pipe) != 0; Observe();
        if (nativeLogged && listSubscriptions is not null)
        {
            uint[] appsBuffer = new uint[20002]; appsBuffer[0] = 0x12348765; appsBuffer[^1] = 0x87654321;
            fixed (uint* data = appsBuffer) subscriptionCount = listSubscriptions(mapped, data + 1, 20000, 1);
            subscriptionBufferGuards = appsBuffer[0] == 0x12348765 && appsBuffer[^1] == 0x87654321 && subscriptionCount is >= 0 and <= 20000;
            if (subscriptionBufferGuards) subscriptionIncludesApp = appsBuffer.AsSpan(1, subscriptionCount!.Value).Contains(appID);
            Array.Clear(appsBuffer); appsBuffer[0] = 0x12348765; appsBuffer[^1] = 0x87654321;
            fixed (uint* data = appsBuffer) alternateSubscriptionCount = listSubscriptions(mapped, data + 1, 20000, 0);
            subscriptionBufferGuards &= appsBuffer[0] == 0x12348765 && appsBuffer[^1] == 0x87654321 && alternateSubscriptionCount is >= 0 and <= 20000;
            if (subscriptionBufferGuards) alternateSubscriptionIncludesApp = appsBuffer.AsSpan(1, alternateSubscriptionCount!.Value).Contains(appID);
            System.Security.Cryptography.CryptographicOperations.ZeroMemory(MemoryMarshal.AsBytes(appsBuffer.AsSpan()));
        }
        guards &= subscriptionBufferGuards; ready &= guards;
        if (requestOwnership && nativeLogged && !WineBoundary.Selected) NativeLicenseState.Observe(module, abi.DiagnosticUser, output);
        Program.Event(output, new { stage = "authentication_result", dispatchResult = dispatch, nativeLoggedOn = nativeLogged,
            identitySuppliedToLogOn = true,
            identityMatchesExpected = identityMatches, identityReturnGuards = identityGuards, publicAppSubscribed = owns, internalAppSubscribed = nativeOwns,
            candidateReady = ready, brokerOwnershipVerifiedByWorker = false, callbackCount = callbacks, callbackFreeCount = frees,
            callbackGuards = guards, pumpMilliseconds = watch.ElapsedMilliseconds, callbackKinds, connectionResult,
            ownershipRequested, ownershipDispatched, ownershipReceived, ownershipResult,
            appInfoRequested, appInfoDispatched, appInfoAvailable,
            activeUserInitiallyMatched,
            engineFrames,
            subscriptionCount, subscriptionIncludesApp, subscriptionBufferGuards,
            alternateSubscriptionCount, alternateSubscriptionIncludesApp,
            payloadInspected = false, safePublicConnectionResultInspected = true, gameLaunchAttempted = false });
        bool authenticated = nativeLogged && identityMatches && identityGuards && guards && owns && ownershipReceived && ownershipResult == 1, parentClosed = false;
        int? disconnectResult = null;
        // Fixed codes, never DLL messages or callback payloads: parent EOF,
        // WM_QUIT, invalid callback, server disconnect, logged-off, identity
        // mismatch, identity return guard. Keep these distinct in field logs.
        int lifetimeStopReasonCode = 0;
        if (lifeline != 0 && authenticated)
        {
            Program.Event(output, new { stage = "native_host_authenticated", hostPID = (uint)Environment.ProcessId, authenticated = true, ownershipTicketReceived = true, publicAppSubscribed = owns, gameLaunchAttempted = false });
            var lifetime = Stopwatch.StartNew();
            long nextHealth = 30000;
            // The owning parent/job controls the game session. A fixed timeout
            // here would disconnect legitimate games after two minutes.
            var connection = new NativeConnectionLifetime(allowPark:WineBoundary.Selected);
            using var control = WineBoundary.Selected ? new NativeResidentControl(expected) : null;
            bool reportedOnline = true;
            bool reportedNativeLogged = true;
            bool activationRequested = false;
            bool refreshingLicense = false;
            while (lifetimeStopReasonCode == 0)
            {
                if (WineBoundary.Selected ? WineBoundary.LifelineClosed(lifeline) : (!PeekNamedPipe(lifeline, 0, 0, 0, out uint available, 0) || available > 0)) { parentClosed = true; lifetimeStopReasonCode = 1; break; }
                if (!NativeMessageLoop.Pump()) { authenticated = false; lifetimeStopReasonCode = 2; break; }
                int command = control?.TakeCommand() ?? 0;
                if (command == 2) { activationRequested = false; connection.Park(); logOff(user,pipe); }
                else if (command == 1) activationRequested = true;
                if (runFrame is not null) { runFrame(engine); engineFrames++; }
                for (int batch = 0; batch < 32; batch++)
                {
                    var item = new FactoryProbe.Guarded { Before = 0x1248124812481248, After = 0x8765876587658765 };
                    if (fetch(pipe, &item.Value) == 0) break;
                    callbacks++; guards &= item.Before == 0x1248124812481248 && item.After == 0x8765876587658765
                        && item.Value.Bytes is >= 0 and <= 4 * 1024 * 1024 && (item.Value.Bytes == 0 || item.Value.Payload != 0);
                    if (guards && item.Value.Id == 103)
                    {
                        disconnectResult = item.Value.Bytes >= 4 ? Marshal.ReadInt32(item.Value.Payload) : null;
                        connection.Disconnected(disconnectResult);
                    }
                    if (guards && item.Value.Id == 1020028 && item.Value.Bytes == 8 && unchecked((uint)Marshal.ReadInt32(item.Value.Payload,4)) == appID)
                    { ownershipReceived = true; ownershipResult = Marshal.ReadInt32(item.Value.Payload); }
                    free(pipe); frees++;
                }
                if (!guards) { authenticated = false; lifetimeStopReasonCode = 3; break; }
                if (activationRequested && connection.RequestActivation(lifetime.ElapsedMilliseconds))
                {
                    activationRequested = false;
                    refreshingLicense = true; ownershipRequested = false; ownershipReceived = false; ownershipResult = null; appInfoRequested = false;
                    _ = logOn(user,pipe,expected);
                }
                nativeLogged = logged(user, pipe) != 0;
                if (nativeLogged && refreshingLicense)
                {
                    Observe();
                    // A genuine positive subscription may already be cached
                    // by this same client. Fresh Source authorization and the
                    // original game SDK remain separate mandatory Play gates.
                    if (owns) refreshingLicense = false;
                    else
                    {
                        if (!ownershipRequested && updateOwnership is not null)
                        { ownershipRequested = true; ownershipDispatched = updateOwnership(mapped,appID,0) != 0; }
                        if (!appInfoRequested && requestInfo is not null)
                        { appInfoRequested = true; uint requested = appID; appInfoDispatched = requestInfo(appMetadata,&requested,1) != 0; }
                        if (ownershipReceived && ownershipResult != 1) { authenticated = false; lifetimeStopReasonCode = 9; break; }
                    }
                }
                // Revalidate identity before publishing reconnection, even if
                // the periodic health tick is not due yet.
                if (nativeLogged && (connection.Reconnecting || lifetime.ElapsedMilliseconds >= nextHealth)) Observe();
                connection.Sample(lifetime.ElapsedMilliseconds, nativeLogged && !refreshingLicense, identityMatches, identityGuards);
                authenticated = connection.Authenticated;
                if (authenticated) activationRequested = false;
                lifetimeStopReasonCode = connection.StopReasonCode;
                if (lifetimeStopReasonCode != 0) break;
                if (command == 2 || authenticated != reportedOnline || nativeLogged != reportedNativeLogged || lifetime.ElapsedMilliseconds >= nextHealth)
                {
                    nextHealth = lifetime.ElapsedMilliseconds + 30000; reportedOnline = authenticated; reportedNativeLogged = nativeLogged;
                    Program.Event(output, new { stage = "native_host_health", authenticated, nativeLoggedOn = nativeLogged, reconnecting = connection.Reconnecting, platformParked = connection.Parked,
                        disconnectResult, publicAppSubscribed = owns, internalAppSubscribed = nativeOwns, elapsedMilliseconds = lifetime.ElapsedMilliseconds });
                }
                Thread.Sleep(20);
            }
            Program.Event(output, new { stage = "native_host_lifetime_end", authenticated, parentClosed, disconnectResult, lifetimeStopReasonCode, nativeLoggedOn = logged(user, pipe) != 0, identityMatchesExpected = identityMatches, identityReturnGuards = identityGuards, callbackGuards = guards, callbackCount = callbacks, callbackFreeCount = frees });
        }
        return new(ready, guards && identityGuards, callbacks, frees, authenticated, parentClosed);
    }

    internal static bool Shutdown(NativeSteamAbi abi, nint client, TextWriter output) =>
        abi.Bind<ShutdownClient>(client, "CAdapterSteamClient023", 22)(client) != 0;
    [DllImport("kernel32.dll")] private static extern uint GetCurrentThreadId();
    [DllImport("kernel32.dll", SetLastError = true)] [return: MarshalAs(UnmanagedType.Bool)] private static extern bool PeekNamedPipe(nint pipe, nint buffer, uint length, nint read, out uint available, nint remaining);
}

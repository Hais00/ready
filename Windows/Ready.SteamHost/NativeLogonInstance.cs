// SPDX-License-Identifier: GPL-3.0-only
using System.Runtime.InteropServices;

namespace Ready.SteamHost;

// Read back the option through the admitted vendor's exported parameter API.
// Keep its descriptor alive with that one worker, just like its native module.
internal static class NativeLogonInstance
{
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate nint Construct(nint self,nint name,nint help);
    [UnmanagedFunctionPointer(CallingConvention.ThisCall)] private delegate nint GetValue(nint self,nint fallback);
    private static nint descriptor,parameterName,parameterHelp;
    internal static void Verify(TextWriter output)
    {
        string[] args=Environment.GetCommandLineArgs();int index=Array.IndexOf(args,"-private_ip_override");
        if(index<0)return;
        if(index+1>=args.Length||nint.Size!=8)throw new InvalidDataException("native_logon_instance");
        nint module=GetModuleHandleW("vstdlib_s64.dll");if(module==0)throw new InvalidDataException("native_logon_instance_module");
        var construct=Marshal.GetDelegateForFunctionPointer<Construct>(NativeLibrary.GetExport(module,"??0CCommandLineParam@@QEAA@PEBD0@Z"));
        var value=Marshal.GetDelegateForFunctionPointer<GetValue>(NativeLibrary.GetExport(module,"?GetValue@CCommandLineParam@@QEBAPEBDPEBD@Z"));
        descriptor=Marshal.AllocHGlobal(8);Marshal.WriteInt64(descriptor,-1);
        parameterName=Marshal.StringToCoTaskMemUTF8("-private_ip_override");parameterHelp=Marshal.StringToCoTaskMemUTF8("");
        construct(descriptor,parameterName,parameterHelp);
        string? actual=Marshal.PtrToStringUTF8(value(descriptor,0));bool matched=actual==args[index+1];
        Program.Event(output,new{stage="logon_instance_policy",distinctLogonInstance=matched,authenticationAttempted=false});
        if(!matched)throw new InvalidDataException("native_logon_instance_not_applied");
    }
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode)]private static extern nint GetModuleHandleW(string name);
}

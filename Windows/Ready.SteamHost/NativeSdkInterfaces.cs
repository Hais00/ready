// SPDX-License-Identifier: GPL-3.0-only
namespace Ready.SteamHost;

// Accessors and flat methods must come from the game's same original SDK.
// These versions retain the identity/subscription/AppID methods used below;
// unknown interfaces fail admission instead of substituting a fake result.
internal static class NativeSdkInterfaces
{
    internal static string? User(Func<string,bool> exported)=>Choose(exported,"SteamAPI_SteamUser_v",23,19);
    internal static string? Apps(Func<string,bool> exported)=>Choose(exported,"SteamAPI_SteamApps_v",9,6);
    internal static string? Utils(Func<string,bool> exported)=>Choose(exported,"SteamAPI_SteamUtils_v",10,7);
    static string? Choose(Func<string,bool> exported,string prefix,int newest,int oldest)
    {
        for(int version=newest;version>=oldest;version--){string name=prefix+version.ToString("D3",System.Globalization.CultureInfo.InvariantCulture);if(exported(name))return name;}
        return null;
    }
}

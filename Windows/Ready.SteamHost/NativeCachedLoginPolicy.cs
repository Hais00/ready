// SPDX-License-Identifier: GPL-3.0-only
namespace Ready.SteamHost;

internal enum NativeCachedLoginPath { Fresh, SelectedCache, PreviouslyAdmittedCache }
internal static class NativeCachedLoginPolicy
{
    // 'reuse' is a caller capability: the private revision marker was recorded
    // only after that caller observed genuine independent SDK admission.
    // This is NOT sufficient readiness; every native identity/license/SDK gate
    // must pass again. A server failure never re-enters this decision or seeds.
    internal static NativeCachedLoginPath Choose(bool fresh,bool explicitReuse,byte available,byte selection)
    {
        if(fresh)return NativeCachedLoginPath.Fresh;
        if(!explicitReuse)throw NativeSetupException.CachedModeUnknown();
        if(available>1||selection>1)throw NativeSetupException.CachedBooleanInvalid();
        if(available!=1)throw NativeSetupException.CachedUnavailableForReuse();
        return selection==1?NativeCachedLoginPath.SelectedCache:NativeCachedLoginPath.PreviouslyAdmittedCache;
    }
}

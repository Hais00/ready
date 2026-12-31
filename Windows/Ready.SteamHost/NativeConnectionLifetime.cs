// SPDX-License-Identifier: GPL-3.0-only
namespace Ready.SteamHost;

// A connection loss is not an account revocation. Keep pumping the genuine
// client while it reconnects, but never admit another game while offline.
// Only explicit transport failures get a grace period; unknown server results
// and identity/ABI failures still fail closed. No LogOn/token replay here.
internal sealed class NativeConnectionLifetime
{
    internal const long ReconnectBudgetMilliseconds = 90_000;
    private long? disconnectedAt;
    private readonly bool allowPark;
    internal NativeConnectionLifetime(bool allowPark = false) { this.allowPark = allowPark; }
    internal bool Authenticated { get; private set; } = true;
    internal int StopReasonCode { get; private set; }
    internal int? DisconnectResult { get; private set; }
    internal bool Parked { get; private set; }
    internal bool Reconnecting => !Authenticated && StopReasonCode == 0;

    internal void Disconnected(int? result)
    {
        DisconnectResult = result;
        if (Parked && result is null or 0 or 1 or 3) return;
        // Another platform using this account is not a revoked credential.
        // Stay resident, without a reconnect fight. Only an explicit Play
        // request from the owning launcher may reactivate this client.
        if (result == 6 && allowPark) { Authenticated = false; Parked = true; disconnectedAt = null; return; }
        // EResult: OK, NoConnection, Timeout, ServiceUnavailable,
        // ConnectFailed, IOFailure, TryAnotherCM. Unknown is permitted only
        // when no callback result was supplied, never for an unknown number.
        if (result is not (null or 1 or 3 or 16 or 20 or 35 or 37 or 48))
        { Authenticated = false; StopReasonCode = 4; }
    }
    internal void Park() { Authenticated = false; Parked = true; disconnectedAt = null; }

    internal void Sample(long elapsed, bool loggedOn, bool identityMatches, bool identityGuards)
    {
        if (StopReasonCode != 0) return;
        if (Parked) return;
        if (loggedOn)
        {
            if (!identityGuards || !identityMatches)
            { Authenticated = false; StopReasonCode = !identityGuards ? 7 : 6; return; }
            Authenticated = true; disconnectedAt = null;
        }
        else
        {
            Authenticated = false; disconnectedAt ??= elapsed;
            if (elapsed - disconnectedAt.Value >= ReconnectBudgetMilliseconds) StopReasonCode = 8;
        }
    }
    internal bool RequestActivation(long elapsed)
    {
        if (!Parked || StopReasonCode != 0) return false;
        Parked = false; disconnectedAt = elapsed; return true;
    }
}

// SPDX-License-Identifier: GPL-3.0-only
#include "Core/ErrorMapping.hpp"
#include "Core/StringUtils.hpp"

namespace readysteam::core {

const char* eresult_name(EResult result) noexcept {
    switch (result) {
        case EResult::Invalid: return "Invalid";
        case EResult::OK: return "OK";
        case EResult::Fail: return "Fail";
        case EResult::NoConnection: return "NoConnection";
        case EResult::InvalidPassword: return "InvalidPassword";
        case EResult::LoggedInElsewhere: return "LoggedInElsewhere";
        case EResult::InvalidProtocolVer: return "InvalidProtocolVer";
        case EResult::InvalidParam: return "InvalidParam";
        case EResult::FileNotFound: return "FileNotFound";
        case EResult::Busy: return "Busy";
        case EResult::InvalidState: return "InvalidState";
        case EResult::InvalidName: return "InvalidName";
        case EResult::InvalidEmail: return "InvalidEmail";
        case EResult::DuplicateName: return "DuplicateName";
        case EResult::AccessDenied: return "AccessDenied";
        case EResult::Timeout: return "Timeout";
        case EResult::Banned: return "Banned";
        case EResult::AccountNotFound: return "AccountNotFound";
        case EResult::InvalidSteamID: return "InvalidSteamID";
        case EResult::ServiceUnavailable: return "ServiceUnavailable";
        case EResult::NotLoggedOn: return "NotLoggedOn";
        case EResult::Pending: return "Pending";
        case EResult::EncryptionFailure: return "EncryptionFailure";
        case EResult::InsufficientPrivilege: return "InsufficientPrivilege";
        case EResult::LimitExceeded: return "LimitExceeded";
        case EResult::Revoked: return "Revoked";
        case EResult::Expired: return "Expired";
        case EResult::AlreadyRedeemed: return "AlreadyRedeemed";
        case EResult::DuplicateRequest: return "DuplicateRequest";
        case EResult::AlreadyOwned: return "AlreadyOwned";
        case EResult::IPNotFound: return "IPNotFound";
        case EResult::PersistFailed: return "PersistFailed";
        case EResult::LockingFailed: return "LockingFailed";
        case EResult::LogonSessionReplaced: return "LogonSessionReplaced";
        case EResult::ConnectFailed: return "ConnectFailed";
        case EResult::HandshakeFailed: return "HandshakeFailed";
        case EResult::IOFailure: return "IOFailure";
        case EResult::RemoteDisconnect: return "RemoteDisconnect";
        case EResult::ShoppingCartNotFound: return "ShoppingCartNotFound";
        case EResult::Blocked: return "Blocked";
        case EResult::Ignored: return "Ignored";
        case EResult::NoMatch: return "NoMatch";
        case EResult::AccountDisabled: return "AccountDisabled";
        case EResult::ServiceReadOnly: return "ServiceReadOnly";
        case EResult::AccountNotFeatured: return "AccountNotFeatured";
        case EResult::AdministratorOK: return "AdministratorOK";
        case EResult::ContentVersion: return "ContentVersion";
        case EResult::TryAnotherCM: return "TryAnotherCM";
        case EResult::PasswordRequiredToKickSession: return "PasswordRequiredToKickSession";
        case EResult::AlreadyLoggedInElsewhere: return "AlreadyLoggedInElsewhere";
        case EResult::Suspended: return "Suspended";
        case EResult::Cancelled: return "Cancelled";
        case EResult::DataCorruption: return "DataCorruption";
        case EResult::DiskFull: return "DiskFull";
        case EResult::RemoteCallFailed: return "RemoteCallFailed";
        case EResult::PasswordUnset: return "PasswordUnset";
        case EResult::ExternalAccountUnlinked: return "ExternalAccountUnlinked";
        case EResult::PSNTicketInvalid: return "PSNTicketInvalid";
        case EResult::ExternalAccountAlreadyLinked: return "ExternalAccountAlreadyLinked";
        case EResult::RemoteFileConflict: return "RemoteFileConflict";
        case EResult::IllegalPassword: return "IllegalPassword";
        case EResult::SameAsPreviousValue: return "SameAsPreviousValue";
        case EResult::AccountLogonDenied: return "AccountLogonDenied";
        case EResult::CannotUseOldPassword: return "CannotUseOldPassword";
        case EResult::InvalidLoginAuthCode: return "InvalidLoginAuthCode";
        case EResult::AccountLogonDeniedNoMail: return "AccountLogonDeniedNoMail";
        case EResult::HardwareNotCapableOfIPT: return "HardwareNotCapableOfIPT";
        case EResult::IPTInitError: return "IPTInitError";
        case EResult::ParentalControlRestricted: return "ParentalControlRestricted";
        case EResult::FacebookQueryError: return "FacebookQueryError";
        case EResult::ExpiredLoginAuthCode: return "ExpiredLoginAuthCode";
        case EResult::IPLoginRestrictionFailed: return "IPLoginRestrictionFailed";
        case EResult::AccountLockedDown: return "AccountLockedDown";
        case EResult::AccountLogonDeniedVerifiedEmailRequired: return "AccountLogonDeniedVerifiedEmailRequired";
        case EResult::NoMatchingURL: return "NoMatchingURL";
        case EResult::BadResponse: return "BadResponse";
        case EResult::RequirePasswordReEntry: return "RequirePasswordReEntry";
        case EResult::ValueOutOfRange: return "ValueOutOfRange";
        case EResult::UnexpectedError: return "UnexpectedError";
        case EResult::Disabled: return "Disabled";
        case EResult::InvalidCEGSubmission: return "InvalidCEGSubmission";
        case EResult::RestrictedDevice: return "RestrictedDevice";
        case EResult::RegionLocked: return "RegionLocked";
        case EResult::RateLimitExceeded: return "RateLimitExceeded";
        case EResult::AccountLoginDeniedNeedTwoFactor: return "AccountLoginDeniedNeedTwoFactor";
        case EResult::ItemDeleted: return "ItemDeleted";
        case EResult::AccountLoginDeniedThrottle: return "AccountLoginDeniedThrottle";
        case EResult::TwoFactorCodeMismatch: return "TwoFactorCodeMismatch";
        case EResult::TwoFactorActivationCodeMismatch: return "TwoFactorActivationCodeMismatch";
        case EResult::AccountAssociatedToMultiplePartners: return "AccountAssociatedToMultiplePartners";
        case EResult::NotModified: return "NotModified";
        case EResult::NoMobileDevice: return "NoMobileDevice";
        case EResult::TimeNotSynced: return "TimeNotSynced";
        case EResult::SMSCodeFailed: return "SMSCodeFailed";
        case EResult::AccountLimitExceeded: return "AccountLimitExceeded";
        case EResult::AccountActivityLimitExceeded: return "AccountActivityLimitExceeded";
        case EResult::PhoneActivityLimitExceeded: return "PhoneActivityLimitExceeded";
        case EResult::RefundToWallet: return "RefundToWallet";
        case EResult::EmailSendFailure: return "EmailSendFailure";
        case EResult::NotSettled: return "NotSettled";
        case EResult::NeedCaptcha: return "NeedCaptcha";
        case EResult::GSLTDenied: return "GSLTDenied";
        case EResult::GSOwnerDenied: return "GSOwnerDenied";
        case EResult::InvalidItemType: return "InvalidItemType";
        case EResult::IPBanned: return "IPBanned";
        case EResult::GSLTExpired: return "GSLTExpired";
        case EResult::InsufficientFunds: return "InsufficientFunds";
        case EResult::TooManyPending: return "TooManyPending";
        case EResult::NoSiteLicensesFound: return "NoSiteLicensesFound";
        case EResult::WGNetworkSendExceeded: return "WGNetworkSendExceeded";
        case EResult::AccountNotFriends: return "AccountNotFriends";
        case EResult::LimitedUserAccount: return "LimitedUserAccount";
        case EResult::CantRemoveItem: return "CantRemoveItem";
        case EResult::AccountDeleted: return "AccountDeleted";
        case EResult::ExistingUserCancelledLicense: return "ExistingUserCancelledLicense";
        case EResult::CommunityCooldown: return "CommunityCooldown";
        case EResult::NoLauncherSpecified: return "NoLauncherSpecified";
        case EResult::MustAgreeToSSA: return "MustAgreeToSSA";
        case EResult::LauncherMigrated: return "LauncherMigrated";
        case EResult::SteamRealmMismatch: return "SteamRealmMismatch";
        case EResult::InvalidSignature: return "InvalidSignature";
        case EResult::ParseFailure: return "ParseFailure";
        case EResult::NoVerifiedPhone: return "NoVerifiedPhone";
        case EResult::InsufficientBattery: return "InsufficientBattery";
        case EResult::ChargerRequired: return "ChargerRequired";
        case EResult::CachedCredentialInvalid: return "CachedCredentialInvalid";
        case EResult::PhoneNumberIsVOIP: return "PhoneNumberIsVOIP";
        case EResult::NotSupported: return "NotSupported";
        case EResult::FamilySizeLimitExceeded: return "FamilySizeLimitExceeded";
        case EResult::OfflineAppCacheInvalid: return "OfflineAppCacheInvalid";
        case EResult::TryLater: return "TryLater";
    }
    return "Unknown";
}

rs_error_t map_eresult_to_rs_error(EResult result) noexcept {
    switch (result) {
        case EResult::OK:
        case EResult::AdministratorOK:
            return RS_OK;

        case EResult::InvalidParam:
        case EResult::InvalidName:
        case EResult::InvalidEmail:
        case EResult::InvalidSteamID:
        case EResult::ValueOutOfRange:
            return RS_ERR_INVALID_ARG;

        case EResult::Busy:
        case EResult::TooManyPending:
            return RS_ERR_BUSY;

        case EResult::Cancelled:
            return RS_ERR_CANCELLED;

        case EResult::Timeout:
            return RS_ERR_TIMEOUT;

        case EResult::NoConnection:
        case EResult::ConnectFailed:
        case EResult::HandshakeFailed:
        case EResult::IOFailure:
        case EResult::RemoteDisconnect:
        case EResult::ServiceUnavailable:
        case EResult::TryAnotherCM:
        case EResult::EncryptionFailure:
        case EResult::TryLater:
            return RS_ERR_NETWORK;

        case EResult::NotLoggedOn:
            return RS_ERR_NOT_ONLINE;

        case EResult::RateLimitExceeded:
        case EResult::LimitExceeded:
        case EResult::AccountLoginDeniedThrottle:
        case EResult::AccountLimitExceeded:
        case EResult::AccountActivityLimitExceeded:
        case EResult::PhoneActivityLimitExceeded:
        case EResult::WGNetworkSendExceeded:
            return RS_ERR_RATE_LIMITED;

        case EResult::LoggedInElsewhere:
        case EResult::AlreadyLoggedInElsewhere:
        case EResult::LogonSessionReplaced:
            return RS_ERR_REMOTE_KICK;

        case EResult::Expired:
        case EResult::Revoked:
        case EResult::InvalidPassword:
        case EResult::AccountDisabled:
        case EResult::AccountLockedDown:
        case EResult::CachedCredentialInvalid:
        case EResult::PasswordRequiredToKickSession:
        case EResult::RequirePasswordReEntry:
            return RS_ERR_CREDENTIALS_REJECTED;

        case EResult::InvalidLoginAuthCode:
        case EResult::ExpiredLoginAuthCode:
        case EResult::TwoFactorCodeMismatch:
        case EResult::TwoFactorActivationCodeMismatch:
        case EResult::SMSCodeFailed:
            return RS_ERR_INVALID_GUARD_CODE;

        case EResult::AccountLogonDenied:
        case EResult::AccountLogonDeniedNoMail:
        case EResult::AccountLogonDeniedVerifiedEmailRequired:
        case EResult::AccountLoginDeniedNeedTwoFactor:
        case EResult::Banned:
        case EResult::Suspended:
        case EResult::AccountNotFound:
        case EResult::AccountDeleted:
        case EResult::IPLoginRestrictionFailed:
        case EResult::RestrictedDevice:
        case EResult::RegionLocked:
        case EResult::NeedCaptcha:
            return RS_ERR_AUTH_FAILED;

        case EResult::AccessDenied:
        case EResult::InsufficientPrivilege:
        case EResult::Blocked:
        case EResult::Ignored:
        case EResult::ParentalControlRestricted:
        case EResult::LimitedUserAccount:
            return RS_ERR_NOT_AUTHORIZED;

        case EResult::FileNotFound:
        case EResult::NoMatch:
        case EResult::NoMatchingURL:
            return RS_ERR_NOT_FOUND;

        case EResult::DuplicateName:
        case EResult::DuplicateRequest:
        case EResult::AlreadyOwned:
        case EResult::AlreadyRedeemed:
            return RS_ERR_ALREADY_EXISTS;

        case EResult::AccountNotFriends:
            return RS_ERR_NOT_A_FRIEND;

        case EResult::RemoteFileConflict:
            return RS_ERR_CLOUD_CONFLICT;

        case EResult::InvalidProtocolVer:
        case EResult::BadResponse:
        case EResult::ParseFailure:
        case EResult::InvalidSignature:
        case EResult::DataCorruption:
            return RS_ERR_PROTOCOL;

        case EResult::DiskFull:
            return RS_ERR_IO;

        case EResult::NotSupported:
            return RS_ERR_NOT_IMPLEMENTED;

        default:
            return RS_ERR_INTERNAL;
    }
}

rs_error_t map_ownership_eresult(EResult result) noexcept {
    switch (result) {
        case EResult::OK:
            return RS_ERR_PROTOCOL; // Caller checked decision.authorized == false when eresult == OK
        case EResult::AccessDenied:
        case EResult::InsufficientPrivilege:
            return RS_ERR_NOT_AUTHORIZED;
        case EResult::Timeout:
            return RS_ERR_TIMEOUT;
        case EResult::NoConnection:
        case EResult::ConnectFailed:
        case EResult::HandshakeFailed:
        case EResult::IOFailure:
        case EResult::RemoteDisconnect:
        case EResult::ServiceUnavailable:
        case EResult::TryAnotherCM:
            return RS_ERR_NETWORK;
        case EResult::NotLoggedOn:
        case EResult::Revoked:
        case EResult::Expired:
        case EResult::InvalidPassword:
        case EResult::AccountDisabled:
        case EResult::AccountLockedDown:
            return RS_ERR_AUTH_REQUIRED;
        case EResult::RateLimitExceeded:
        case EResult::LimitExceeded:
            return RS_ERR_RATE_LIMITED;
        default:
            return RS_ERR_NOT_AUTHORIZED;
    }
}

bool eresult_invalidates_credentials(EResult result) noexcept {
    switch (result) {
        case EResult::Expired:
        case EResult::Revoked:
        case EResult::InvalidPassword:
        case EResult::AccountDisabled:
        case EResult::AccountLockedDown:
            return true;
        default:
            return false;
    }
}

bool eresult_is_remote_kick(EResult result) noexcept {
    switch (result) {
        case EResult::LoggedInElsewhere:
        case EResult::AlreadyLoggedInElsewhere:
        case EResult::LogonSessionReplaced:
            return true;
        default:
            return false;
    }
}

bool eresult_is_startup_transient(EResult result) noexcept {
    switch (result) {
        case EResult::NoConnection:
        case EResult::Timeout:
        case EResult::ConnectFailed:
        case EResult::ServiceUnavailable:
        case EResult::TryAnotherCM:
        case EResult::IOFailure:
        case EResult::RemoteDisconnect:
            return true;
        default:
            return false;
    }
}

const char* logoff_reason_code(EResult result, bool rejected_logon) noexcept {
    if (!rejected_logon) {
        switch (result) {
            case EResult::Expired: return "session_expired";
            case EResult::Revoked: return "server_session_revoked";
            case EResult::InvalidPassword: return "server_session_rejected";
            case EResult::AccountDisabled: return "account_disabled";
            case EResult::AccountLockedDown: return "account_locked";
            default: break;
        }
    }
    switch (result) {
        case EResult::Revoked: return "revoked";
        case EResult::Expired: return "expired";
        case EResult::InvalidPassword: return "invalid_password";
        case EResult::LogonSessionReplaced: return "session_replaced";
        case EResult::LoggedInElsewhere:
        case EResult::AlreadyLoggedInElsewhere: return "logged_in_elsewhere";
        default:
            return (rejected_logon && eresult_invalidates_credentials(result))
                ? "credentials_rejected"
                : "server_logoff";
    }
}

rs_result_info_t make_result_info(
    rs_error_t error,
    uint32_t steam_eresult,
    rs_failure_reason_t reason,
    uint32_t retry_after_sec,
    std::string_view detail_code) noexcept {
    rs_result_info_t info{};
    info.error = error;
    info.steam_eresult = steam_eresult;
    info.reason_enum = reason;
    info.retry_after_sec = retry_after_sec;
    copy_bounded(info.detail_code, detail_code);
    return info;
}

} // namespace readysteam::core

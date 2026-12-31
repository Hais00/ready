/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * A title is signed by its maker and started by Ready's session host. The service knows it
 * by what the kernel and the Security framework say of that very execution, held against
 * the code directory hash that Ready read from the file it was about to start. */
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include "Join.h"

static inline bool rk_parse_cdhash(const char *text, unsigned char hash[RK_CODE_HASH])
{
    if (strlen(text) != 2 * RK_CODE_HASH) return false;
    for (unsigned i = 0; i < RK_CODE_HASH; ++i) {
        unsigned value = 0;
        for (unsigned j = 0; j < 2; ++j) {
            unsigned c = (unsigned char)text[2 * i + j];
            if (c >= '0' && c <= '9') c -= '0';
            else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
            else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
            else return false;
            value = (value << 4) | c;
        }
        hash[i] = (unsigned char)value;
    }
    const unsigned char zero[RK_CODE_HASH] = {0};
    return timingsafe_bcmp(hash, zero, sizeof(zero)) != 0;
}

static inline void rk_cf_release(CFTypeRef object)
{
    if (object) CFRelease(object);
}

/* The same text, whether an accent is part of its letter or a character of its own. */
static inline bool rk_same_text(const char *a, const char *b)
{
    CFStringRef one = CFStringCreateWithCString(NULL, a, kCFStringEncodingUTF8);
    CFStringRef two = CFStringCreateWithCString(NULL, b, kCFStringEncodingUTF8);
    const bool same = one && two && CFStringCompare(one, two, kCFCompareNonliteral) == kCFCompareEqualTo;
    rk_cf_release(one);
    rk_cf_release(two);
    return same;
}

/* An ordinary file by its canonical path, which goes to `path` in the kernel's own spelling:
 * Foundation writes every argument of a program with its accents apart, whatever the disk has.
 * Whose file it is and who may write it does not matter: only the code that runs is admitted,
 * and that is known by its hash. */
static inline bool rk_title_file(const char *asked, char path[PATH_MAX])
{
    struct stat file;
    return asked[0] == '/' && realpath(asked, path) && (!strcmp(asked, path) || rk_same_text(asked, path)) &&
           !lstat(path, &file) && S_ISREG(file.st_mode) && !(file.st_mode & (S_ISUID | S_ISGID)) && !access(path, X_OK);
}

/* The hash of the slice that runs, from the kernel. */
static inline bool rk_running_hash(const audit_token_t *who, const unsigned char hash[RK_CODE_HASH])
{
    enum { CDHASH = 5 };
    audit_token_t token = *who;
    unsigned char now[RK_CODE_HASH];
    return !csops_audittoken((pid_t)token.val[5], CDHASH, now, sizeof(now), &token) && !timingsafe_bcmp(now, hash, sizeof(now));
}

/* Dynamic validity: the kernel's state of the process and the signature of the file it came
 * from, which must still be the same code. Any signature will do, also one made ad hoc. */
static inline bool rk_signed_guest(const audit_token_t *who, const char *path, const unsigned char hash[RK_CODE_HASH])
{
    CFDataRef key = CFDataCreate(NULL, (const UInt8 *)who, sizeof(*who));
    const void *keys[] = {kSecGuestAttributeAudit}, *values[] = {key};
    CFDictionaryRef guest = key ? CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                     &kCFTypeDictionaryValueCallBacks) : NULL;
    SecCodeRef code = NULL;
    CFDictionaryRef info = NULL;
    bool ok = guest && SecCodeCopyGuestWithAttributes(NULL, guest, kSecCSDefaultFlags, &code) == errSecSuccess &&
        SecCodeCheckValidity(code, kSecCSNoNetworkAccess, NULL) == errSecSuccess &&
        SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) == errSecSuccess;
    if (ok) {
        CFTypeRef unique = CFDictionaryGetValue(info, kSecCodeInfoUnique);
        CFTypeRef file = CFDictionaryGetValue(info, kSecCodeInfoMainExecutable);
        char named[PATH_MAX], actual[PATH_MAX];
        ok = unique && CFGetTypeID(unique) == CFDataGetTypeID() && CFDataGetLength(unique) == RK_CODE_HASH &&
            !timingsafe_bcmp(CFDataGetBytePtr(unique), hash, RK_CODE_HASH) &&
            file && CFGetTypeID(file) == CFURLGetTypeID() &&
            CFURLGetFileSystemRepresentation(file, true, (UInt8 *)named, sizeof(named)) &&
            realpath(named, actual) && !strcmp(actual, path);
    }
    rk_cf_release(info);
    rk_cf_release(code);
    rk_cf_release(guest);
    rk_cf_release(key);
    return ok;
}

/* The kernel is asked before and after the framework, by the same token: all the answers
 * are about one execution, and none about a process that got its number. */
static inline bool rk_running_title(const audit_token_t *who, const char *path, const unsigned char hash[RK_CODE_HASH])
{
    return rk_running(who, path) && rk_running_hash(who, hash) && rk_signed_guest(who, path, hash) &&
           rk_running_hash(who, hash) && rk_running(who, path);
}

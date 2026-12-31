// SPDX-License-Identifier: GPL-3.0-only
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <LocalAuthentication/LocalAuthentication.h>
#include <string>

// This process never receives the store's login or the launcher's OAuth secret.
// Read the separate EAS deployment configuration only when already permitted.
std::string readDeployment(const std::string& deployment) {
    @autoreleasepool {
        LAContext *context = [[[LAContext alloc] init] autorelease];
        context.interactionNotAllowed = YES;
        NSString *item = @"social-client";
        if (!deployment.empty()) item = [item stringByAppendingFormat:@":%s", deployment.c_str()];
        NSDictionary *query = @{
            (id)kSecClass: (id)kSecClassGenericPassword,
            (id)kSecAttrService: @"app.ready.epic.eos",
            (id)kSecAttrAccount: item,
            (id)kSecReturnData: @YES,
            (id)kSecMatchLimit: (id)kSecMatchLimitOne,
            (id)kSecUseAuthenticationContext: context
        };
        CFTypeRef value = nullptr;
        if (SecItemCopyMatching((CFDictionaryRef)query, &value) != errSecSuccess) return {};
        NSData *data = (NSData *)value;
        std::string result;
        if (data.length && data.length <= 16384)
            result.assign(static_cast<const char *>(data.bytes), data.length);
        CFRelease(value);
        return result;
    }
}

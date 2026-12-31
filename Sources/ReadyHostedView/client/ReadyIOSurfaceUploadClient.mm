/* SPDX-License-Identifier: GPL-3.0-only */
#import "ReadyIOSurfaceUploadClient.h"

#include "ready_iosurface_upload_client.h"

#import <CoreFoundation/CoreFoundation.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>

namespace {

NSError *configurationError(NSInteger code, NSString *description) {
    return [NSError errorWithDomain:@"ReadyIOSurfaceUploadClient" code:code
        userInfo:@{NSLocalizedDescriptionKey: description}];
}

NSNumber *numberFor(NSDictionary<NSString *, id> *values, NSString *key) {
    id value = values[key];
    if (![value isKindOfClass:NSNumber.class]) return nil;
    const CFTypeID typeID = CFGetTypeID((__bridge CFTypeRef)value);
    if (typeID == CFBooleanGetTypeID() || typeID != CFNumberGetTypeID() ||
        CFNumberIsFloatType((__bridge CFNumberRef)value))
        return nil;
    return (NSNumber *)value;
}

NSString *stringFor(NSDictionary<NSString *, id> *values, NSString *key) {
    id value = values[key];
    if (![value isKindOfClass:NSString.class]) return nil;
    NSString *result = (NSString *)value;
    return result.length && ![result containsString:@"\0"] ? result : nil;
}

bool readUnsignedInteger(NSDictionary<NSString *, id> *values, NSString *key,
                         uint64_t maximum, uint64_t *output) {
    NSNumber *number = numberFor(values, key);
    if (!number || !output) return false;
    const char type = number.objCType[0];
    if ((type == 'c' || type == 's' || type == 'i' || type == 'l' || type == 'q') &&
        number.longLongValue < 0)
        return false;
    if ([number compare:[NSNumber numberWithUnsignedLongLong:maximum]] == NSOrderedDescending)
        return false;
    *output = number.unsignedLongLongValue;
    return true;
}

bool assignUInt32(NSDictionary<NSString *, id> *values, NSString *key,
                  uint32_t *output) {
    uint64_t value = 0;
    if (!output || !readUnsignedInteger(values, key, UINT32_MAX, &value)) return false;
    *output = static_cast<uint32_t>(value);
    return true;
}

bool assignUInt64(NSDictionary<NSString *, id> *values, NSString *key,
                  uint64_t *output) {
    return output && readUnsignedInteger(values, key, UINT64_MAX, output);
}

BOOL copyString(NSString *value, char *destination, size_t capacity) {
    if (!value || !destination || capacity == 0) return NO;
    NSData *utf8 = [value dataUsingEncoding:NSUTF8StringEncoding];
    if (!utf8 || utf8.length == 0 || utf8.length >= capacity ||
        std::memchr(utf8.bytes, 0, utf8.length)) return NO;
    std::memset(destination, 0, capacity);
    std::memcpy(destination, utf8.bytes, utf8.length);
    return YES;
}

BOOL parseHex(NSString *value, uint8_t *destination, size_t byteCount) {
    if (!value || !destination || value.length != byteCount * 2) return NO;
    auto nibble = [](unichar c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t index = 0; index < byteCount; ++index) {
        const int high = nibble([value characterAtIndex:index * 2]);
        const int low = nibble([value characterAtIndex:index * 2 + 1]);
        if (high < 0 || low < 0) return NO;
        destination[index] = static_cast<uint8_t>((high << 4) | low);
    }
    return YES;
}

bool isAllZero(const uint8_t *bytes, size_t length) {
    uint8_t aggregate = 0;
    for (size_t index = 0; index < length; ++index) aggregate |= bytes[index];
    return aggregate == 0;
}

NSLock *quarantinedClientOwnerLock;
NSMutableSet<ReadyIOSurfaceUploadClient *> *quarantinedClientOwners;
dispatch_once_t quarantinedClientOwnersOnce;

void initializeQuarantinedClientOwners() {
    dispatch_once(&quarantinedClientOwnersOnce, ^{
        quarantinedClientOwnerLock = [[NSLock alloc] init];
        quarantinedClientOwners = [[NSMutableSet alloc] init];
    });
}

void retainQuarantinedClientOwner(ReadyIOSurfaceUploadClient *client) {
    initializeQuarantinedClientOwners();
    [quarantinedClientOwnerLock lock];
    [quarantinedClientOwners addObject:client];
    [quarantinedClientOwnerLock unlock];
}

void releaseQuarantinedClientOwner(ReadyIOSurfaceUploadClient *client) {
    initializeQuarantinedClientOwners();
    [quarantinedClientOwnerLock lock];
    [quarantinedClientOwners removeObject:client];
    [quarantinedClientOwnerLock unlock];
}

bool fillBootstrapConfiguration(NSDictionary<NSString *, id> *values,
                                ReadyIOSurfaceUploadClientConfig *config,
                                NSString **failure) {
    static NSSet<NSString *> *expectedKeys;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        expectedKeys = [NSSet setWithArray:@[
            @"serviceBinaryPath", @"serviceBinarySHA256", @"mode", @"capabilityFlags",
            @"sessionID", @"contextGeneration", @"connectionGeneration", @"controlSessionID",
            @"serverGeneration", @"outputGeneration", @"expectedDeviceUUID", @"expectedVendorID",
            @"expectedDeviceType", @"queueFamilyIndex", @"width", @"height", @"pixelFormat",
            @"iosurfacePixelFormat", @"presentationExport", @"maximumInflight", @"maximumFrameBytes",
            @"sourceMetalRegistryID", @"privateLoaderPath", @"privateLoaderSHA256", @"privateICDPath",
            @"privateICDSHA256", @"privateICDManifestPath", @"privateICDManifestSHA256",
            @"rpcSendTimeoutMs", @"rpcReplyTimeoutMs", @"stopTimeoutMs",
        ]];
    });
    if (!values || !config || !failure ||
        ![[NSSet setWithArray:values.allKeys] isEqualToSet:expectedKeys]) {
        if (failure) *failure = @"Frame uploader configuration has missing or unknown keys.";
        return false;
    }

    const auto mode = stringFor(values, @"mode");
    if ([mode isEqualToString:@"explicitCpuDiagnostic"])
        config->service.mode = READY_IOSURFACE_UPLOAD_MODE_EXPLICIT_CPU_DIAGNOSTIC;
    else {
        *failure = @"Uploader mode must be explicitCpuDiagnostic.";
        return false;
    }

    const auto servicePath = stringFor(values, @"serviceBinaryPath");
    const auto serviceHash = stringFor(values, @"serviceBinarySHA256");
    if (!copyString(servicePath, config->service_binary_path, sizeof(config->service_binary_path)) ||
        !copyString(serviceHash, config->service_binary_sha256,
                    sizeof(config->service_binary_sha256))) {
        *failure = @"Uploader service binary identity is invalid."; return false;
    }

    config->struct_size = sizeof(*config);
    if (!assignUInt32(values, @"rpcSendTimeoutMs", &config->rpc_send_timeout_ms) ||
        !assignUInt32(values, @"rpcReplyTimeoutMs", &config->rpc_reply_timeout_ms) ||
        !assignUInt32(values, @"stopTimeoutMs", &config->stop_timeout_ms) ||
        !assignUInt32(values, @"capabilityFlags", &config->service.capability_flags) ||
        !assignUInt64(values, @"contextGeneration", &config->service.context_generation) ||
        !assignUInt64(values, @"connectionGeneration", &config->service.connection_generation) ||
        !assignUInt64(values, @"controlSessionID", &config->service.control_session_id) ||
        !assignUInt64(values, @"serverGeneration", &config->service.server_generation) ||
        !assignUInt64(values, @"outputGeneration", &config->service.output_generation) ||
        !assignUInt32(values, @"expectedVendorID", &config->service.expected_vendor_id) ||
        !assignUInt32(values, @"expectedDeviceType", &config->service.expected_device_type) ||
        !assignUInt32(values, @"queueFamilyIndex", &config->service.queue_family_index) ||
        !assignUInt32(values, @"width", &config->service.width) ||
        !assignUInt32(values, @"height", &config->service.height) ||
        !assignUInt32(values, @"maximumInflight", &config->service.maximum_inflight) ||
        !assignUInt64(values, @"maximumFrameBytes", &config->service.maximum_frame_bytes) ||
        !assignUInt64(values, @"sourceMetalRegistryID",
                      &config->service.expected_source_metal_registry_id) ||
        !assignUInt32(values, @"presentationExport", &config->service.presentation_export)) {
        *failure = @"Uploader configuration contains a missing, negative, fractional, or out-of-range integer.";
        return false;
    }
    config->service.struct_size = sizeof(config->service);
    config->service.version = READY_IOSURFACE_UPLOAD_VERSION;

    const auto session = stringFor(values, @"sessionID");
    const auto uuid = stringFor(values, @"expectedDeviceUUID");
    if (!parseHex(session, config->service.session_id, sizeof(config->service.session_id)) ||
        !parseHex(uuid, config->service.expected_device_uuid,
                  sizeof(config->service.expected_device_uuid)) ||
        isAllZero(config->service.session_id, sizeof(config->service.session_id)) ||
        isAllZero(config->service.expected_device_uuid,
                  sizeof(config->service.expected_device_uuid))) {
        *failure = @"Uploader session UUID/device UUID is invalid."; return false;
    }

    const auto format = stringFor(values, @"pixelFormat");
    if ([format isEqualToString:@"Rgba8Unorm"])
        config->service.pixel_format = READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_UNORM;
    else if ([format isEqualToString:@"Rgba8Srgb"])
        config->service.pixel_format = READY_IOSURFACE_UPLOAD_FORMAT_RGBA8_SRGB;
    else if ([format isEqualToString:@"Bgra8Unorm"])
        config->service.pixel_format = READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_UNORM;
    else if ([format isEqualToString:@"Bgra8Srgb"])
        config->service.pixel_format = READY_IOSURFACE_UPLOAD_FORMAT_BGRA8_SRGB;
    else {
        *failure = @"Uploader format is unsupported; HDR/EDR and unknown formats are rejected.";
        return false;
    }
    const auto iosurfaceFormat = stringFor(values, @"iosurfacePixelFormat");
    if ([iosurfaceFormat isEqualToString:@"BGRA"])
        config->service.iosurface_pixel_format = static_cast<uint32_t>('BGRA');
    else if ([iosurfaceFormat isEqualToString:@"RGBA"])
        config->service.iosurface_pixel_format = static_cast<uint32_t>('RGBA');
    else {
        *failure = @"IOSurface pixel format must explicitly be BGRA or RGBA.";
        return false;
    }

    const struct {
        NSString *key;
        char *target;
        size_t capacity;
    } strings[] = {
        {@"privateLoaderPath", config->service.private_loader_path, sizeof(config->service.private_loader_path)},
        {@"privateLoaderSHA256", config->service.private_loader_sha256, sizeof(config->service.private_loader_sha256)},
        {@"privateICDPath", config->service.private_icd_path, sizeof(config->service.private_icd_path)},
        {@"privateICDSHA256", config->service.private_icd_sha256, sizeof(config->service.private_icd_sha256)},
        {@"privateICDManifestPath", config->service.private_icd_manifest_path, sizeof(config->service.private_icd_manifest_path)},
        {@"privateICDManifestSHA256", config->service.private_icd_manifest_sha256, sizeof(config->service.private_icd_manifest_sha256)},
    };
    for (const auto &entry : strings) {
        if (!copyString(stringFor(values, entry.key), entry.target, entry.capacity)) {
            *failure = [NSString stringWithFormat:@"Invalid uploader configuration field %@.", entry.key];
            return false;
        }
    }
    return true;
}

} // namespace

@interface ReadyIOSurfaceUploadClient () {
@private
    ReadyIOSurfaceUploadClientRef _client;
    RHGHostRef _registeredHost;
    std::mutex _lifecycleMutex;
    std::condition_variable _lifecycleCondition;
    uint32_t _activeClientAPIs;
    bool _attachInProgress;
    bool _stopOwner;
    bool _closing;
    bool _drained;
    bool _startupQuarantined;
}
- (ReadyIOSurfaceUploadClientRef)beginClientUse;
- (void)endClientUse;
- (void)scheduleQuarantinedCleanup;
@end

@implementation ReadyIOSurfaceUploadClient

- (nullable instancetype)initWithConfiguration:(NSDictionary<NSString *,id> *)configuration
                                          error:(NSError **)error {
    if ((self = [super init])) {
        ReadyIOSurfaceUploadClientConfig config{};
        NSString *failure = nil;
        if (!fillBootstrapConfiguration(configuration, &config, &failure)) {
            if (error) *error = configurationError(1, failure ?: @"Invalid uploader config.");
            return nil;
        }
        const ReadyIOSurfaceUploadStatus status =
            ready_iosurface_upload_client_create(&config, &_client);
        if (status == READY_IOSURFACE_UPLOAD_OK && _client) {
            return self;
        }
        if (status == READY_IOSURFACE_UPLOAD_QUARANTINED && _client) {
            // The C client owns a child it could not yet reap. Keep an explicit
            // Objective-C owner and retry only its failed-start teardown; nil
            // must never imply that no helper is still alive.
            _startupQuarantined = true;
            _closing = true;
            retainQuarantinedClientOwner(self);
            [self scheduleQuarantinedCleanup];
            return self;
        }
        if (!_client || status != READY_IOSURFACE_UPLOAD_OK) {
            if (error) *error = configurationError(static_cast<NSInteger>(status),
                @"Private x86_64 uploader did not authenticate/initialize.");
            return nil;
        }
    }
    return self;
}

- (ReadyIOSurfaceUploadClientRef)beginClientUse {
    std::lock_guard<std::mutex> lock(_lifecycleMutex);
    if (!_client || _closing || _drained || _startupQuarantined ||
        _activeClientAPIs == UINT32_MAX) return nullptr;
    ++_activeClientAPIs;
    return _client;
}

- (BOOL)readyForFrameHandoff {
    std::lock_guard<std::mutex> lock(_lifecycleMutex);
    return _client && !_closing && !_drained && !_startupQuarantined;
}

- (void)scheduleQuarantinedCleanup {
    __weak ReadyIOSurfaceUploadClient *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.25 * NSEC_PER_SEC)),
                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        ReadyIOSurfaceUploadClient *client = weakSelf;
        if (!client) return;
        if ([client stopAndDestroyAfterHostCallbacksStoppedWithTimeoutMilliseconds:5000]) {
            releaseQuarantinedClientOwner(client);
            return;
        }
        [client scheduleQuarantinedCleanup];
    });
}

- (void)endClientUse {
    std::lock_guard<std::mutex> lock(_lifecycleMutex);
    if (_activeClientAPIs) --_activeClientAPIs;
    _lifecycleCondition.notify_all();
}

- (BOOL)attachToWineHost:(RHGHostRef)host {
    if (!host) return NO;
    ReadyIOSurfaceUploadClientRef client = nullptr;
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (!_client || _closing || _drained || _startupQuarantined ||
            _registeredHost || _attachInProgress || _stopOwner)
            return NO;
        _attachInProgress = true;
        ++_activeClientAPIs;
        client = _client;
    }
    // This API is main-thread-only and can synchronously enter ReadyHostedView;
    // never hold the lifecycle mutex across it.
    const bool attached = RHGHostEnableWineExternalFrameOutput(
        host, client, ready_iosurface_upload_client_frame_handoff_callback);
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (attached) _registeredHost = host;
        _attachInProgress = false;
        if (_activeClientAPIs) --_activeClientAPIs;
        _lifecycleCondition.notify_all();
    }
    return attached;
}

- (BOOL)waitForFirstOwnedCopyWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds {
    ReadyIOSurfaceUploadClientRef client = [self beginClientUse];
    if (!client) return NO;
    const ReadyIOSurfaceUploadStatus status =
        ready_iosurface_upload_client_wait_for_first_owned_copy(client, timeoutMilliseconds);
    [self endClientUse];
    return status == READY_IOSURFACE_UPLOAD_OK;
}

- (BOOL)physicalOutputProven {
    return NO;
}

- (NSDictionary<NSString *,NSNumber *> *)statistics {
    ReadyIOSurfaceUploadClientRef client = [self beginClientUse];
    if (!client) return @{};
    ReadyIOSurfaceUploadClientStats stats{};
    stats.struct_size = sizeof(stats);
    if (ready_iosurface_upload_client_get_stats(client, &stats) != READY_IOSURFACE_UPLOAD_OK) {
        [self endClientUse];
        return @{};
    }
    [self endClientUse];
    return @{@"callbacksStarted": @(stats.callbacks_started),
             @"acceptedAfterOwnedCopy": @(stats.accepted_after_owned_copy),
             @"retryNoCopy": @(stats.retry_no_copy),
             @"stoppedOrRejected": @(stats.stopped_or_rejected),
             @"bytesAcknowledgedCopied": @(stats.bytes_acknowledged_copied),
             @"lastFrameID": @(stats.last_frame_id),
             @"state": @(stats.state),
             @"physicalOutputProven": @NO};
}

- (BOOL)stopAndDrainWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds
                                      error:(NSError **)error {
    ReadyIOSurfaceUploadClientRef client = nullptr;
    RHGHostRef host = nullptr;
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (!_client || _drained) return YES;
        if (_stopOwner || _attachInProgress) {
            if (error) *error = configurationError(READY_IOSURFACE_UPLOAD_BUSY,
                @"Another host/client operation owns the stop barrier.");
            return NO;
        }
        _stopOwner = true;
        _closing = true;
        client = _client;
        host = _registeredHost;
    }
    bool hostDrained = true;
    if (host) hostDrained = RHGHostStopAndWaitExternalFrames(host, timeoutMilliseconds);
    if (hostDrained) {
        std::unique_lock<std::mutex> lock(_lifecycleMutex);
        if (_registeredHost == host) _registeredHost = nullptr;
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMilliseconds);
        while (_activeClientAPIs != 0) {
            if (_lifecycleCondition.wait_until(lock, deadline) == std::cv_status::timeout &&
                _activeClientAPIs != 0) {
                _stopOwner = false;
                _lifecycleCondition.notify_all();
                if (error) *error = configurationError(READY_IOSURFACE_UPLOAD_BUSY,
                    @"Uploader API calls have not retired; keep the callback context alive.");
                return NO;
            }
        }
        lock.unlock();
    }
    if (!hostDrained) {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        _stopOwner = false;
        _lifecycleCondition.notify_all();
        if (error) *error = configurationError(READY_IOSURFACE_UPLOAD_BUSY,
            @"Wine frame callbacks did not drain; keep the client context alive.");
        return NO;
    }
    // All wrapper API borrows and host callbacks are now drained. Call the C
    // client without the wrapper lock; its final destroy uses a separate owner.
    const ReadyIOSurfaceUploadStatus status =
        ready_iosurface_upload_client_stop_and_drain(client, timeoutMilliseconds);
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        _stopOwner = false;
        if (status == READY_IOSURFACE_UPLOAD_OK) _drained = true;
        _lifecycleCondition.notify_all();
    }
    if (status == READY_IOSURFACE_UPLOAD_OK) return YES;
    if (error) *error = configurationError(static_cast<NSInteger>(status),
        @"The IOSurface uploader has not completed its bounded stop/drain barrier.");
    return NO;
}

- (BOOL)stopAndDestroyAfterHostCallbacksStoppedWithTimeoutMilliseconds:(uint32_t)timeoutMilliseconds {
    if (![self stopAndDrainWithTimeoutMilliseconds:timeoutMilliseconds error:nil]) return NO;
    const BOOL destroyed = [self destroyAfterHostCallbacksStopped:nil];
    if (destroyed && _startupQuarantined) releaseQuarantinedClientOwner(self);
    return destroyed;
}

- (BOOL)destroyAfterHostCallbacksStopped:(NSError **)error {
    ReadyIOSurfaceUploadClientRef client = nullptr;
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (!_client) return YES;
        if (_registeredHost || !_drained || _activeClientAPIs != 0 || _stopOwner || _attachInProgress) {
            if (error) *error = configurationError(READY_IOSURFACE_UPLOAD_BUSY,
                @"Host callback, wrapper API, or receiver drain still owns the client context.");
            return NO;
        }
        _stopOwner = true;
        client = _client;
    }
    ReadyIOSurfaceUploadClientRef retiring = client;
    const ReadyIOSurfaceUploadStatus status =
        ready_iosurface_upload_client_destroy(&retiring);
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        if (status == READY_IOSURFACE_UPLOAD_OK && _client == client) {
            _client = nullptr;
            _drained = true;
        }
        _stopOwner = false;
        _lifecycleCondition.notify_all();
    }
    if (status == READY_IOSURFACE_UPLOAD_OK) return YES;
    if (error) *error = configurationError(static_cast<NSInteger>(status),
        @"Uploader callback/receiver ownership remains busy; retain the lease and retry.");
    return NO;
}

- (void)dealloc {
    bool hasClient = false;
    {
        std::lock_guard<std::mutex> lock(_lifecycleMutex);
        hasClient = _client != nullptr;
    }
    if (hasClient) {
        // Teardown must be owned by SessionLocalAppleExternalOutputLease or
        // the hosted-controller barrier. Dealloc may run on AppKit's main
        // thread, so it never calls into RHGHostStopAndWait or Vulkan here.
        // Intentionally leave the C client/context allocated if its owner
        // violated the explicit stop contract; do not resurrect an object from
        // dealloc. Failed-start clients are retained earlier in init.
        std::fprintf(stderr, "READY_IOSURFACE_UPLOAD_CONTEXT_QUARANTINED=1\n");
    }
}

@end

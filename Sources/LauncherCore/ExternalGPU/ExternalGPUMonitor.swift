// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import IOKit

/// Production IOKit hardware monitor for tunnelled PCI display controllers.
public final class ExternalGPUMonitor: ExternalGPUMonitoring {
    /// In macOS SDK, kIOMessageServiceIsTerminated expands to `iokit_common_msg(0x010)`.
    /// The Swift Clang importer rejects the macro due to signed bitwise operations in err_system(0x38).
    /// Numerical value: (0x38 << 26) | (0 << 14) | 0x010 = 0xe0000010.
    private static let kIOMessageServiceIsTerminated: UInt32 = 0xe000_0010

    private let lock = NSLock()
    private let internalQueue = DispatchQueue(label: "com.ready.launcher.egpu.internal", qos: .userInitiated)
    private let delegateQueue: DispatchQueue

    public weak var delegate: ExternalGPULifecycleDelegate?

    private var notifyPort: IONotificationPortRef?
    private var arrivalIterator: io_iterator_t = 0
    private var deviceInterestNotifier: io_object_t = 0
    private var bridgeInterestNotifier: io_object_t = 0
    private var _activeDevice: ExternalGPUDeviceInfo?

    public var isConnected: Bool {
        lock.lock()
        defer { lock.unlock() }
        return _activeDevice != nil
    }

    public var connectedDevice: ExternalGPUDeviceInfo? {
        lock.lock()
        defer { lock.unlock() }
        return _activeDevice
    }

    public func supports(_ device: ExternalGPUDeviceInfo) -> Bool {
        device.isTunnelled
    }

    public init(delegateQueue: DispatchQueue = .main) {
        self.delegateQueue = delegateQueue
    }

    deinit {
        stopMonitoring()
    }

    /// Starts asynchronous IOKit monitoring for external GPU arrival and departure.
    public func startMonitoring() throws {
        internalQueue.sync {
            guard notifyPort == nil else { return }

            guard let port = IONotificationPortCreate(kIOMainPortDefault) else {
                return
            }
            self.notifyPort = port
            IONotificationPortSetDispatchQueue(port, internalQueue)

            guard let matchingDict = IOServiceMatching("IOPCIDevice") as NSMutableDictionary? else {
                return
            }
            matchingDict["IOPropertyMatch"] = ["IOPCITunnelled": true]

            let refCon = Unmanaged.passUnretained(self).toOpaque()

            let matchingCallback: IOServiceMatchingCallback = { (refcon, iterator) in
                guard let refcon = refcon else { return }
                let monitor = Unmanaged<ExternalGPUMonitor>.fromOpaque(refcon).takeUnretainedValue()
                monitor.processArrivalIterator(iterator)
            }

            // Note: IOServiceAddMatchingNotification consumes a +1 reference to matchingDict.
            let kr = IOServiceAddMatchingNotification(
                port,
                kIOFirstMatchNotification,
                matchingDict as CFDictionary,
                matchingCallback,
                refCon,
                &arrivalIterator
            )

            guard kr == KERN_SUCCESS else { return }

            // CRITICAL: Drain iterator immediately to discover any already-connected device
            // AND to arm the notification mechanism in the kernel.
            processArrivalIterator(arrivalIterator)
        }
    }

    /// Stops monitoring and cleanly deallocates all Mach ports and notification handles.
    public func stopMonitoring() {
        internalQueue.sync {
            cleanupNotifiers()
            if arrivalIterator != 0 {
                IOObjectRelease(arrivalIterator)
                arrivalIterator = 0
            }
            if let port = notifyPort {
                IONotificationPortDestroy(port)
                notifyPort = nil
            }
            lock.lock()
            _activeDevice = nil
            lock.unlock()
        }
    }

    private func cleanupNotifiers() {
        if deviceInterestNotifier != 0 {
            IOObjectRelease(deviceInterestNotifier)
            deviceInterestNotifier = 0
        }
        if bridgeInterestNotifier != 0 {
            IOObjectRelease(bridgeInterestNotifier)
            bridgeInterestNotifier = 0
        }
    }

    private func processArrivalIterator(_ iterator: io_iterator_t) {
        var service = IOIteratorNext(iterator)
        while service != 0 {
            defer {
                IOObjectRelease(service)
                service = IOIteratorNext(iterator)
            }

            lock.lock()
            let hasDevice = (_activeDevice != nil)
            lock.unlock()

            if hasDevice { continue }

            if let info = Self.inspectDevice(service), supports(info) {
                lock.lock()
                _activeDevice = info
                lock.unlock()

                armDepartureNotifications(for: service)

                let dev = info
                delegateQueue.async { [weak self] in
                    self?.delegate?.externalGPUDidConnect(device: dev)
                }
            }
        }
    }

    /// Enumerate physical display controllers even when no driver has matched.
    public static func connectedHardware() -> [ExternalGPUDeviceInfo] {
        guard let matching = IOServiceMatching("IOPCIDevice") else { return [] }
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iterator) == KERN_SUCCESS
        else { return [] }
        defer { IOObjectRelease(iterator) }
        var devices: [ExternalGPUDeviceInfo] = []
        while case let service = IOIteratorNext(iterator), service != 0 {
            if let device = inspectDevice(service) { devices.append(device) }
            IOObjectRelease(service)
        }
        return devices.sorted { $0.pciRegistryID < $1.pciRegistryID }
    }

    private static func inspectDevice(_ service: io_service_t) -> ExternalGPUDeviceInfo? {
        var regID: UInt64 = 0
        guard IORegistryEntryGetRegistryEntryID(service, &regID) == KERN_SUCCESS, regID != 0 else { return nil }

        func readProperty(_ name: String) -> Any? {
            return IORegistryEntryCreateCFProperty(service, name as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
        }

        func readUInt32(_ name: String) -> UInt32 {
            let val = readProperty(name)
            if let data = val as? Data, data.count >= 2 {
                return data.withUnsafeBytes { ptr in
                    data.count >= 4 ? ptr.loadUnaligned(as: UInt32.self) : UInt32(ptr.loadUnaligned(as: UInt16.self))
                }
            } else if let num = val as? NSNumber {
                return num.uint32Value
            }
            return 0
        }

        let vendor = readUInt32("vendor-id")
        let devID = readUInt32("device-id")
        let classCode = readUInt32("class-code")
        let tunnelled = (readProperty("IOPCITunnelled") as? Bool) ?? false

        guard vendor > 0, devID > 0, classCode >> 16 == 0x03, tunnelled else {
            return nil
        }

        var pciBus: UInt32 = 0
        if let pciDebug = readProperty("pcidebug") as? String,
           let firstPart = pciDebug.split(separator: ":").first,
           let parsedBus = UInt32(firstPart) {
            pciBus = parsedBus
        }

        var pciSlot = "Thunderbolt"
        var curr: io_registry_entry_t = service
        IOObjectRetain(curr)
        while curr != 0 {
            if let slotVal = IORegistryEntryCreateCFProperty(curr, "AAPL,slot-name" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() {
                if let s = slotVal as? String {
                    pciSlot = s.trimmingCharacters(in: CharacterSet(["\0", " "]))
                    IOObjectRelease(curr)
                    break
                } else if let d = slotVal as? Data, let s = String(data: d, encoding: .utf8) {
                    pciSlot = s.trimmingCharacters(in: CharacterSet(["\0", " "]))
                    IOObjectRelease(curr)
                    break
                }
            }
            var parent: io_registry_entry_t = 0
            let kr = IORegistryEntryGetParentEntry(curr, kIOServicePlane, &parent)
            IOObjectRelease(curr)
            if kr != KERN_SUCCESS || parent == 0 { break }
            curr = parent
        }

        return ExternalGPUDeviceInfo(
            vendorID: vendor,
            deviceID: devID,
            pciRegistryID: regID,
            pciBus: pciBus,
            pciSlot: pciSlot,
            isTunnelled: tunnelled
        )
    }

    private func armDepartureNotifications(for service: io_service_t) {
        guard let port = notifyPort else { return }
        let refCon = Unmanaged.passUnretained(self).toOpaque()

        let interestCallback: IOServiceInterestCallback = { (refcon, _, msgType, _) in
            guard let refcon = refcon else { return }
            let monitor = Unmanaged<ExternalGPUMonitor>.fromOpaque(refcon).takeUnretainedValue()
            monitor.handleInterestNotification(messageType: msgType)
        }

        // Register interest notification on the device itself
        IOServiceAddInterestNotification(
            port,
            service,
            kIOGeneralInterest,
            interestCallback,
            refCon,
            &deviceInterestNotifier
        )

        // Dual registration on immediate parent bridge to guarantee instantaneous surprise-unplug detection
        var parentBridge: io_registry_entry_t = 0
        if IORegistryEntryGetParentEntry(service, kIOServicePlane, &parentBridge) == KERN_SUCCESS, parentBridge != 0 {
            IOServiceAddInterestNotification(
                port,
                parentBridge,
                kIOGeneralInterest,
                interestCallback,
                refCon,
                &bridgeInterestNotifier
            )
            IOObjectRelease(parentBridge)
        }
    }

    private func handleInterestNotification(messageType: UInt32) {
        if messageType == Self.kIOMessageServiceIsTerminated {
            lock.lock()
            guard let disconnectedDevice = _activeDevice else {
                lock.unlock()
                return
            }
            _activeDevice = nil
            lock.unlock()

            cleanupNotifiers()

            delegateQueue.async { [weak self] in
                self?.delegate?.externalGPUDidDisconnect(device: disconnectedDevice)
            }
        }
    }
}

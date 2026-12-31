// SPDX-License-Identifier: GPL-3.0-only
import IOKit
import LauncherCore

/// Observes PCI arrivals and removals regardless of which driver has matched.
@MainActor
final class ExternalGPUHardwareObserver {
    private var port: IONotificationPortRef?
    private var iterators: [io_iterator_t] = []
    private var onChange: (([ExternalGPUDeviceInfo]) -> Void)?

    func start(onChange: @escaping ([ExternalGPUDeviceInfo]) -> Void) -> [ExternalGPUDeviceInfo] {
        stop()
        guard let port = IONotificationPortCreate(kIOMainPortDefault)
        else { return ExternalGPUMonitor.connectedHardware() }
        self.port = port
        self.onChange = onChange
        IONotificationPortSetDispatchQueue(port, .main)
        let context = Unmanaged.passUnretained(self).toOpaque()
        let callback: IOServiceMatchingCallback = { context, iterator in
            guard let context else { return }
            MainActor.assumeIsolated {
                let observer = Unmanaged<ExternalGPUHardwareObserver>.fromOpaque(context).takeUnretainedValue()
                observer.drain(iterator)
                observer.onChange?(ExternalGPUMonitor.connectedHardware())
            }
        }
        for notification in [kIOFirstMatchNotification, kIOTerminatedNotification] {
            var iterator: io_iterator_t = 0
            guard let matching = IOServiceMatching("IOPCIDevice"),
                  IOServiceAddMatchingNotification(port, notification, matching, callback,
                                                   context, &iterator) == KERN_SUCCESS else { continue }
            iterators.append(iterator)
            drain(iterator)
        }
        return ExternalGPUMonitor.connectedHardware()
    }

    func stop() {
        onChange = nil
        for iterator in iterators { IOObjectRelease(iterator) }
        iterators.removeAll()
        if let port {
            IONotificationPortDestroy(port)
            self.port = nil
        }
    }

    private func drain(_ iterator: io_iterator_t) {
        while case let service = IOIteratorNext(iterator), service != 0 {
            IOObjectRelease(service)
        }
    }
}

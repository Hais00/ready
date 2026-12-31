// SPDX-License-Identifier: GPL-3.0-only
// swiftc -enable-bare-slash-regex Sources/LauncherCore/ExternalGPU/OpenPCIRelease.swift Scripts/test_openpci_registration.swift -o /tmp/test-openpci
import Foundation

@main
enum OpenPCIRegistrationTest {
    static func main() {
        let enabled = "*\t*\t-\torg.openpci.driver (1.15/25)\tOpenPCI\t[activated enabled]"
        let previous = "\t\t-\torg.openpci.driver (1.8/14)\tOpenPCI\t[terminating for upgrade via delegate]"
        let unrelated = previous.replacingOccurrences(of: "org.openpci.driver", with: "com.example.driver")
        let installed = OpenPCIRegistration.installed(OpenPCIReleaseVersion(tag: "v1.15.25")!)
        let parse = OpenPCIRegistration.parse
        precondition(parse(enabled + "\n" + previous) == .finishingUpgrade)
        precondition(parse(previous + "\n" + enabled) == .finishingUpgrade)
        precondition(parse(previous) == .finishingUpgrade)
        precondition(parse(unrelated) == .missing)
        precondition(parse(unrelated + "\n" + enabled) == installed)
        precondition(parse(enabled) == installed)
        precondition(parse(enabled.replacingOccurrences(of: "activated enabled",
                                                        with: "activated waiting for user")) == .pending)
        let requested = OpenPCIReleaseVersion(tag: "v1.30.93")!
        let newRow = enabled.replacingOccurrences(of: "1.15/25", with: "1.30/93")
        precondition(OpenPCIActivation.completed(requested, registration: parse(newRow)) == .active)
        precondition(OpenPCIActivation.completed(requested, registration: parse(newRow + "\n" + previous)) == .restart)
        for state: OpenPCIRegistration? in [installed, .missing, .pending, nil] {
            precondition(OpenPCIActivation.completed(requested, registration: state) == .unconfirmed)
        }
        let results: [OpenPCIActivation] = [.active, .approval, .restart, .unconfirmed]
        let notices = results.map { $0.notice(for: requested) }
        precondition(Set(notices.map { $0.title }).count == results.count)
        precondition(notices.allSatisfy { $0.message.contains("1.30 (build 93)") })
        print("OpenPCI registration checks passed")
        if CommandLine.arguments.contains("--live") {
            let listing = FileHandle.standardInput.readDataToEndOfFile()
            print(parse(String(decoding: listing, as: UTF8.self)))
        }
    }
}

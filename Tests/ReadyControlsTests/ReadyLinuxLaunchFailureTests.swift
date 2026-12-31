// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import LauncherCore
@testable import ReadyLauncher

final class ReadyLinuxLaunchFailureTests: XCTestCase {
  func testPresentationDeadlinePreservesTheSupervisorResult() {
    var admission = ReadyLinuxLaunchAdmission(generation: UUID())
    XCTAssertEqual(admission.receive(.supervisorStarted), .pending)
    let timeout = "Ready non ha ricevuto un frame dalla sessione Linux."
    guard case .exited(let status) = admission.receive(.supervisorExited(208)) else {
      return XCTFail("L’uscita prima del primo frame deve concludere l’avvio.")
    }
    let failure = SessionManager.linuxStartupError(status, cancellation: (.presentationFailure, timeout))
    XCTAssertEqual(failure.localizedDescription, timeout + " La sessione Linux è terminata con codice 208.")
    XCTAssertEqual(admission.receive(.framePresented(admission.generation)), .pending)
  }

  func testPresentationFailureDoesNotInventAnErrorOrAReason() {
    let lost = "La sessione Linux ha perso il monitor esterno di Ready."
    XCTAssertEqual(SessionManager.linuxStartupError(0, cancellation: (.presentationFailure, lost))
      .localizedDescription, lost)
    XCTAssertEqual(SessionManager.linuxStartupError(137, cancellation: (.presentationFailure, lost))
      .localizedDescription, lost + " La sessione Linux è terminata con codice 137.")
  }

  func testIntentionalStopAndAccountChangeKeepTheirMessages() {
    XCTAssertEqual(SessionManager.linuxStartupError(137, cancellation: (.launchCancelled, nil))
      .localizedDescription, "Avvio annullato.")
    let message = "L’account attivo è cambiato."
    XCTAssertEqual(SessionManager.linuxStartupError(208, cancellation: (.accountChanged, message))
      .localizedDescription, message)
  }

  /// On the Apple GPU Automatic stays with the renderer of the prefix, so a start without a picture names the other one.
  func testAStartWithoutAPictureNamesTheOtherRenderer() {
    func text(_ status: Int32, _ origin: SessionStopOrigin?, _ other: EngineRenderer?) -> String {
      SessionManager.linuxStartupError(status, cancellation: origin.map { ($0, "Fermo.") }, other: other).localizedDescription
    }
    for status in [Int32(0), 5, 208] {
      XCTAssertTrue(text(status, nil, .vulkan).hasSuffix(" Puoi provare DXVK · VKD3D in Opzioni › Grafica."), text(status, nil, .vulkan))
      XCTAssertTrue(text(status, nil, .dxmt).hasSuffix(" puoi provare DXMT in Opzioni › Grafica."), text(status, nil, .dxmt))
      XCTAssertTrue(text(status, .presentationFailure, .vulkan).hasPrefix("Fermo."))
      XCTAssertTrue(text(status, .presentationFailure, .vulkan).contains("DXVK"))
      XCTAssertEqual(text(status, .launchCancelled, .vulkan), "Fermo.")
      XCTAssertFalse(text(status, nil, nil).contains("Opzioni"))
    }
    // The installation or the session is the reason.
    for status in [Int32(53), 73, 75, 76] { XCTAssertEqual(text(status, nil, .vulkan), text(status, nil, nil)) }
  }

  func testEarlyExitsKeepSpecificInstallationErrors() {
    XCTAssertTrue(SessionManager.linuxStartupError(53, cancellation: nil).localizedDescription.contains("DLL"))
    XCTAssertTrue(SessionManager.linuxStartupError(73, cancellation: nil).localizedDescription.contains("aggiornando"))
    XCTAssertTrue(SessionManager.linuxStartupError(76, cancellation: nil).localizedDescription.contains("launcher originale"))
    XCTAssertTrue(SessionManager.linuxStartupError(42, cancellation: nil).localizedDescription.contains("codice 42"))
  }
}

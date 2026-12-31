// SPDX-License-Identifier: GPL-3.0-only
import CoreWLAN
import Foundation
import ReadySystemSensors
import LauncherCore

/// Only the foreground app scans networks. Keep SSIDs out of the helper's
/// telemetry, and pass just the selected CoreWLAN object for association.
enum ReadyControlRequest {
  case command(ReadySystemCommand)
  case join(CWNetwork, String?)
}

@MainActor
final class ReadyControlClient {
  typealias Response = Result<ReadyAudioState?, ReadyControlError>
  private static let local = DispatchQueue(label: "app.ready.controls.local", qos: .userInitiated)
  private var connection: NSXPCConnection?
  private var pending: ((Response) -> Void)?
  private var timeout: DispatchWorkItem?

  private func finish(_ result: Response) {
    guard let pending else { return }
    self.pending = nil
    timeout?.cancel()
    timeout = nil
    connection?.invalidate()
    connection = nil
    pending(result)
  }

  private func runLocally(_ request: ReadyControlRequest) {
    Self.local.async {
      let result: Response
      do {
        switch request {
        case .command(let command):
          result = .success(try ReadySystemControls.perform(command))
        case .join(let network, let password):
          try ReadySystemControls.associate(network, password: password)
          result = .success(nil)
        }
      } catch { result = .failure(error as? ReadyControlError ?? .unavailable) }
      DispatchQueue.main.async { self.finish(result) }
    }
  }

  static func send(_ request: ReadyControlRequest, completion: @escaping (Response) -> Void) {
    let client = ReadyControlClient()
    client.pending = completion
    let timeout = DispatchWorkItem { client.finish(.failure(.timeout)) }
    client.timeout = timeout
    DispatchQueue.main.asyncAfter(deadline: .now() + 25, execute: timeout)
    guard SystemSensorsProvider.helperState == .enabled,
      let team = ReadySensorsHelperService.ownTeamIdentifier() else {
      client.runLocally(request)
      return
    }

    let service = ReadySensorsHelperService.self
    let connection = NSXPCConnection(machServiceName: service.machServiceName, options: .privileged)
    client.connection = connection
    connection.remoteObjectInterface = NSXPCInterface(with: ReadySensorsHelperProtocol.self)
    connection.setCodeSigningRequirement(service.requirement(identifier: service.helperIdentifier, team: team))
    connection.resume()
    // A previous installation may still be serving v1. Only fall back before
    // sending a command, never replay a write after losing its acknowledgement.
    guard let probe = connection.remoteObjectProxyWithErrorHandler({ _ in
      DispatchQueue.main.async { if client.pending != nil { client.runLocally(request) } }
    }) as? ReadySensorsHelperProtocol else { client.runLocally(request); return }
    probe.version { version in
      DispatchQueue.main.async {
        guard client.pending != nil else { return }
        guard version == service.version else { client.runLocally(request); return }
        client.execute(request, connection)
      }
    }
  }

  private func execute(_ request: ReadyControlRequest, _ connection: NSXPCConnection) {
    guard let proxy = connection.remoteObjectProxyWithErrorHandler({ _ in
      DispatchQueue.main.async { self.finish(.failure(.unavailable)) }
    }) as? ReadySensorsHelperProtocol else { finish(.failure(.unavailable)); return }
    switch request {
    case .command(let command):
      guard let data = try? JSONEncoder().encode(command) else { finish(.failure(.invalid)); return }
      proxy.control(data) { reply, error in
        let state = reply.flatMap { try? JSONDecoder().decode(ReadyAudioState.self, from: $0) }
        DispatchQueue.main.async {
          if let error { self.finish(.failure(ReadyControlError(rawValue: error) ?? .unavailable)) }
          else if let state { self.finish(.success(state)) }
          else if case .wifiPower = command { self.finish(.success(nil)) }
          else { self.finish(.failure(.unavailable)) }
        }
      }
    case .join(let network, let password):
      proxy.join(network, password: password) { error in
        DispatchQueue.main.async {
          if let error { self.finish(.failure(ReadyControlError(rawValue: error) ?? .association)) }
          else { self.finish(.success(nil)) }
        }
      }
    }
  }
}

extension ReadyControlError {
  var explanation: String {
    switch self {
    case .invalid: return loc("Verifica la password e la rete selezionata.")
    case .device: return loc("Dispositivo non disponibile o comando non supportato.")
    case .restricted: return loc("Questo Mac richiede l’autorizzazione dell’amministratore.")
    case .association: return loc("Connessione non riuscita. Verifica la password e il segnale.")
    case .unavailable: return loc("Servizio non disponibile. Riprova tra poco.")
    case .timeout: return loc("Nessuna risposta. Aggiorna lo stato prima di riprovare.")
    }
  }
}

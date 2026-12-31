// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// What went wrong, in the language of the interface. Ready's own errors carry
/// their text. macOS words its errors in the language of the bundle, always
/// English here, and a Swift error without a text says only its number: the
/// common ones get a sentence, the others their name for a report.
public func locError(_ error: Error) -> String {
  let native = error as NSError
  switch native.domain {
  case NSPOSIXErrorDomain:
    return systemText(posix: native.code) ?? unknownSystemText(native)
  case NSCocoaErrorDomain:
    if let known = cocoaText(native.code) { return known }
    if let cause = native.userInfo[NSUnderlyingErrorKey] as? NSError, cause.domain == NSPOSIXErrorDomain,
       let known = systemText(posix: cause.code) { return known }
    return unknownSystemText(native)
  case NSURLErrorDomain:
    return networkText(native.code)
  case NSOSStatusErrorDomain, NSMachErrorDomain:
    return unknownSystemText(native)
  default: break
  }
  if let text = (error as? LocalizedError)?.errorDescription, !text.isEmpty { return text }
  // An error of a framework, or one that Ready made with its text inside.
  if let text = native.userInfo[NSLocalizedDescriptionKey] as? String, !text.isEmpty { return text }
  guard type(of: error) is NSError.Type else {
    let name = String(reflecting: type(of: error)).split(separator: ".").dropFirst().joined(separator: ".")
    return loc("Errore interno di Ready (%1$@).", String("\(name).\(error)".prefix(160)))
  }
  return unknownSystemText(native)
}

/// The sentence for an errno, nil when a number says as much.
public func systemText(posix code: Int) -> String? {
  switch Int32(truncatingIfNeeded: code) {
  case ENOENT, ENOTDIR: loc("Un file necessario non esiste più.")
  case EACCES, EPERM: loc("macOS ha negato l’accesso a un file o a una cartella.")
  case ENOSPC, EDQUOT: loc("Lo spazio sul disco è esaurito.")
  case EROFS: loc("Il disco è in sola lettura.")
  case EIO, ENXIO, ENODEV: loc("Il disco o il dispositivo non risponde. Potrebbe essere stato scollegato.")
  case ENOMEM: loc("La memoria disponibile non è sufficiente.")
  case EMFILE, ENFILE, EAGAIN: loc("macOS ha raggiunto un limite di risorse. Chiudi qualche app e riprova.")
  case ETIMEDOUT: loc("Il tempo a disposizione è scaduto.")
  case ENOEXEC, EBADARCH, EBADMACHO: loc("macOS non può eseguire questo programma.")
  case EPIPE, ECONNRESET, ECONNREFUSED, ENOTCONN: loc("Un componente di Ready ha interrotto la comunicazione.")
  default: nil
  }
}

private func cocoaText(_ code: Int) -> String? {
  switch CocoaError.Code(rawValue: code) {
  case .fileNoSuchFile, .fileReadNoSuchFile: systemText(posix: Int(ENOENT))
  case .fileReadNoPermission, .fileWriteNoPermission: systemText(posix: Int(EACCES))
  case .fileWriteOutOfSpace: systemText(posix: Int(ENOSPC))
  case .fileWriteVolumeReadOnly: systemText(posix: Int(EROFS))
  case .fileReadCorruptFile, .propertyListReadCorrupt, .coderReadCorrupt, .coderValueNotFound:
    loc("Un file necessario è danneggiato o ha un formato non valido.")
  case .executableNotLoadable, .executableArchitectureMismatch, .executableLoad, .executableLink, .executableRuntimeMismatch:
    systemText(posix: Int(ENOEXEC))
  default: nil
  }
}

private func networkText(_ code: Int) -> String {
  switch URLError.Code(rawValue: code) {
  case .notConnectedToInternet, .dataNotAllowed, .internationalRoamingOff: loc("Non c’è connessione a Internet.")
  case .timedOut: loc("Il server non ha risposto in tempo.")
  case .cannotFindHost, .dnsLookupFailed, .cannotConnectToHost: loc("Il server non è raggiungibile.")
  case .networkConnectionLost: loc("La connessione si è interrotta.")
  case .cancelled: loc("Richiesta annullata.")
  case .secureConnectionFailed, .serverCertificateHasBadDate, .serverCertificateUntrusted,
       .serverCertificateHasUnknownRoot, .serverCertificateNotYetValid, .clientCertificateRejected, .clientCertificateRequired:
    loc("La connessione sicura al server non è riuscita.")
  default: loc("La richiesta di rete non è riuscita (codice %1$@).", "\(code)")
  }
}

private func unknownSystemText(_ error: NSError) -> String {
  let name = [NSPOSIXErrorDomain: "POSIX", NSCocoaErrorDomain: "Cocoa", NSOSStatusErrorDomain: "OSStatus",
              NSMachErrorDomain: "Mach"][error.domain] ?? error.domain
  return loc("macOS non ha completato l’operazione (%1$@).", "\(name) \(error.code)")
}

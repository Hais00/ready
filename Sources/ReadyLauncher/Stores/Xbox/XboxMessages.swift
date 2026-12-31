// SPDX-License-Identifier: GPL-3.0-only
import LauncherCore

/// The engine's stable codes in the person's language.
enum XboxMessages {
  static func failure(_ code: String) -> String {
    switch code {
    case "engine_unavailable", "abi_mismatch":
      return loc("Il servizio di accesso a %1$@ non è installato o non è disponibile.", Store.xbox.title)
    case "oauth_configuration_required":
      return loc("Questa copia di Ready non ha ancora un Client ID Microsoft. Chi la compila può configurarne uno.")
    case "oauth_configuration_invalid":
      return loc("Microsoft non accetta la configurazione di accesso di questa copia di Ready.")
    case "credential_storage_locked":
      return loc("Il Portachiavi non permette a questa copia di Ready di usare la voce “Ready · Xbox”. Eliminala in Accesso Portachiavi e riprova.")
    case "credential_storage_unavailable": return loc("Il Portachiavi di questo Mac non è disponibile.")
    case "access_denied": return loc("Accesso annullato.")
    case "authorization_expired": return loc("La pagina di accesso è scaduta. Riprova.")
    case "identity_not_verified", "account_changed": return loc("L’identità Microsoft non è stata verificata. Riprova.")
    case "session_expired": return loc("La sessione Microsoft è terminata. Accedi di nuovo.")
    case "rate_limited": return loc("Troppi tentativi. Riprova più tardi.")
    case "network_error": return loc("Microsoft non risponde. Controlla la connessione e riprova.")
    case "service_unavailable": return loc("Il servizio di accesso a %1$@ non è disponibile.", Store.xbox.title)
    default: return loc("Accesso non riuscito. Riprova.")
    }
  }

  /// Empty when Xbox Live accepts the account.
  static func service(_ service: XboxAccount.Service?) -> String {
    guard case .unavailable(let reason) = service else { return "" }
    switch reason {
    case "no_xbox_account": return loc("L’account Microsoft è collegato, ma non ha ancora un profilo Xbox. Puoi crearlo su xbox.com.")
    case "region_unavailable": return loc("L’account Microsoft è collegato, ma Xbox non è disponibile nel suo Paese.")
    case "adult_verification_required": return loc("L’account Microsoft è collegato, ma Xbox richiede la verifica dell’età su xbox.com.")
    case "child_account": return loc("L’account Microsoft è collegato, ma Xbox richiede il consenso di un adulto del gruppo famiglia.")
    case "service_unavailable": return loc("L’account Microsoft è collegato. Xbox non risponde: Ready riproverà.")
    default: return loc("L’account Microsoft è collegato. Xbox non autorizza ancora altri servizi per questa copia di Ready.")
    }
  }
}

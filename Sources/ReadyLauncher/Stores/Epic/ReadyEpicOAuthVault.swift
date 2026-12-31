// SPDX-License-Identifier: GPL-3.0-only
#if READY_EPIC_NATIVE_AVAILABLE
import Foundation
import LocalAuthentication
import Security

/// Optional OAuth application identity provisioned by a deployment owner.
enum ReadyEpicOAuthVault {
  static func load() -> Data? {
    let context = LAContext()
    context.interactionNotAllowed = true
    let query: [String: Any] = [
      kSecClass as String: kSecClassGenericPassword,
      kSecAttrService as String: "app.ready.epic.oauth",
      kSecAttrAccount as String: "authorized-client",
      kSecReturnData as String: true,
      kSecMatchLimit as String: kSecMatchLimitOne,
      kSecUseAuthenticationContext as String: context,
    ]
    var result: CFTypeRef?
    guard SecItemCopyMatching(query as CFDictionary, &result) == errSecSuccess,
          let data = result as? Data, (1...32768).contains(data.count),
          let document = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
          let launcher = client(document["launcher"])
    else { return nil }
    var configuration = ["launcher": launcher]
    if let device = client(document["device"]) {
      configuration["device"] = device
    }
    return try? JSONSerialization.data(withJSONObject: configuration)
  }

  private static func client(_ value: Any?) -> [String: String]? {
    func visible(_ text: String, maximum: Int) -> Bool {
      (1...maximum).contains(text.utf8.count) && text.utf8.allSatisfy { (33...126).contains($0) }
    }
    guard let object = value as? [String: Any],
          let id = object["clientID"] as? String, visible(id, maximum: 256), !id.contains(":"),
          let secret = object["clientSecret"] as? String, visible(secret, maximum: 4096)
    else { return nil }
    return ["clientID": id, "clientSecret": secret]
  }
}
#endif

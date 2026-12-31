// SPDX-License-Identifier: GPL-3.0-only

public enum SteamCloudSyncDecision: Equatable {
  case current, download, upload, conflict, unavailable

  /// The baseline is the last digest Ready verified on both sides. A missing
  /// cloud entry is never interpreted as permission to delete the local file.
  public static func between(local: String?, cloud: String?, baseline: String?) -> Self {
    guard let cloud else { return .unavailable }
    guard let local else { return .download }
    if local == cloud { return .current }
    if local == baseline { return .download }
    if cloud == baseline { return .upload }
    return .conflict
  }
}

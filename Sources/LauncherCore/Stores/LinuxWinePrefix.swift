// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Shared by the launcher and the save binder. Never infer a prefix by
/// searching a user's filesystem or by reusing the Darwin Wine prefix.
public enum LinuxWinePrefix: String, Sendable {
  case apple = "prefix"
  case vulkan = "prefix-vulkan"

  public static func home(profile: UUID, store: Store, appID: String) -> String {
    "Profiles/" + profile.uuidString + "/LinuxWineX64V1/" + SafePath.key(store.rawValue + "/" + appID)
  }

  public func drive(profile: UUID, store: Store, appID: String) -> String {
    Self.home(profile: profile, store: store, appID: appID) + "/" + rawValue + "/drive_c"
  }
}

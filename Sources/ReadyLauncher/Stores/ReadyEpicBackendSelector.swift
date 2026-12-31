// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import LauncherCore
#if READY_EPIC_NATIVE_AVAILABLE
import ReadyEpicKit
#endif

enum ReadyEpicBackendSelector {
  static var isNativeAvailable: Bool {
    #if READY_EPIC_NATIVE_AVAILABLE
    true
    #else
    false
    #endif
  }

  static var isNativeABICompatible: Bool {
    #if READY_EPIC_NATIVE_AVAILABLE
    (try? ReadyEpicClient()) != nil
    #else
    false
    #endif
  }
}

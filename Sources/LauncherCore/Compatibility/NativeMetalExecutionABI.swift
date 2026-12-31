// SPDX-License-Identifier: GPL-3.0-only

/// What the executable's build version says about x18 in its processes. macOS keeps that register
/// only for programs built with an SDK of macOS 11; the Linux drivers use it. This is evidence
/// from the file, enough to prepare a launch. The code in the title asks its own process.
public enum NativeMetalExecutionABI: String, Equatable {
  case legacy
  case standard
  case unknown

  /// The driver has to be translated before it can run in this program's process.
  public var needsTranslation: Bool { self != .legacy }
}

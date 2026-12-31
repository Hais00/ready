// SPDX-License-Identifier: GPL-3.0-only
import AppKit
import LauncherCore

enum ReadyTheme: String, Codable, CaseIterable {
  case violet = "#6535ff", blue = "#2667ff", sky = "#00bbff", mint = "#15d594"
  case gold = "#f2c46b", orange = "#ff7338", rose = "#ff337e", pink = "#d944ff"

  var title: String {
    switch self {
    case .violet: return loc("Viola")
    case .blue: return loc("Blu")
    case .sky: return loc("Azzurro")
    case .mint: return loc("Menta")
    case .gold: return loc("Oro")
    case .orange: return loc("Arancione")
    case .rose: return loc("Rosa")
    case .pink: return loc("Magenta")
    }
  }

  var rgb: SIMD3<Float> {
    let hex = UInt32(rawValue.dropFirst(),radix:16)!
    return SIMD3(Float(hex >> 16),Float((hex >> 8) & 255),Float(hex & 255))/255
  }
  var swatch: NSColor {
    let c = rgb
    return NSColor(srgbRed:CGFloat(c.x),green:CGFloat(c.y),blue:CGFloat(c.z),alpha:1)
  }

  // Band width and warp affect the visible color as well as hue. All
  // themed pages use the account screen's preset, including the library.
  var shaderMood: SIMD4<Float> { SIMD4(Float(hueShift),0,0,0) }

  // Color Bends rotates around the RGB neutral axis.
  var hueShift: Double {
    func angle(_ c: SIMD3<Float>) -> Double {
      atan2(sqrt(3)*Double(c.y-c.z),Double(2*c.x-c.y-c.z))
    }
    let delta = angle(rgb)-angle(ReadyBackdropPalette.violet)
    return atan2(sin(delta),cos(delta))/0.75
  }
}

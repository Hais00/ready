// SPDX-License-Identifier: GPL-3.0-only
import Darwin
import Foundation

/// A file as macOS has it in memory. Looking at it reads nothing.
final class FileMap {
  private static let page = Int(getpagesize())
  let start: UnsafeMutableRawPointer
  let length: Int

  init?(_ file: URL) {
    let fd = open(file.path, O_RDONLY | O_CLOEXEC)
    guard fd >= 0 else { return nil }
    defer { close(fd) }
    var status = stat()
    guard fstat(fd, &status) == 0, status.st_mode & S_IFMT == S_IFREG, status.st_size > 0,
          let start = mmap(nil, Int(status.st_size), PROT_READ, MAP_SHARED, fd, 0), start != MAP_FAILED else { return nil }
    self.start = start
    length = Int(status.st_size)
  }
  deinit { munmap(start, length) }

  /// The parts that need no disk now, in whole pages.
  func inMemory() -> [Range<Int>] {
    var state = [CChar](repeating: 0, count: (length + Self.page - 1) / Self.page), found = [Range<Int>]()
    guard mincore(start, length, &state) == 0 else { return [] }
    for (i, one) in state.enumerated() where one & CChar(MINCORE_INCORE) != 0 {
      let at = i * Self.page
      if let end = found.last, end.upperBound == at { found[found.count - 1] = end.lowerBound..<at + Self.page }
      else { found.append(at..<at + Self.page) }
    }
    return found
  }
}

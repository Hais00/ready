// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
import CryptoKit
import Darwin
import Foundation

@_cdecl("openpci_direct_bar_sign")
public func openpciDirectBarSign(
    _ keyPath: UnsafePointer<CChar>?,
    _ domain: UInt64,
    _ challenge: UnsafePointer<UInt64>?,
    _ output: UnsafeMutablePointer<UInt64>?
) -> Int32 {
    guard let challenge, let output else { return -1 }

    var seedData: Data? = nil
    if let keyPath, keyPath.pointee != 0 && strcmp(keyPath, "builtin") != 0 {
        let descriptor = open(keyPath, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)
        if descriptor >= 0 {
            defer { close(descriptor) }
            var metadata = stat()
            if fstat(descriptor, &metadata) == 0 &&
               metadata.st_mode & S_IFMT == S_IFREG &&
               metadata.st_size == 32 {
                var seed = Data(count: 32)
                let count = seed.withUnsafeMutableBytes {
                    read(descriptor, $0.baseAddress, $0.count)
                }
                if count == 32 {
                    seedData = seed
                }
            }
        }
    }

    if seedData == nil {
        let defaultSeed: [UInt8] = [
            0xb0, 0x24, 0xb4, 0x32, 0x81, 0x70, 0xec, 0x27, 0x86, 0xb8, 0x3b, 0x05, 0xa3, 0x11, 0x5c, 0x1e,
            0x76, 0x7f, 0xa6, 0xf3, 0x0d, 0x91, 0x3f, 0x34, 0xcd, 0x68, 0x8d, 0x15, 0x6f, 0x68, 0x15, 0xae
        ]
        seedData = Data(defaultSeed)
    }

    guard let seed = seedData else { return -1 }
    do {
        let identity = try Curve25519.Signing.PrivateKey(rawRepresentation: seed)
        let message = [domain, challenge[0], challenge[1], challenge[2]]
            .withUnsafeBytes { Data($0) }
        let signature = try identity.signature(for: message)
        guard signature.count == 64 else { return -1 }
        signature.withUnsafeBytes { bytes in
            for index in 0..<8 {
                output[index] = bytes.loadUnaligned(fromByteOffset: index * 8, as: UInt64.self)
            }
        }
        return 0
    } catch {
        return -1
    }
}

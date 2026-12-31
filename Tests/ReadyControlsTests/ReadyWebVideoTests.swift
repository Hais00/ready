// SPDX-License-Identifier: GPL-3.0-only
import Foundation
import XCTest
@testable import ReadyLauncher

final class ReadyWebVideoTests: XCTestCase {
  private func request(_ words: [UInt32], bytes: Int) -> Data {
    words.withUnsafeBytes { Data($0) } + Data(repeating: 37, count: bytes)
  }

  func testRejectsMalformedRequestsBeforeStartingClient() {
    let bad: [[UInt32]] = [
      [16, 200, 300, 1, 0, 6], [17, 200, 300, 0, 1, 6], [17, 4096, 2048, 0, 0, 6],
      [8, 2, 2, 0, 0, 6], [1, 0, 2, 0, 0, 6], [1, 2, 2, 0, 0, 7],
      [2, 640, 359, 0, 0, 6], [2, 640, 360, 1, 0, 6], [2, 640, 360, 0, 3, 6],
      [1, 640, 360, 0, 1, 6], [2, .max, .max, 0, 0, 6],
    ]
    for header in bad {
      XCTAssertNil(WebVideoWorker.Header(request(header, bytes: 6)))
    }
    XCTAssertNil(WebVideoWorker.Header(Data()))
    XCTAssertNotNil(WebVideoWorker.Header(request([1, 2, 2, 0, 1, 6], bytes: 6)))
    for op: UInt32 in [2, 3, 4, 5, 6, 7] {
      XCTAssertEqual(WebVideoWorker.Header(request([op, 3840, 2160, 0, 1, 6], bytes: 6))?.rawBytes, op < 5 ? 12_441_600 : 24_883_200)
      XCTAssertNotNil(WebVideoWorker.Header(request([op, 640, 360, 0, 1, 6], bytes: 6)))
    }
    for op: UInt32 in [16, 17] {
      XCTAssertNil(WebVideoWorker.Header(request([op, 321, 189, 0, 0, 6], bytes: 6)))
    }
  }

  func testDeepGraphicsLayouts() {
    func header(_ op: UInt32, _ w: UInt32, _ h: UInt32, _ fields: [UInt32]) -> WebVideoWorker.Header? {
      let words: [UInt32] = [op, w, h, 0, 0, UInt32(fields.count * 4)] + fields
      return words.withUnsafeBytes { WebVideoWorker.Header(Data($0)) }
    }
    for format: UInt32 in 0...2 {
      let gl: [UInt32] = [0x314c4752, 4, 3, 1, 0, 10, 10, format << 8 | 4]
      let gpu: [UInt32] = [0x31574752, 1, [0, 4, 5][Int(format)]]
      for (op, fields) in [(UInt32(16), gl), (UInt32(17), gpu)] {
        XCTAssertEqual(header(op, 2048, 2048, fields)?.graphicsBytes, format == 2 ? 32 << 20 : 16 << 20)
        XCTAssertEqual(header(op, 3840, 2160, fields)?.graphicsBytes, format == 2 ? nil : 33_177_600)
        XCTAssertNil(header(op, 4096, 2560, fields))
      }
    }
    XCTAssertNotNil(header(17, 1, 1, [0x31574752, 2, 4]))
    XCTAssertNil(header(17, 1, 1, [0x31574752, 1, 6]))
    XCTAssertNil(header(16, 1, 1, [0x314c4752, 4, 3, 1, 0, 10, 10, 0x300]))
  }

  func testHDROutputIsOptIn() throws {
    let suite = "ready.tests.hdr." + UUID().uuidString
    let defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    defer { defaults.removePersistentDomain(forName: suite) }
    XCTAssertFalse(EngineVideoOutput.hdrRequested(environment: [:], defaults: defaults))
    defaults.set(true, forKey: EngineVideoOutput.hdrKey)
    XCTAssertTrue(EngineVideoOutput.hdrRequested(environment: [:], defaults: defaults))
    for value in ["0", "bogus"] {
      XCTAssertFalse(EngineVideoOutput.hdrRequested(environment: ["READY_DISPLAY_HDR": value], defaults: defaults))
    }
    XCTAssertTrue(EngineVideoOutput.hdrRequested(environment: ["READY_DISPLAY_HDR": "1"], defaults: defaults))
  }

  func testResidentLeaseOutlivesDecoderAndBelongsToOneStream() {
    // Every command is checked in order. A forged read, replayed release
    // or an eager read during drawing would desynchronize the peer.
    let peer = """
      import struct, sys
      def message(w, h):
          global request
          request, x, y, n = struct.unpack('<Q3I', sys.stdin.buffer.read(20))
          assert (x, y) == (w, h)
          return sys.stdin.buffer.read(n)
      def send(b):
          sys.stdout.buffer.write(b)
          sys.stdout.buffer.flush()
      def answer(b):
          send(struct.pack('<QI', request, len(b)) + b)
      token = bytes([37]) * 16
      buf = message(0,1)
      assert struct.unpack_from('<Q6I',buf) == (42,5,4,2,0,1,6)
      answer(token)
      assert message(4,2)[64:] == token
      answer(struct.pack('<QQ',34,11))
      assert message(0,4) == struct.pack('<Q',42)
      answer(bytes([1]))
      assert message(0,2) == token
      answer(bytes([6])*24)
      assert message(0,3) == token
      answer(bytes([1]))
      assert message(4,2)[64:] == token
      answer(bytes(16))
      assert len(message(4,2)) == 64
      answer(struct.pack('<QQ',34,12))
      """
    let transport = ReadyResidentTransport(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"),
                                                        arguments: ["-c", peer]))
    defer { transport.stop() }
    let token = Data(repeating: 37, count: 16)
    let read = request([21,4,2,0,0,16], bytes: 16)
    let release = request([14,1,1,0,0,16], bytes: 16)
    func check(_ stream: UInt64, _ packet: Data, _ expected: Data) {
      let done = expectation(description: "Video response")
      transport.submit(stream: stream, packet: packet) { result in
        XCTAssertEqual(result, expected)
        done.fulfill()
      }
      wait(for: [done], timeout: 5)
    }
    func paint(_ command: Data, _ expected: [UInt64]?) {
      let done = expectation(description: "Page image")
      transport.render(width: 4, height: 2, commands: command) { result in
        XCTAssertEqual(result, expected.map { $0.withUnsafeBytes { Data($0) } })
        done.fulfill()
      }
      wait(for: [done], timeout: 5)
    }
    check(42, request([11,4,2,0,1,6], bytes: 6), token)
    paint(Data(count: 64) + token, [34,11])
    transport.retire(42)
    check(41, read, Data())
    check(41, release, Data())
    check(42, request([21,2,4,0,0,16], bytes: 16), Data())
    check(42, request([18,4,2,0,0,16], bytes: 16), Data())
    check(42, read, Data(repeating: 6, count: 24))
    check(42, release, Data([1]))
    check(42, read, Data())
    check(42, release, Data())
    paint(Data(repeating: 1, count: 64) + token, nil)
    paint(Data(count: 64), [34,12])
  }

  func testPendingPagesDoNotBlockDecode() {
    // Refuse to reply until all three pages and a decode are outstanding.
    // Deliver the fast control reply first and fragment the envelope.
    let peer = """
      import struct, sys
      def receive():
          key, w, op, size = struct.unpack('<Q3I', sys.stdin.buffer.read(20))
          payload = sys.stdin.buffer.read(size)
          assert key and len(payload) == size
          return key, w, op
      def reply(key, data):
          header = struct.pack('<QI', key, len(data))
          sys.stdout.buffer.write(header[:5])
          sys.stdout.buffer.flush()
          sys.stdout.buffer.write(header[5:] + data)
          sys.stdout.buffer.flush()
      pages = [receive() for _ in range(3)]
      control = receive()
      assert len({key for key, w, op in pages + [control]}) == 4
      assert control[1:] == (0, 1)
      reply(control[0], bytes([82])*16)
      for serial, (key, w, op) in enumerate(pages, 1):
          assert (w, op) == (240, 120)
          reply(key, struct.pack('<QQ', 3, serial))
      """
    let transport = ReadyResidentTransport(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"),
                                                        arguments: ["-c", peer]))
    defer { transport.stop() }
    let decode = expectation(description: "Decode before first page")
    let published = (1...3).map { expectation(description: "Page \($0)") }
    for i in 0..<3 {
      transport.render(width: 240, height: 120, commands: Data(repeating: UInt8(i), count: 64)) { data in
        XCTAssertTrue(Thread.isMainThread)
        XCTAssertEqual(data, [3, UInt64(i + 1)].withUnsafeBytes { Data($0) })
        published[i].fulfill()
      }
    }
    transport.submit(stream: 5, packet: request([8,4,2,0,1,6], bytes: 6)) { data in
      XCTAssertTrue(Thread.isMainThread)
      XCTAssertEqual(data, Data(repeating: 82, count: 16))
      decode.fulfill()
    }
    wait(for: [decode] + published, timeout: 5, enforceOrder: true)
  }

  func testInvalidEnvelopeDrainsAllPendingPages() {
    for invalid in ["struct.pack('<QI',0,16)", "struct.pack('<QI',key,1<<30)"] {
      let peer = """
        import struct, sys
        for i in range(3):
            key, w, op, size = struct.unpack('<Q3I', sys.stdin.buffer.read(20))
            assert len(sys.stdin.buffer.read(size)) == size
        sys.stdout.buffer.write(\(invalid))
        sys.stdout.buffer.flush()
        assert not sys.stdin.buffer.read(1)
        """
      let transport = ReadyResidentTransport(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"),
                                                          arguments: ["-c", peer]))
      let done = expectation(description: "All pending requests retired once")
      done.expectedFulfillmentCount = 3
      done.assertForOverFulfill = true
      for i in 0..<3 {
        transport.render(width: 16, height: 16, commands: Data(repeating: UInt8(i), count: 64)) { result in
          XCTAssertNil(result)
          done.fulfill()
        }
      }
      wait(for: [done], timeout: 5)
      transport.stop()
    }
  }

  func testMappedVideoSlotsAndUnlink() {
    // The test peer only maps the two slots provided by this test. It
    // writes a different pattern per reply and never opens a GPU.
    let peer = """
      import os, sys, struct, mmap, ctypes
      libc = ctypes.CDLL(None)
      fd = libc.shm_open(sys.argv[1].encode(), os.O_RDWR, 0)
      assert fd >= 0
      area = mmap.mmap(fd, 2 * 160 * 96 * 3)
      os.close(fd)
      for i in range(6):
        op,w,h,rate,key,n = struct.unpack('<6I', sys.stdin.buffer.read(24))
        assert op == 5 and len(sys.stdin.buffer.read(n)) == n
        size = w*h*3
        start = i%2*size
        area[start:start+size] = bytes([i+1])*size
        sys.stdout.buffer.write(struct.pack('<I', size))
        sys.stdout.buffer.flush()
      """
    let worker = WebVideoWorker(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"),
                                             arguments: ["-c", peer], mappedDecode: true))
    for i in 1...6 {
      let done = expectation(description: "P010 mapped output")
      let frame = request([5,160,96,0,1,6], bytes: 6)
      worker.submit(stream: 1, packet: frame) { data in
        XCTAssertEqual(data, Data(repeating: UInt8(i), count: 160 * 96 * 3))
        done.fulfill()
      }
      wait(for: [done], timeout: 8)
    }
  }

  func testDuplexFramesAndClientLifetime() {
    // A small local peer fragments each reply and counts frames per stream.
    let peer = """
      import struct, sys
      n = 0
      while True:
          header = sys.stdin.buffer.read(24)
          if not header: break
          op, w, h, rate, key, size = struct.unpack('<6I', header)
          if len(sys.stdin.buffer.read(size)) != size: break
          n += 1
          out = bytes([n]) * (w*h*3//2 if op == 2 else 4)
          sys.stdout.buffer.write(struct.pack('<I', len(out)))
          sys.stdout.buffer.flush()
          sys.stdout.buffer.write(out)
          sys.stdout.buffer.flush()
      """
    let worker = WebVideoWorker(launch: .init(executable: URL(fileURLWithPath: "/usr/bin/python3"), arguments: ["-c", peer]))
    let encode = request([1, 2, 2, 0, 1, 6], bytes: 6)
    let decode = request([2, 4, 2, 0, 1, 5], bytes: 5)
    let frames: [(UInt64, Data, Data)] = [
      (1, encode, Data(repeating: 1, count: 4)), (1, encode, Data(repeating: 2, count: 4)),
      (2, decode, Data(repeating: 1, count: 12)), (1, Data(), Data()),
      (1, encode, Data(repeating: 1, count: 4)), (2, encode, Data(repeating: 1, count: 4)),
    ]
    let done = expectation(description: "All replies")
    done.expectedFulfillmentCount = frames.count
    for (stream, packet, expected) in frames {
      worker.submit(stream: stream, packet: packet) { result in
        XCTAssertTrue(Thread.isMainThread)
        XCTAssertEqual(result, expected)
        done.fulfill()
      }
    }
    withExtendedLifetime(worker) { wait(for: [done], timeout: 12) }
  }
}

// SPDX-License-Identifier: GPL-3.0-only
// Compile this harness with ReadyNativeGPUChannel.swift without the launcher.
import Darwin
import Foundation

typealias GPU = ReadyNativeGPUChannel
let card = GPU.Card(registry: UInt64.max - 1, vendor: 0x10de, device: 0x1e07)
let root = URL(fileURLWithPath: FileManager.default.currentDirectoryPath, isDirectory: true)
struct Failure: Error, CustomStringConvertible {
  let description: String
  init(_ message: String) { description = message }
}
func require(_ condition: Bool, _ message: String) throws {
  if !condition { throw Failure(message) }
}

func verify(_ name: String, _ output: GPU.Output, _ binaries: GPU.Binaries) throws {
  let files = GPU.RendererFiles.prepare(card: card, gameKey: "synthetic", root: root, session: root, telemetry: nil)
  let policy = ["READY_PRESENT_MODE": "fifo", "READY_NATIVE_GPU_DISPLAY": "1",
                "READY_NATIVE_GPU_PYROWAVE": "1", "READY_LINUX_GPU_VENDOR": "ignored"]
  let channel: GPU
  do {
    channel = try GPU.connect(card: card, resident: name, binaries: binaries,
                              output: output, policy: policy, files: files, check: {})
  } catch GPU.Failure.unsupported where ["reject-vendor", "reject-device", "reject-route"].contains(name) {
    print("SIMULATION \(name) rejected before guest launch")
    return
  }
  var stopped = false
  defer { if !stopped { _ = channel.stop() } }
  try require(!["reject-vendor", "reject-device", "reject-route"].contains(name), "bad admission")
  try require(channel.running && channel.card == card && channel.capabilities == output.capability, "binding")
  guard let socket = channel.endpoint else { throw Failure("missing socket") }
  let mode: String
  switch output {
  case .display: mode = "--mock-display"
  case .framebuffer: mode = "--external"
  case .pyrowave: mode = "--pyrowave"
  }
  let rejected = name == "reject-display"
  let refusal = rejected ? Pipe() : nil
  let host = Process()
  if let refusal { host.standardError = refusal }
  // Only the private socket reaches the fixture. The command is fixed,
  // and the mode is selected from the three enumerated test cases above.
  host.executableURL = URL(fileURLWithPath: "/bin/sh")
  host.currentDirectoryURL = root
  host.arguments = ["-c", #"exec 3<&0; exec ./Host "$1" </dev/null"#, "RHG", mode]
  host.environment = ["HOME": root.appendingPathComponent("home").path, "TMPDIR": NSTemporaryDirectory(),
                      "CFFIXED_USER_HOME": root.appendingPathComponent("home").path, "PATH": "/usr/bin:/bin"]
  let pipe = Pipe()
  host.standardInput = socket
  host.standardOutput = pipe
  try host.run()
  host.waitUntilExit()
  let text = String(decoding: pipe.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
  let report = channel.stop()
  stopped = true
  print(text, terminator: "")
  try require(report["clientExit"] as? Int32 == 0 && report["dedicated"] as? Bool == false,
              "mock endpoint did not exit cleanly")
  if let refusal {
    // A failed display handoff is reported by the shim before the guest
    // returns from present. Require this precise refusal, not just exit 77.
    let errors = String(decoding: refusal.fileHandleForReading.readDataToEndOfFile(), as: UTF8.self)
    let reasons = errors.split(separator: "\n").compactMap { line -> String? in
      guard let record = try? JSONSerialization.jsonObject(with: Data(line.utf8)) as? [String: Any],
            record["type"] as? String == "hosted-shim-refused" else { return nil }
      return record["reason"] as? String
    }
    try require(reasons == ["native-display-present-failed"], "wrong display rejection")
  }
  let count = rejected ? 0 : 42
  try require(host.terminationStatus == (rejected ? 1 : 0), "unexpected fixture exit")
  let entries = text.split(whereSeparator: { $0.isWhitespace }).compactMap { word -> (String,String)? in
    let pair = word.split(separator: "=", maxSplits: 1)
    return pair.count == 2 ? (String(pair[0]), String(pair[1])) : nil
  }
  let fields = Dictionary(uniqueKeysWithValues: entries)
  try require(fields["guestStatus"] == (rejected ? "77" : "0") && fields["bound"] == "1" &&
              fields["firstFrame"] == (rejected ? "0" : "1") && fields["visible"] == "0", "RHG admission")
  try require(fields["hostPresents"] == (output == .display ? "0" : "42"), "surface count")
  if output == .display {
    try require(fields["mockDisplayPresents"] == String(count), "display acknowledgement count")
  } else {
    let peak = Int(fields["maxDelta"] ?? "") ?? .max
    try require(fields["hostSamples"] == "42" && peak <= (output == .framebuffer ? 0 : 4), "host pixel mismatch")
  }
  let result = try Data(contentsOf: root.appendingPathComponent(name + ".json"))
  guard let data = try JSONSerialization.jsonObject(with: result) as? [String:Int],
        data["frames"] == count, data["colors"] == (rejected ? 0 : 2),
        let payload = data["payload"] else { throw Failure("missing frame evidence") }
  print("SIMULATION pci=10de:1e07 case=\(name) caps=\(channel.capabilities) accepted=\(count) payloadBytes=\(payload)")
}

do {
  let binaries = try GPU.Binaries(contents: root.appendingPathComponent("Contents"))
  for name in ["reject-device", "reject-vendor", "reject-route"] {
    try verify(name, .framebuffer, binaries)
  }
  try verify("framebuffer", .framebuffer, binaries)
  try verify("wave420", .pyrowave(rate: 225, chroma: 420, hz: 60), binaries)
  try verify("wave444", .pyrowave(rate: 225, chroma: 444, hz: 60), binaries)
  try verify("display", .display, binaries)
  try verify("reject-display", .display, binaries)
  print("PASS NVIDIA simulation only. No driver, card, monitor, or physical performance verified.")
} catch {
  FileHandle.standardError.write(Data("FAIL NVIDIA simulation: \(error)\n".utf8))
  exit(1)
}

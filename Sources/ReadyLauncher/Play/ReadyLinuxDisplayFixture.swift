// SPDX-License-Identifier: GPL-3.0-only
#if DEBUG
import AppKit
import LauncherCore

// Account-free development test. Use the same AppKit presentation,
// window socket, dispatch entry, controls and teardown as a resident game.
// The signed release launcher contains no fixture request reader.
extension AppDelegate {
  private static func reportClocks(_ snapshot: PerformanceSnapshot, backend: String) {
    guard ProcessInfo.processInfo.environment["READY_HUD_GPU_CLOCK"] == "1", snapshot.hasFrames else { return }
    let paired = snapshot.frameTimes.last?.ms == snapshot.values["frametime"] &&
                 snapshot.streamFrameTimes.last?.ms == snapshot.values["stream.frametime"] &&
                 snapshot.gpuFrameTimes.last?.ms == snapshot.values["frametime.gpu"]
    let live = snapshot.values["fps.liveLow1"] != nil && snapshot.values["stream.liveLow1"] != nil
    FileHandle.standardError.write(Data("READY_FIXTURE_CLOCKS backend=\(backend) game=\(snapshot.frameTimes.count) output=\(snapshot.streamFrameTimes.count) gpu=\(snapshot.gpuFrameTimes.count) paired=\(paired) live=\(live)\n".utf8))
  }

  @MainActor func configureLinuxDisplayFixture(_ probe: DisplayLibraryProbe, launch: DisplayLibraryLaunch) throws {
    let args = CommandLine.arguments
    guard let index = args.firstIndex(of: "--exercise-linux-resident-requests") else { return }
    guard launch.resident, !launch.automatic, args.contains("--data-root"), args.contains("--display-library"),
          args.contains("--skip-permission-setup"), args.indices.contains(index + 1),
          launch.environment["READY_DISPLAY_LIBRARY_LINUX_TRANSFER_TEST"] == "1",
          launch.environment["READY_DISPLAY_LIBRARY_LINUX_OFFSCREEN_TEST"] == "1",
          let host = Bundle.main.executableURL else { throw LauncherError.invalid("Configurazione di prova non valida.") }
    let file = URL(fileURLWithPath: args[index + 1])
    let data = try Data(contentsOf: file)
    guard data.count <= 1_048_576,
          let plans = try JSONSerialization.jsonObject(with: data) as? [[String: Any]],
          (1...8).contains(plans.count), plans.allSatisfy({ plan in
            plan["store"] as? String == "epic" && plan["appID"] as? String == "fixture" &&
            plan["arguments"] as? [String] == ["two words", "a$b"] &&
            (plan["image"] as? String)?.hasSuffix("/game/test.exe") == true
          }) else { throw LauncherError.invalid("Richieste di prova non valide.") }
    let number = window.windowNumber
    var pending = plans[...]
    probe.onLinuxFixtureReady = { [weak self, weak probe] mode in
      guard let self, let probe, self.displayLibraryProbe === probe, !self.session.running,
            self.window.windowNumber == number, self.hostedPresentation == nil else { return }
      guard !pending.isEmpty else {
        FileHandle.standardError.write(Data("READY_RESIDENT_FIXTURE done=1 launches=\(plans.count)\n".utf8))
        probe.onLinuxFixtureReady = nil
        NSApp.terminate(nil)
        return
      }
      var prepared: SessionManager.LinuxPresentation?
      do {
        var plan = pending.removeFirst()
        guard let value = plan["generation"] as? String, let generation = UUID(uuidString: value) else {
          throw LauncherError.invalid("Generazione mancante.")
        }
        let view = try self.prepareLinuxWindow(gameID: "ready-linux-fixture", launchID: generation,
                                              host: host, mode: mode, inProcess: true)
        prepared = view
        guard let run = view.runResident, let controller = self.hostedPresentation else {
          throw LauncherError.unavailable("Finestra di prova non disponibile.")
        }
        plan["sockets"] = view.sockets.path
        probe.onLinuxFirstFrame = { [weak self, weak probe, weak controller] received in
          guard received == generation, let self, let controller, self.hostedPresentation === controller,
                let session = self.session else { return }
          controller.linuxResidentDidPresent()
          session.exerciseLinuxPresentationControls(view) {
            guard controller.openLinuxFixtureMenu(windowNumber: number, session: session) else {
              FileHandle.standardError.write(Data("READY_RESIDENT_FIXTURE menu=failed\n".utf8))
              return
            }
            // Let Qt compose multiple frames with the menu open.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.045) { [weak self, weak probe, weak controller] in
              guard let controller, self?.hostedPresentation === controller, probe?.residentOverlayVisible == true else { return }
              session.exerciseLinuxPresentationControls(view) {
                controller.resumeLinuxFixture(windowNumber: number, session: session)
              }
            }
          }
        }
        let counters = probe.streamsLinux ? GameTelemetrySession(sessionID: generation) : nil
        counters?.useResidentCounters()
        if let counters { view.prepareAudio?(counters) }
        // Guest retirement can take longer than the one-second chart.
        // Capture a real live snapshot of this generation before teardown.
        var liveSnapshot: PerformanceSnapshot?
        let observation = ProcessInfo.processInfo.environment["READY_HUD_GPU_CLOCK"] == "1"
          ? PerformanceMonitor.shared.observe { value in
              guard value.sessionID == generation, !value.frameTimes.isEmpty,
                    !value.gpuFrameTimes.isEmpty else { return }
              // Preserve independent evidence of game and GPU cadence if
              // Metal sends zero-time callbacks on a virtual display.
              if !value.streamFrameTimes.isEmpty || liveSnapshot?.streamFrameTimes.isEmpty != false {
                liveSnapshot = value
              }
            } : nil
        try run(JSONSerialization.data(withJSONObject: plan), nil) { [weak self, weak probe, controller] status in
          guard let self, let probe else { return }
          if let counters {
            var snapshot = PerformanceSnapshot()
            counters.update(&snapshot)
            observation?.invalidate()
            Self.reportClocks(liveSnapshot ?? snapshot, backend: "linux")
            let accepted = Int(snapshot.values["frames"] ?? 0)
            let fps = Int(snapshot.values["fps.average"] ?? 0)
            let shown = counters.streamFrameCount()
            let outputFPS = Int(snapshot.values["stream.fps.average"] ?? 0)
            FileHandle.standardError.write(Data("READY_FIXTURE_STATS frames=\(accepted) fps=\(fps) shown=\(shown) display_fps=\(outputFPS)\n".utf8))
            PerformanceMonitor.shared.end(counters)
          }
          probe.onLinuxFirstFrame = nil
          let presented = !controller.isLoading
          view.releaseResidentFrames()
          view.stop()
          self.window.contentView = self.canvas
          self.canvas.resumeGraphics()
          self.window.makeFirstResponder(self.canvas)
          let returned = self.hostedPresentation == nil && self.window.windowNumber == number &&
            self.window.contentView === self.canvas && !FileManager.default.fileExists(atPath: view.sockets.path)
          FileHandle.standardError.write(Data("READY_RESIDENT_FIXTURE status=\(status) frame=\(presented ? 1 : 0) library=\(returned ? 1 : 0)\n".utf8))
        }
        if let counters, view.installCounters?(counters, view.sockets.appendingPathComponent("hud.bin")) == true {
          PerformanceMonitor.shared.begin(counters)
        }
      } catch {
        probe.onLinuxFirstFrame = nil
        prepared?.stop()
        probe.onLinuxFixtureReady = nil
        FileHandle.standardError.write(Data("READY_RESIDENT_FIXTURE start=failed\n".utf8))
        NSApp.terminate(nil)
      }
    }
  }
}
#endif

// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Media detection for any site, in two parts that share only DOM events on
/// a random channel name:
///
/// - The shim runs in the page's own world. It records Media Session action
///   handlers and position state, and calls a handler when asked. It has no
///   native access.
/// - The observer reports the playing element and Media Session metadata to
///   Ready and runs Ready's commands. In WebKit it lives in a separate
///   content world, the only one with the message handler.
///
/// Sites without Media Session still report their `<audio>` and `<video>`
/// elements. No timer runs: reports follow media and session events.
enum WebMediaScript {
  static let handler = "readyMedia"
  static let command = "__readyMediaCommand"

  static func channel() -> String {
    "rm" + (0..<4).map { _ in String(format: "%08x", UInt32.random(in: .min ... .max)) }.joined()
  }

  static func shim(channel: String) -> String {
    #"""
    (() => {
      const K = "\#(channel)", session = navigator.mediaSession || {};
      const listen = EventTarget.prototype.addEventListener, dispatch = EventTarget.prototype.dispatchEvent;
      const stringify = JSON.stringify, Custom = CustomEvent, finite = Number.isFinite;
      const handlers = new Map(), watched = new Set();
      let position = null, queued = false, loose = null;
      // An element outside the document, like `new Audio()`, sends its
      // events to no one. Only this world holds it, so it reports its state.
      const element = () => {
        const m = loose;
        if (!m || m.isConnected || m.muted || !(m.volume > 0)) return null;
        return {paused: m.paused, ended: m.ended, currentTime: m.currentTime, duration: m.duration,
          playbackRate: m.playbackRate, seekable: m.seekable?.length > 0};
      };
      const emit = () => {
        queued = false;
        dispatch.call(document, new Custom(K + "-state",
          {detail: stringify({actions: [...handlers.keys()], position, element: element()})}));
      };
      const queue = () => { if (!queued) { queued = true; queueMicrotask(emit); } };
      const play = HTMLMediaElement.prototype.play;
      try {
        HTMLMediaElement.prototype.play = function () {
          if (!this.isConnected && !watched.has(this) && watched.size < 16) {
            watched.add(this);
            for (const name of ["play", "playing", "pause", "ended", "emptied", "loadedmetadata", "durationchange",
                                "ratechange", "seeked", "volumechange"])
              listen.call(this, name, () => { if (!this.isConnected) { loose = this; queue(); } });
          }
          if (!this.isConnected) loose = this;
          return play.apply(this, arguments);
        };
      } catch {}
      const setHandler = typeof session.setActionHandler === "function" ? session.setActionHandler.bind(session) : null;
      if (setHandler) try {
        session.setActionHandler = (name, action) => {
          setHandler(name, action);
          if (typeof action === "function") handlers.set(String(name), action); else handlers.delete(String(name));
          queue();
        };
      } catch {}
      if (typeof session.setPositionState === "function") {
        const setPosition = session.setPositionState.bind(session);
        try {
          session.setPositionState = state => {
            setPosition(state);
            const d = +state?.duration, p = +state?.position, r = state?.playbackRate ?? 1;
            position = state && finite(d) ? {duration: d, position: finite(p) ? p : 0, rate: +r || 1} : null;
            queue();
          };
        } catch {}
      }
      for (const key of setHandler ? ["metadata", "playbackState"] : []) {
        const property = Object.getOwnPropertyDescriptor(Object.getPrototypeOf(session), key);
        if (!property?.get || !property.set) continue;
        try {
          Object.defineProperty(session, key, {configurable: true, get: () => property.get.call(session),
            set: value => { property.set.call(session, value); queue(); }});
        } catch {}
      }
      listen.call(document, K + "-command", event => {
        const text = String(event.detail || ""), at = text.indexOf(":");
        const name = at < 0 ? text : text.slice(0, at), handler = handlers.get(name);
        if (name.startsWith("element-") && loose && !loose.isConnected) {
          try {
            if (name === "element-play") play.call(loose)?.catch?.(() => {});
            else if (name === "element-pause") loose.pause();
            else if (name === "element-seek" && Number.isFinite(loose.duration))
              loose.currentTime = Math.min(loose.duration, Math.max(0, +text.slice(at + 1) || 0));
          } catch {}
          return;
        }
        if (!handler) return;
        const details = {action: name};
        if (name === "seekto") { details.seekTime = Math.max(0, +text.slice(at + 1) || 0); details.fastSeek = false; }
        try { const result = handler(details); result?.catch?.(() => {}); } catch {}
      });
      listen.call(document, K + "-probe", queue);
    })();
    """#
  }

  /// `send` receives plain objects. Returns the command function.
  static func observer(channel: String) -> String {
    #"""
    (send) => {
      const K = "\#(channel)", session = navigator.mediaSession;
      const listen = EventTarget.prototype.addEventListener, dispatch = EventTarget.prototype.dispatchEvent;
      const parse = JSON.parse, stringify = JSON.stringify, Custom = CustomEvent, finite = Number.isFinite;
      const Media = HTMLMediaElement, Video = HTMLVideoElement;
      const frame = Math.random().toString(36).slice(2, 10) + Date.now().toString(36);
      let shim = {actions: [], position: null}, current = null, last = "", timer = 0;
      const short = (value, n = 200) => typeof value === "string" ? value.replace(/\s+/g, " ").trim().slice(0, n) : "";
      const number = value => finite(value) ? Math.round(value * 1000) / 1000 : 0;
      // A muted element is a preview or a background loop, unless the user
      // muted the element that was already playing.
      // Short clips are interface sounds, not sessions.
      const long = d => !(finite(d) && d < 5);
      const heard = m => m && m.isConnected && long(m.duration) && (!m.muted && m.volume > 0 || m === current);
      // Paused at the start counts only for the element that was playing.
      const live = m => heard(m) && !m.ended && (!m.paused || m.currentTime > 0 || m === current);
      function media() {
        if (live(current)) return current;
        const all = Array.from(document.querySelectorAll("audio,video"));
        return all.find(m => heard(m) && !m.paused && !m.ended) || all.find(live) || null;
      }
      // The document's element, or the shim's one outside the document.
      function source() {
        const m = media();
        if (m) return {paused: m.paused, ended: m.ended, currentTime: m.currentTime, duration: m.duration,
          playbackRate: m.playbackRate, seekable: m.seekable?.length > 0, video: m instanceof Video, node: m};
        const e = shim.element;
        // The shim only follows an element after a call to play().
        if (!e || typeof e !== "object" || !long(+e.duration) || e.ended) return null;
        return {paused: !!e.paused, ended: false, currentTime: +e.currentTime || 0, duration: +e.duration,
          playbackRate: +e.playbackRate || 1, seekable: !!e.seekable, video: false, node: null};
      }
      function snapshot() {
        const m = source(), meta = session?.metadata, state = session?.playbackState || "none";
        const actions = shim.actions.filter(a => typeof a === "string").slice(0, 16);
        const hasMeta = !!(meta && (meta.title || meta.artist));
        const active = !!m || (hasMeta && state !== "none");
        const playing = m ? !m.paused && !m.ended : state === "playing";
        const element = m && finite(m.duration) && m.duration > 0;
        const p = shim.position;
        return {kind: "media", frame, top: window === window.top, active, playing,
          title: short(meta?.title) || short(m?.node?.title) || (active && window === window.top ? short(document.title) : ""),
          artist: short(meta?.artist), album: short(meta?.album),
          position: number(element ? m.currentTime : p ? p.position : 0),
          duration: number(element ? m.duration : p ? p.duration : 0),
          rate: number(element ? m.playbackRate : p ? p.rate : 1) || 1,
          previous: actions.includes("previoustrack"), next: actions.includes("nexttrack"),
          seekable: actions.includes("seekto") || !!(element && m.seekable), video: !!m?.video};
      }
      function report() {
        timer = 0;
        const state = snapshot(), text = stringify(state);
        if (text !== last) { last = text; send(state); }
      }
      const schedule = () => { if (!timer) timer = setTimeout(report, 120); };
      const events = ["play", "playing", "pause", "ended", "emptied", "loadedmetadata", "durationchange",
                      "ratechange", "seeked", "volumechange"];
      for (const name of events) {
        listen.call(document, name, event => {
          const target = event.target;
          if (target instanceof Media && (name === "play" || name === "playing") && !target.muted && target.volume > 0) {
            current = target;
          }
          schedule();
        }, true);
      }
      listen.call(document, K + "-state", event => {
        try { const value = parse(String(event.detail)); if (value && Array.isArray(value.actions)) shim = value; } catch {}
        schedule();
      });
      listen.call(window, "pagehide", () => {
        clearTimeout(timer); timer = 0; last = "";
        send({kind: "media", frame, active: false});
      });
      listen.call(window, "pageshow", event => { if (event.persisted) { last = ""; schedule(); } });
      dispatch.call(document, new Custom(K + "-probe"));
      schedule();
      const ask = (name, arg) => dispatch.call(document, new Custom(K + "-command",
        {detail: arg === undefined ? name : name + ":" + arg}));
      return async (name, arg) => {
        const s = source(), m = s?.node, has = action => shim.actions.includes(action);
        let action = name;
        if (name === "toggle") action = (s ? !s.paused && !s.ended : session?.playbackState === "playing") ? "pause" : "play";
        if (action === "play" || action === "pause") {
          if (has(action)) ask(action);
          else if (m) { try { await m[action](); } catch { return false; } }
          else if (s) ask("element-" + action);
          else return false;
        } else if (name === "previous" || name === "next") {
          const key = name === "previous" ? "previoustrack" : "nexttrack";
          if (!has(key)) return false;
          ask(key);
        } else if (name === "seek") {
          const time = Math.max(0, +arg || 0);
          if (has("seekto")) ask("seekto", time);
          else if (m && finite(m.duration) && m.seekable?.length) m.currentTime = Math.min(time, m.duration);
          else if (s && s.seekable) ask("element-seek", time);
          else return false;
        } else return false;
        schedule();
        return true;
      };
    }
    """#
  }

  /// WebKit: the observer runs in its own content world.
  static func isolated(channel: String) -> String {
    "globalThis.\(command) = (\(observer(channel: channel)))(state => " +
      "window.webkit.messageHandlers.\(handler).postMessage(state));"
  }
}

/// One frame's report, as the observer sends it.
struct WebMediaReport: Equatable {
  var frame: String
  var top: Bool
  var active: Bool
  var playing: Bool
  var title: String
  var artist: String
  var album: String
  var position: Double
  var duration: Double
  var rate: Double
  var previous: Bool
  var next: Bool
  var seekable: Bool
  var video: Bool
  var received: Date

  /// Strict parsing of page-controlled data.
  static func parse(_ data: [String: Any], received: Date = Date()) -> Self? {
    guard data["kind"] as? String == "media", let frame = data["frame"] as? String,
          (1...64).contains(frame.utf8.count) else { return nil }
    func text(_ key: String) -> String {
      String((data[key] as? String ?? "").prefix(200)).components(separatedBy: .controlCharacters).joined(separator: " ")
        .trimmingCharacters(in: .whitespaces)
    }
    func number(_ key: String, _ range: ClosedRange<Double>) -> Double {
      guard let value = (data[key] as? NSNumber)?.doubleValue, value.isFinite else { return range.lowerBound }
      return min(range.upperBound, max(range.lowerBound, value))
    }
    func flag(_ key: String) -> Bool { data[key] as? Bool == true }
    let duration = number("duration", 0...(86_400 * 7))
    return .init(frame: frame, top: flag("top"), active: flag("active"), playing: flag("playing") && flag("active"),
                 title: text("title"), artist: text("artist"), album: text("album"),
                 position: min(number("position", 0...(86_400 * 7)), duration > 0 ? duration : .infinity),
                 duration: duration, rate: number("rate", 0...16), previous: flag("previous"), next: flag("next"),
                 seekable: flag("seekable") && duration > 0, video: flag("video"), received: received)
  }
}

/// The reports of one tab's frames. A playing frame wins, then the top
/// document, then the latest active frame.
struct WebMediaFrames {
  private(set) var reports: [String: WebMediaReport] = [:]
  private var order: [String] = []

  mutating func update(_ report: WebMediaReport) {
    order.removeAll { $0 == report.frame }
    guard report.active else { reports[report.frame] = nil; return }
    if reports.count >= 16, let oldest = order.first { reports[oldest] = nil; order.removeFirst() }
    reports[report.frame] = report
    order.append(report.frame)
  }

  mutating func removeAll() { reports.removeAll(); order.removeAll() }

  mutating func remove(_ frame: String) {
    reports[frame] = nil
    order.removeAll { $0 == frame }
  }

  var current: WebMediaReport? {
    let active = order.compactMap { reports[$0] }
    return active.last(where: \.playing) ?? active.last(where: \.top) ?? active.last
  }
}

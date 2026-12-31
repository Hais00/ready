// SPDX-License-Identifier: GPL-3.0-only
import Foundation

/// Directional focus in web pages.
///
/// In an isolated content world,
/// an arrow first belongs to the page, then to the text being edited, then
/// moves the focus to the nearest visible control, then scrolls 40 points.
/// The script also tells which kind of text field has the focus and where it
/// is, never its text: a press then opens Ready's keyboard.
enum WebSpatialScript {
  static let handler = "readySpatial"
  static let move = "__readyMove"

  /// Shows a ring around the focused control while the arrow keys or Tab
  /// are in use. One constructed style sheet: no element or attribute of the
  /// page changes, and nothing here has access to Ready.
  static let ring = #"""
    (() => {
      try {
        const listen = EventTarget.prototype.addEventListener, blue = "#1668e3";
        const target = ':focus-visible:not(body,html,main,[role=main],dialog,[role=dialog],div[tabindex="-1"]:not([role]))';
        const outside = `${target}{outline:3px solid ${blue}!important;outline-offset:2px!important;box-shadow:0 0 0 2px #fff!important}`;
        const inside = `${target}{outline:4px solid ${blue}!important;outline-offset:-4px!important}`;
        const keys = ["ArrowUp", "ArrowDown", "ArrowLeft", "ArrowRight", "Tab"];
        let sheet = null, on = false;
        // An ancestor that cuts off the outside of the control gets the ring inside.
        const clipped = element => {
          const r = element.getBoundingClientRect();
          for (let p = element.parentElement, i = 0; p && p !== document.body && i < 5; p = p.parentElement, i++) {
            if (getComputedStyle(p).overflow === "visible") continue;
            const q = p.getBoundingClientRect();
            if (r.left - q.left < 5 || r.top - q.top < 5 || q.right - r.right < 5 || q.bottom - r.bottom < 5) return true;
          }
          return false;
        };
        const show = path => {
          if (!on) return;
          try {
            sheet ||= new CSSStyleSheet();
            const element = path[0];
            sheet.replaceSync(element instanceof Element && clipped(element) ? inside : outside);
            for (const root of [document, ...path.filter(node => node instanceof ShadowRoot)])
              if (!root.adoptedStyleSheets.includes(sheet)) root.adoptedStyleSheets = [...root.adoptedStyleSheets, sheet];
            sheet.disabled = false;
          } catch {}
        };
        listen.call(window, "keydown", event => {
          if (keys.includes(event.key)) { on = true; show(event.composedPath()); }
        }, true);
        listen.call(window, "focusin", event => show(event.composedPath()), true);
        listen.call(window, "mousedown", () => { on = false; if (sheet) sheet.disabled = true; }, true);
      } catch {}
    })();
    """#

  /// Every frame, in Ready's own content world. The page cannot see it.
  static let isolated = ring + #"""

    (() => {
      const post = value => window.webkit.messageHandlers.\#(handler).postMessage(value);
      const listen = EventTarget.prototype.addEventListener, ignore = EventTarget.prototype.removeEventListener;
      const arrows = {ArrowLeft: "left", ArrowUp: "up", ArrowRight: "right", ArrowDown: "down"};
      const controls = "a[href],area[href],button,input:not([type=hidden]),select,textarea,summary,iframe," +
        "audio[controls],video[controls],[contenteditable]:not([contenteditable=false]),[tabindex]";
      const typed = ["text", "search", "url", "tel", "password", "email"], step = 40;
      const parent = node => node.assignedSlot || node.parentElement || node.getRootNode().host || null;
      const active = () => {
        let e = document.activeElement;
        while (e?.shadowRoot?.activeElement) e = e.shadowRoot.activeElement;
        return e === document.body || e === document.documentElement ? null : e;
      };
      const cut = (a, b) => ({left: Math.max(a.left, b.left), top: Math.max(a.top, b.top),
        right: Math.min(a.right, b.right), bottom: Math.min(a.bottom, b.bottom)});
      const empty = r => !(r.right - r.left >= 2 && r.bottom - r.top >= 2);
      const screen = () => ({left: 0, top: 0, right: innerWidth, bottom: innerHeight});

      function* walk(root) {
        for (const e of root.querySelectorAll("*")) {
          if (e.matches(controls)) yield e;
          if (e.shadowRoot) yield* walk(e.shadowRoot);
        }
      }
      const usable = e => !e.matches(":disabled") && (e.tabIndex >= 0 || (e.localName === "iframe" && !e.hasAttribute("tabindex"))) &&
        !e.closest("[inert]") && e.checkVisibility({visibilityProperty: true});

      // The boxes that scroll around an element, inside out, then the page.
      const page = () => document.scrollingElement || document.documentElement;
      const scrolls = (e, axis) => {
        if (e === page()) return !["hidden", "clip"].includes(getComputedStyle(document.documentElement)["overflow" + axis]);
        return ["auto", "scroll"].includes(getComputedStyle(e)["overflow" + axis]);
      };
      const room = (e, direction) => {
        const x = direction === "left" || direction === "right", forward = direction === "right" || direction === "down";
        if (!scrolls(e, x ? "X" : "Y")) return false;
        const at = Math.abs(x ? e.scrollLeft : e.scrollTop), end = x ? e.scrollWidth - e.clientWidth : e.scrollHeight - e.clientHeight;
        const back = x && getComputedStyle(e).direction === "rtl" ? !forward : forward;
        return back ? at < end - 1 : at > 1;
      };
      function boxes(e) {
        const list = [];
        for (; e; e = parent(e)) {
          if (e === document.body || e === page()) break;
          if ((e.scrollHeight > e.clientHeight + 1 && scrolls(e, "Y")) || (e.scrollWidth > e.clientWidth + 1 && scrolls(e, "X"))) list.push(e);
        }
        list.push(page());
        return list;
      }
      // What shows of a box, or of an element, through the boxes around it.
      function shown(e) {
        let r = e === page() ? screen() : cut(e.getBoundingClientRect(), screen());
        for (let p = parent(e); p && p !== document.body && p !== page() && !empty(r); p = parent(p))
          if (getComputedStyle(p).overflow !== "visible") r = cut(r, p.getBoundingClientRect());
        return r;
      }
      const within = (box, e) => {
        for (let p = parent(e); p; p = parent(p)) if (p === box) return true;
        return false;
      };
      // A dialog or a header may cover it.
      function reachable(e, r) {
        const root = e.getRootNode(), w = r.right - r.left, h = r.bottom - r.top;
        for (const [x, y] of [[0.5, 0.5], [0.1, 0.1], [0.9, 0.1], [0.1, 0.9], [0.9, 0.9]]) {
          const hit = root.elementFromPoint(r.left + w * x, r.top + h * y);
          if (hit && (hit === e || hit === root.host || within(e, hit) || hit.closest("label")?.control === e)) return true;
        }
        return false;
      }

      // https://www.w3.org/TR/css-nav-1/#find-the-shortest-distance
      function distance(direction, from, to) {
        const across = direction === "left" || direction === "right";
        const dx = Math.max(0, to.left - from.right, from.left - to.right), dy = Math.max(0, to.top - from.bottom, from.top - to.bottom);
        const aside = across ? dy : dx, size = r => across ? r.bottom - r.top : r.right - r.left;
        const shared = across ? Math.min(from.bottom, to.bottom) - Math.max(from.top, to.top)
          : Math.min(from.right, to.right) - Math.max(from.left, to.left);
        const area = cut(from, to), overlap = empty(area) ? 0 : (area.right - area.left) * (area.bottom - area.top);
        return Math.hypot(dx, dy) + (shared > 0 ? 0 : (aside + size(from) / 2) * (across ? 30 : 2))
          - 5 * Math.max(0, shared) / Math.max(1, Math.min(size(from), size(to))) - Math.sqrt(overlap);
      }
      const ahead = (direction, a, b) => direction === "left" ? b.left < a.left && b.right < a.right
        : direction === "right" ? b.left > a.left && b.right > a.right
        : direction === "up" ? b.top < a.top && b.bottom < a.bottom : b.top > a.top && b.bottom > a.bottom;

      let aim = null;
      function scroll(box, direction) {
        const now = performance.now(), smooth = !matchMedia("(prefers-reduced-motion: reduce)").matches;
        // Repeats continue from the end of the movement in progress.
        const start = aim?.box === box && now - aim.time < 250 ? aim : {x: box.scrollLeft, y: box.scrollTop};
        const x = start.x + (direction === "left" ? -step : direction === "right" ? step : 0);
        const y = start.y + (direction === "up" ? -step : direction === "down" ? step : 0);
        aim = {box, x, y, time: now};
        box.scrollTo({left: x, top: y, behavior: smooth ? "smooth" : "instant"});
      }

      function go(direction) {
        const from = active(), middle = document.elementFromPoint(innerWidth / 2, innerHeight / 2), view = screen();
        const here = from && shown(from);
        // Nothing focused, or out of sight: enter from the edge.
        const origin = here && !empty(here) ? from.getBoundingClientRect() : {
          left: direction === "left" ? view.right : -1, right: direction === "right" ? 0 : view.right + 1,
          top: direction === "up" ? view.bottom : -1, bottom: direction === "down" ? 0 : view.bottom + 1};
        const found = [];
        for (const e of walk(document)) {
          if (e === from || !usable(e)) continue;
          const r = e.getBoundingClientRect();
          if (empty(cut(r, view)) || !ahead(direction, origin, r)) continue;
          const seen = shown(e);
          if (!empty(seen)) found.push({e, seen, cost: distance(direction, origin, r)});
        }
        found.sort((a, b) => a.cost - b.cost);
        for (const box of boxes(from || middle)) {
          let tries = 0;
          for (const c of found) {
            if (box !== page() && !within(box, c.e)) continue;
            if (++tries > 24) break;
            if (!reachable(c.e, c.seen)) continue;
            c.e.focus({preventScroll: true});
            c.e.scrollIntoView({block: "nearest", inline: "nearest"});
            return true;
          }
          if (room(box, direction)) { scroll(box, direction); return true; }
        }
        return false;
      }
      // A frame has no way to find its neighbours: the main frame continues.
      function move(direction) {
        if (go(direction)) return true;
        post(window === window.top ? {edge: direction} : {leave: direction});
        return false;
      }
      globalThis.\#(move) = move;

      // Where the caret is, or null for fields that do not say.
      function caret(e) {
        if (e.isContentEditable) {
          const s = e.getRootNode().getSelection?.() || getSelection();
          return [s.focusNode, s.focusOffset, s.anchorNode, s.anchorOffset];
        }
        return [e.value, e.selectionStart, e.selectionEnd];
      }
      // Who uses an arrow in the focused control: "own" for WebKit, "caret"
      // for WebKit while the caret can still move, null for the navigation.
      function edits(e, direction) {
        const upright = direction === "up" || direction === "down";
        if (e.isContentEditable || e.localName === "textarea") return "caret";
        if (e.localName === "select") return e.multiple || e.size > 1 ? "own" : null;
        if (e.localName !== "input" || e.readOnly) return null;
        if (typed.includes(e.type) && e.selectionStart !== null) return "caret";
        if (e.type === "email") return upright ? null : "count";
        // Numbers and dates change with up and down, a slider with all four.
        if (e.type === "range") return "own";
        return ["number", "date", "time", "datetime-local", "month", "week"].includes(e.type) ? (upright ? "own" : "count") : null;
      }

      let before = null, run = null;
      const last = event => {
        const direction = arrows[event.key], focused = active();
        // The page used the key, or moved the focus itself.
        if (!direction || event.defaultPrevented || focused !== before || focused?.localName === "iframe") return;
        const kind = focused && edits(focused, direction);
        if (kind === "own") return;
        if (kind === "count") {
          // The field hides its caret. After as many steps as it has
          // characters, or parts of a date, the caret is at the end.
          if (run?.focused !== focused || run.direction !== direction) run = {focused, direction, left: focused.value.length || 6};
          if (run.left-- > 0) return;
        }
        if (kind === "caret") {
          const old = caret(focused);
          setTimeout(() => {
            if (active() !== focused) return;
            const now = caret(focused);
            if (now.every((value, i) => value === old[i])) move(direction);
          });
          return;
        }
        event.preventDefault();
        move(direction);
      };
      listen.call(window, "keydown", event => {
        if (!arrows[event.key]) run = null;
        if (!arrows[event.key] || event.altKey || event.ctrlKey || event.metaKey || event.shiftKey || event.isComposing) return;
        before = active();
        // After every listener of the page.
        ignore.call(window, "keydown", last);
        listen.call(window, "keydown", last, {once: true});
      }, true);

      // Enter follows links and presses buttons. These controls only answer Space.
      const spaces = ["checkbox", "radio", "switch", "menuitemcheckbox", "menuitemradio"];
      let space = false;
      const focus = () => {
        const e = active(), now = !!e && spaces.includes(e.localName === "input" ? e.type : e.getAttribute("role"));
        if (now !== space) { space = now; post({space}); }
      };
      listen.call(window, "focusin", focus, true);
      listen.call(window, "focusout", () => setTimeout(focus), true);

      // The focused text field. Another frame can report before this one ends.
      const frame = Math.random().toString(36).slice(2), kinds = {text: "text", search: "text", tel: "text",
        url: "url", email: "email", password: "password", number: "number"};
      const kind = e => {
        if (!e || e.inputMode === "none" || e.getAttribute("aria-disabled") === "true") return null;
        if (e.isContentEditable) return "text";
        if (e.localName !== "textarea" && e.localName !== "input" || e.readOnly || e.disabled) return null;
        const type = e.localName === "input" ? kinds[e.type] ?? null : "text";
        return type && ["numeric", "decimal"].includes(e.inputMode) ? "number" : type;
      };
      let told = "null";
      const tell = () => {
        const e = active(), type = kind(e);
        let field = null;
        if (type) {
          field = {kind: type};
          if (window === window.top) {
            const r = e.getBoundingClientRect(), part = y => Math.round(Math.max(0, Math.min(1, y / innerHeight)) * 1000) / 1000;
            field.top = part(r.top);
            field.bottom = part(r.bottom);
          }
        }
        const text = JSON.stringify(field);
        if (text !== told) { told = text; post({frame, field}); }
      };
      let scrolled = 0;
      // After the page has scrolled to the new focus.
      listen.call(window, "focusin", () => setTimeout(tell), true);
      listen.call(window, "focusout", () => setTimeout(tell), true);
      listen.call(window, "scroll", () => {
        if (told === "null") return;
        clearTimeout(scrolled);
        scrolled = setTimeout(tell, 120);
      }, {capture: true, passive: true});
      listen.call(window, "pagehide", () => { if (told !== "null") { told = "null"; post({frame, field: null}); } });
      listen.call(window, "pageshow", () => setTimeout(tell));
    })();
    """#

}

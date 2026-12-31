// SPDX-License-Identifier: GPL-3.0-only
// This closure lives in a separate WKContentWorld. Nothing in page JS can
// choose the route, start a native process or supply paths to the driver.
const sessions = new Map();
const protectedVideo = new WeakSet();
let declined = new WeakMap();
let external = false;
let observer;

function sourceFor(video) {
    if (video.srcObject || video.mediaKeys || video.webkitKeys || protectedVideo.has(video))
        return;
    const url = video.currentSrc || video.src;
    if (!/^https?:\/\//i.test(url))
        return;
    const parsed = new URL(url);
    if (parsed.username || parsed.password || parsed.hash)
        return;
    const source = Array.from(video.querySelectorAll('source')).find(s => s.src === url);
    const type = source?.type.split(';')[0].trim().toLowerCase();
    if (/\.m3u8?$/i.test(parsed.pathname) || ['application/vnd.apple.mpegurl', 'application/x-mpegurl'].includes(type))
        return { url, kind: 'hls' };
    if (/\.(mp4|m4v)$/i.test(parsed.pathname) || type === 'video/mp4')
        return { url, kind: 'mp4' };
}

function snapshot(video) {
    return { position: video.currentTime, finite: Number.isFinite(video.duration), playing: !video.paused && !video.ended, rate: video.playbackRate };
}

// Reload just the media resource, keeping the element and its listeners,
// volume and page state. Do not seek a live stream to a VOD timestamp.
function resume(video, state) {
    if (state.finite && Number.isFinite(video.duration) && state.position < video.duration
        && Math.abs(state.position - video.currentTime) > 0.075)
        video.currentTime = state.position;
    if (state.rate > 0)
        video.playbackRate = state.rate;
    if (state.playing && video.paused)
        video.play().catch(() => {}); // Never override a user-gesture requirement.
}

function promote(video) {
    if (!external || !(video instanceof HTMLVideoElement) || !video.isConnected || video.ended
        || video.paused || sessions.has(video) || sessions.size >= 4)
        return;
    const source = sourceFor(video);
    if (!source || declined.get(video) === source.url)
        return;
    const original = video.getAttribute('src');
    const controller = new AbortController();
    const { signal } = controller;
    const cleanup = [];
    let state, blob, started = false, prepared = false;
    const owns = () => !video.srcObject && !!blob && video.getAttribute('src') === blob;
    const same = () => !video.srcObject && video.getAttribute('src') === original
        && sourceFor(video)?.url === source.url;

    function stop(restore, failed = false) {
        if (signal.aborted)
            return;
        const replace = restore && owns();
        const playback = started ? snapshot(video) : state;
        if (failed)
            declined.set(video, source.url);
        sessions.delete(video);
        if (!sessions.size) observer?.disconnect();
        controller.abort();
        clearTimeout(timer);
        for (const fn of cleanup.reverse()) {
            try { fn(); } catch {}
        }
        // A page may have replaced our URL or selected a MediaStream.
        // Never undo the application's selection.
        if (!replace || video.srcObject || (video.hasAttribute('src') && !owns()))
            return;
        if (original === null) {
            video.removeAttribute('src');
            video.load();
        } else
            video.setAttribute('src', original);
        if (!video.isConnected)
            return;
        const restored = () => {
            if (!sessions.has(video) && same())
                resume(video, playback);
        };
        video.addEventListener('loadedmetadata', restored, { once: true });
        // Preserve the default playback position before the first frame
        // is presented. preload=none still needs an explicit start.
        if (playback.position > 0 && playback.finite)
            video.currentTime = playback.position;
        if (playback.playing && video.preload === 'none')
            video.play().catch(() => {});
    }

    function fail() { stop(true, true); }
    function claim() {
        if (signal.aborted || state || !external || !same() || video.ended || video.paused || !video.isConnected) {
            stop(false);
            throw new DOMException('Source or display changed', 'AbortError');
        }
        state = snapshot(video);
        // HLS.js assigns its own MediaSource object URL synchronously.
        queueMicrotask(() => {
            if (signal.aborted)
                return;
            if (!blob && video.src.startsWith('blob:'))
                blob = video.getAttribute('src');
            if (!owns())
                fail();
        });
    }
    function attach(mediaSource) {
        claim();
        blob = URL.createObjectURL(mediaSource);
        cleanup.push(() => URL.revokeObjectURL(blob));
        video.src = blob;
    }
    function activate() {
        if (signal.aborted || started || !prepared || !owns() || video.readyState < 1)
            return;
        started = true;
        clearTimeout(timer);
        resume(video, state);
    }
    function ready() {
        prepared = true;
        activate();
    }
    function changed() {
        if (!video.isConnected)
            stop(true);
        else if (state ? !owns() : !same())
            stop(false);
    }
    const timer = setTimeout(fail, 15000);
    if (!sessions.size) {
        observer ??= new MutationObserver(checkSessions);
        observer.observe(document, { subtree: true, childList: true, attributes: true, attributeFilter: ['src'] });
    }
    sessions.set(video, { stop, changed });
    video.addEventListener('loadedmetadata', activate, { signal });
    video.addEventListener('error', () => { if (owns()) fail(); }, { signal });
    video.addEventListener('emptied', () => { if (state) changed(); }, { signal });
    video.addEventListener('encrypted', fail, { signal });
    const ctx = {
        video, url: source.url, signal,
        position: Number.isFinite(video.duration) && video.currentTime >= 0.075 ? video.currentTime : 0,
        attach, claim, ready, fail,
        cleanup(fn) { if (signal.aborted) fn(); else cleanup.push(fn); }
    };
    try {
        const run = source.kind === 'hls' ? (hls ??= hlsAdapter()) : (mp4 ??= mp4Adapter());
        Promise.resolve(run(ctx)).catch(fail);
    } catch { fail(); }
}

function playing(event) { promote(event.target); }
function encrypted(event) { protectedVideo.add(event.target); }
function checkSessions() {
    for (const session of Array.from(sessions.values()))
        session.changed();
}
function route(enabled) {
    if (external === enabled)
        return;
    external = enabled;
    if (!enabled) {
        observer?.disconnect();
        document.removeEventListener('playing', playing, true);
        document.removeEventListener('encrypted', encrypted, true);
        for (const session of Array.from(sessions.values()))
            session.stop(true);
        declined = new WeakMap();
        return;
    }
    document.addEventListener('playing', playing, true);
    document.addEventListener('encrypted', encrypted, true);
    for (const video of document.querySelectorAll('video'))
        promote(video);
}
globalThis.__readyRoute = route;
addEventListener('pagehide', () => route(false));
route(!!globalThis.__readyExternal);

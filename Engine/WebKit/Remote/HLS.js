// SPDX-License-Identifier: GPL-3.0-only
// Executed inside Ready's isolated content world, with hls.light.min.js.
async function readyHLS(ctx) {
  const {video, signal} = ctx;
  const Hls = globalThis.Hls;
  let hls, deadline, ownedURL;
  let stopped = false, claimed = false, buffered = false, announced = false;
  const requests = new Set();

  function stop() {
    if (stopped) return;
    stopped = true;
    clearTimeout(deadline);
    for (const request of requests) request.abort();
    requests.clear();
    video.removeEventListener('canplay', playable);
    video.removeEventListener('encrypted', protectedMedia);
    video.removeEventListener('waitingforkey', protectedMedia);
    video.removeEventListener('error', mediaError);
    // Route.js owns restoration. An ordinary destroy() may remove src
    // and call load() before it restores the native player. Detach first,
    // including when the page selected another src or a MediaStream.
    try {
      if (ownedURL) hls.transferMedia();
    } finally {
      if (ownedURL) URL.revokeObjectURL(ownedURL);
      hls?.destroy();
    }
  }

  function fail(reason) {
    if (stopped || signal.aborted) return;
    // Route.js must see the blob it owns before teardown can remove it.
    try { ctx.fail(new Error(reason)); } finally { stop(); }
  }

  function protectedMedia() { fail('Protected HLS'); }
  function mediaError() { fail('HLS playback failed'); }

  function playable() {
    if (!claimed || !buffered || announced || stopped || signal.aborted) return;
    if (video.mediaKeys || video.webkitKeys) return protectedMedia();
    if (video.readyState < 3 || !video.buffered.length) return;
    announced = true;
    clearTimeout(deadline);
    ctx.ready();
  }

  function checkPlaylist(text) {
    if (!text.startsWith('#EXTM3U') || text.includes('\0') || /#EXT-X-(?:SESSION-)?KEY\b/i.test(text))
      throw new Error('Unsupported or protected HLS playlist');
    // The light player has no alternate audio controller. Do not silently
    // replace a presentation with its video-only rendition.
    if (/^#EXT-X-MEDIA:(?=[^\r\n]*\bTYPE=AUDIO\b)[^\r\n]*\bURI\s*=/im.test(text))
      throw new Error('HLS requires an external audio rendition');
    if (/^#EXT-X-CONTENT-STEERING:/im.test(text))
      throw new Error('Unsupported HLS steering');
    return text;
  }

  // Inspect container metadata before passing a segment to the demuxer.
  // Never look for box identifiers in compressed audio/video samples.
  function checkSegment(data) {
    let start = 0;
    while (start + 10 <= data.length && data[start] === 73 && data[start + 1] === 68 && data[start + 2] === 51) {
      let size = 0;
      for (const byte of data.subarray(start + 6, start + 10)) {
        if (byte > 127) throw new Error('Invalid HLS metadata');
        size = size * 128 + byte;
      }
      start += 10 + size + ((data[start + 5] & 16) ? 10 : 0);
    }
    if (data[start] === 0x47) {
      if ((data.length - start) % 188) throw new Error('Truncated TS');
      for (let i = start; i + 188 <= data.length; i += 188) {
        if (data[i] !== 0x47 || (data[i + 3] & 0xc0)) throw new Error('Invalid or scrambled TS');
      }
    } else {
      const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
      for (let i = start; i < data.length;) {
        if (i + 8 > data.length) throw new Error('Truncated HLS box');
        const type = view.getUint32(i + 4);
        let size = view.getUint32(i);
        if (!size) size = data.length - i;
        if (size === 1 && i + 16 <= data.length && !view.getUint32(i + 8)) size = view.getUint32(i + 12);
        if (size < 8 || i + size > data.length) throw new Error('Invalid HLS box');
        if (type !== 0x6d646174) {
          if (size > 2 << 20) throw new Error('Large HLS metadata');
          const metadata = new TextDecoder('iso-8859-1').decode(data.subarray(i, i + size));
          if (/pssh|encv|enca|sinf|tenc|senc/.test(metadata)) throw new Error('Protected fMP4');
        }
        i += size;
      }
    }
  }

  // hls.js 1.7.5 loader contract. A single loader is used for every
  // request type, including playlist refreshes and quality switches.
  class Loader {
    constructor() {
      this.stats = {aborted: false, loaded: 0, total: 0, retry: 0, chunkCount: 0, bwEstimate: 0,
        loading: {start: 0, first: 0, end: 0}, parsing: {start: 0, end: 0}, buffering: {start: 0, first: 0, end: 0}};
      this.context = null;
    }
    getResponseHeader(name) { return this.response?.headers.get(name) ?? null; }
    getCacheAge() {
      const age = this.getResponseHeader('age');
      return age !== null && Number.isFinite(+age) ? +age : null;
    }
    destroy() {
      if (!this.stats.loading.end) this.abort();
      this.context = this.response = null;
    }
    abort() {
      if (this.stats.aborted || this.stats.loading.end) return;
      this.stats.aborted = true;
      this.controller?.abort();
      this.callbacks?.onAbort?.(this.stats, this.context, this.response ?? null);
    }
    async load(context, config, callbacks) {
      if (stopped || signal.aborted) return;
      const stats = this.stats;
      this.context = context;
      this.callbacks = callbacks;
      this.controller = new AbortController();
      stats.loading.start = performance.now();
      requests.add(this);
      const timeout = setTimeout(() => this.controller.abort(), 15000);
      try {
        const playlist = context.type === 'manifest' || context.type === 'level';
        if (!playlist && (context.type !== 'media-fragment' || context.frag?.encrypted || context.keyInfo))
          throw new Error('Refused HLS resource');
        const url = new URL(context.url);
        if (!['https:', 'http:'].includes(url.protocol) || url.username || url.password)
          throw new Error('Invalid HLS URL');
        const limit = playlist ? 1 << 20 : 32 << 20;
        const headers = new Headers();
        const start = context.rangeStart || 0, end = context.rangeEnd || 0;
        if (start || end) {
          if (playlist || !Number.isSafeInteger(start) || !Number.isSafeInteger(end) ||
              start < 0 || end <= start || end - start > limit) throw new Error('Invalid HLS range');
          headers.set('Range', 'bytes=' + start + '-' + (end - 1));
        }
        const response = this.response = await fetch(url.href, {
          mode: 'cors', credentials: video.crossOrigin === 'use-credentials' ? 'include' : 'same-origin',
          signal: this.controller.signal, headers, cache: playlist ? 'no-cache' : 'default'
        });
        stats.loading.first = performance.now();
        const declared = Number(response.headers.get('content-length'));
        if (!response.ok || !response.body || !Number.isSafeInteger(declared) || declared < 0 ||
            declared > limit || (end && response.status !== 206))
          throw new Error('HLS resource unavailable');
        const reader = response.body.getReader();
        let data = new Uint8Array(declared > 0 ? declared : 65536);
        for (;;) {
          const {value, done} = await reader.read();
          if (done) break;
          const size = stats.loaded + value.byteLength;
          if (size > limit) throw new Error('HLS resource too large');
          if (size > data.length) {
            const larger = new Uint8Array(Math.min(limit, Math.max(size, data.length * 2)));
            larger.set(data);
            data = larger;
          }
          data.set(value, stats.loaded);
          stats.loaded = size;
        }
        if (stopped || signal.aborted || stats.aborted) return;
        if (!stats.loaded || (end && end - start !== stats.loaded)) throw new Error('Incomplete HLS resource');
        if (data.length !== stats.loaded) data = data.slice(0, stats.loaded);
        if (!playlist) checkSegment(data);
        const body = playlist ? checkPlaylist(new TextDecoder('utf-8', {fatal: true}).decode(data)) : data.buffer;
        stats.total = stats.loaded;
        stats.loading.end = performance.now();
        stats.bwEstimate = stats.loaded * 8000 / Math.max(1, stats.loading.end - stats.loading.first);
        callbacks.onProgress?.(stats, context, body, response);
        if (!stopped && !signal.aborted && !stats.aborted)
          callbacks.onSuccess({data: body, url: response.url, code: response.status}, stats, context, response);
      } catch {
        if (!stats.aborted && !signal.aborted && !stopped) fail('HLS resource refused or unavailable');
      } finally {
        clearTimeout(timeout);
        requests.delete(this);
        this.callbacks = null;
      }
    }
  }

  function tracks(_, data) {
    if (stopped || signal.aborted) return;
    const codecs = [data.video, data.audio, data.audiovideo].filter(Boolean)
      .flatMap(track => (track.codec || track.levelCodec || '').split(',')).map(codec => codec.trim());
    const avc = codec => /^avc[13]\.[0-9a-f]{6}$/i.test(codec);
    const aac = codec => /^mp4a\.40\.(2|5|29)$/i.test(codec);
    if (!codecs.some(avc) || !codecs.every(codec => avc(codec) || aac(codec)) ||
        !MediaSource.isTypeSupported('video/mp4; codecs="' + codecs.join(',') + '"'))
      return fail('Unsupported HLS codecs');
    if (claimed) return;
    if (video.srcObject || video.mediaKeys || video.webkitKeys) return protectedMedia();
    // startFragPrefetch lets WebKit keep playing the original URL until
    // the selected level and the first actual tracks have been inspected.
    try {
      ctx.claim();
      claimed = true;
      hls.attachMedia(video);
      ownedURL = video.getAttribute('src');
      if (!ownedURL?.startsWith('blob:')) return fail('Missing MediaSource URL');
      video.addEventListener('error', mediaError);
    } catch { fail('Could not attach the HLS media source'); }
  }

  if (signal.aborted) return;
  ctx.cleanup(stop);
  try {
    if (typeof Hls !== 'function' || Hls.version !== '1.7.5' || typeof MediaSource !== 'function' ||
        !Hls.isSupported() || video.srcObject || video.mediaKeys || video.webkitKeys)
      return fail('HLS media source unavailable');
    video.addEventListener('encrypted', protectedMedia);
    video.addEventListener('waitingforkey', protectedMedia);
    video.addEventListener('canplay', playable);
    hls = new Hls({loader: Loader, enableWorker: false, preferManagedMediaSource: false,
      emeEnabled: false, lowLatencyMode: false, progressive: false, testBandwidth: false,
      startFragPrefetch: true, liveDurationInfinity: true,
      startPosition: video.duration !== Infinity && ctx.position > 0 && Number.isFinite(ctx.position) ? ctx.position : -1,
      backBufferLength: 15, maxBufferLength: 20, maxMaxBufferLength: 40, maxBufferSize: 32 << 20,
      frontBufferFlushThreshold: 45, liveMaxUnchangedPlaylistRefresh: 5});
    hls.on(Hls.Events.ERROR, (_, event) => {
      if (event.fatal) fail('HLS media error');
    });
    hls.on(Hls.Events.BUFFER_CODECS, tracks);
    hls.on(Hls.Events.FRAG_BUFFERED, () => { buffered = true; playable(); });
    deadline = setTimeout(() => fail('HLS startup timed out'), 20000);
    hls.loadSource(ctx.url);
  } catch { fail('Could not start HLS'); }
}

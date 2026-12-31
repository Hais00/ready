// SPDX-License-Identifier: GPL-3.0-only
// Runs in Ready's isolated content world. MP4Box is the pinned dependency
// in the enclosing closure. All network access stays in WebKit.
async function readyMP4(ctx) {
    const { video, signal } = ctx;
    const MiB = 1024 * 1024;
    const lifetime = new AbortController();
    const active = lifetime.signal;
    let input, source, buffer, startup, wake;
    let playing = false, seekTo = null;
    const requireMP4 = ok => { if (!ok) throw new Error("Unsupported MP4 stream"); };
    const close = () => {
        if (active.aborted) return;
        clearTimeout(startup);
        lifetime.abort();
        releaseReader();
        if (source?.readyState === "open" && buffer?.updating) {
            try { buffer.abort(); } catch {}
        }
        wake?.();
    };
    const refuse = () => {
        if (active.aborted || signal.aborted) return;
        close();
        ctx.fail(new Error("Ready could not stream this MP4"));
    };
    const check = () => requireMP4(!active.aborted && !signal.aborted && !video.mediaKeys);
    const listen = (target, name, fn) => target.addEventListener(name, fn, { signal: active });
    const pause = ms => new Promise(resolve => {
        const timer = setTimeout(finish, ms);
        function finish() { clearTimeout(timer); wake = null; resolve(); }
        wake = finish;
    });
    function waitFor(target, event, start) {
        check();
        return new Promise((resolve, reject) => {
            const timer = setTimeout(bad, 15000);
            function done() {
                clearTimeout(timer);
                target.removeEventListener(event, good);
                target.removeEventListener("error", bad);
                active.removeEventListener("abort", bad);
            }
            function good() { done(); resolve(); }
            function bad() { done(); reject(new Error("MP4 operation interrupted")); }
            target.addEventListener(event, good);
            target.addEventListener("error", bad);
            active.addEventListener("abort", bad);
            try { start(); } catch (error) { done(); reject(error); }
        });
    }

    // One forward reader plus a short look-behind for interleaved chunks.
    // Seeking, or skipping a large mdat to reach moov, opens a byte range.
    let chunks = [], end = 0, total = Infinity, ranged = false, eof = false;
    let responseEnd = Infinity, validator = null;
    function releaseReader() {
        input?.cancel().catch(() => {});
        input = null;
        chunks = [];
    }
    async function network(operation) {
        const timeout = setTimeout(refuse, 15000);
        try { return await operation; }
        finally { clearTimeout(timeout); }
    }
    async function connect(offset) {
        check();
        releaseReader();
        const response = await network(fetch(ctx.url, {
            mode: "cors", credentials: video.crossOrigin === "use-credentials" ? "include" : "same-origin",
            headers: { Range: "bytes=" + offset + "-" }, signal: active
        }));
        check();
        ranged = response.status === 206;
        requireMP4(response.body && (ranged || (!offset && response.status === 200)));
        const encoding = response.headers.get("Content-Encoding");
        requireMP4(!encoding || encoding === "identity");
        const tag = response.headers.get("ETag") || response.headers.get("Last-Modified");
        if (validator) requireMP4(tag === validator);
        validator = tag;
        let size = Infinity;
        const range = response.headers.get("Content-Range");
        if (ranged && range) {
            const match = /^bytes (\d+)-(\d+)\/(\d+)$/i.exec(range);
            requireMP4(match && +match[1] === offset && +match[2] >= offset && +match[2] < +match[3]);
            size = +match[3];
            responseEnd = +match[2] + 1;
        } else {
            const length = response.headers.get("Content-Length");
            if (length !== null) size = offset + Number(length);
            responseEnd = size;
        }
        if (size !== Infinity) {
            requireMP4(Number.isSafeInteger(size) && size > offset && (total === Infinity || size === total));
            total = size;
        }
        input = response.body.getReader();
        chunks = [];
        end = offset;
        eof = false;
    }
    async function bytes(offset, length, optional = false) {
        check();
        const after = offset + length;
        requireMP4(Number.isSafeInteger(after) && offset >= 0 && length > 0 && length <= 16 * MiB);
        if (optional && offset === total) return null;
        requireMP4(after <= total);
        if (!input || offset < (chunks[0]?.at ?? end) || offset > end + 2 * MiB) {
            requireMP4(!input || ranged);
            await connect(offset);
        }
        const result = new Uint8Array(length);
        let cursor = offset;
        while (cursor < after) {
            check();
            if (cursor >= end) {
                if (!eof) {
                    const { value, done } = await network(input.read());
                    check();
                    eof = done;
                    if (!done) {
                        requireMP4(value.byteLength && value.byteLength <= 16 * MiB && end + value.byteLength <= responseEnd);
                        chunks.push({ at: end, data: value });
                        requireMP4(chunks.length <= 2048);
                        end += value.byteLength;
                        while (chunks.length > 1 && chunks[0].at + chunks[0].data.length <= Math.min(cursor, end - 2 * MiB))
                            chunks.shift();
                    }
                }
                if (eof) {
                    if (end === responseEnd && end < total) { await connect(end); continue; }
                    requireMP4(optional && cursor === offset && end === offset && (total === Infinity || end === total));
                    total = end;
                    return null;
                }
                if (cursor >= end) continue;
            }
            const chunk = chunks.find(c => c.at <= cursor && cursor < c.at + c.data.length);
            requireMP4(chunk);
            const n = Math.min(after - cursor, chunk.at + chunk.data.length - cursor);
            result.set(chunk.data.subarray(cursor - chunk.at, cursor - chunk.at + n), cursor - offset);
            cursor += n;
        }
        return result;
    }

    const read32 = (data, pos) => new DataView(data.buffer, data.byteOffset, data.byteLength).getUint32(pos);
    const read64 = (data, pos) => read32(data, pos) * 4294967296 + read32(data, pos + 4);
    const typeAt = (data, pos) => String.fromCharCode(...data.subarray(pos + 4, pos + 8));
    function join(parts) {
        const n = parts.reduce((sum, part) => sum + part.byteLength, 0);
        requireMP4(n > 0 && n <= 20 * MiB);
        const result = new Uint8Array(n);
        let pos = 0;
        for (const part of parts) {
            result.set(part, pos);
            pos += part.byteLength;
        }
        return result;
    }
    async function atom(at, optional = false) {
        const header = await bytes(at, 8, optional);
        if (!header) return null;
        const type = typeAt(header, 0);
        let size = read32(header, 0), prefix = 8;
        if (size === 1) {
            size = read64(await bytes(at + 8, 8), 0);
            prefix = 16;
        } else if (!size) size = total - at;
        requireMP4(size >= prefix && Number.isSafeInteger(at + size) && at + size <= total);
        return { at, type, size, prefix, next: at + size };
    }

    // Preflight tables before MP4Box constructs per-sample objects.
    // Decline protected sample descriptions, auxiliary encryption data,
    // external data references and any change of sample description.
    function inspect(data, root) {
        requireMP4(data.length <= 4 * MiB && read32(data, 0) === data.length);
        const text = new TextDecoder("latin1").decode(data);
        requireMP4(!/pssh|encv|enca|sinf|schm|tenc|senc|saiz|saio|seig|uuid|ipro/.test(text));
        let count = 0, samples = 0;
        const children = [];
        function walk(parent, start, end, depth) {
            requireMP4(depth < 8);
            for (let at = start; at < end;) {
                const size = read32(data, at), name = typeAt(data, at);
                requireMP4(++count <= 8192 && size >= 8 && at + size <= end);
                children.push({ name, at, size, parent });
                if (["trak", "mdia", "minf", "dinf", "stbl", "edts", "mvex", "traf"].includes(name))
                    walk(at, at + 8, at + size, depth + 1);
                if (name === "stsd") {
                    requireMP4(size >= 32 && read32(data, at + 12) === 1 &&
                        ["avc1", "hvc1", "mp4a"].includes(typeAt(data, at + 16)) && read32(data, at + 28) === 1);
                } else if (name === "dref") {
                    requireMP4(size === 28 && read32(data, at + 12) === 1 &&
                        typeAt(data, at + 16) === "url " && read32(data, at + 24) === 1);
                } else if (name === "stsz" || name === "stz2") {
                    requireMP4(name === "stsz" && size >= 20);
                    const n = read32(data, at + 16);
                    samples += n;
                    requireMP4(samples <= 250000 && (read32(data, at + 12) || size === 20 + n * 4));
                } else if (name === "sbgp" || name === "sgpd") {
                    const version = data[at + 8];
                    const countAt = 16 + 4 * version;
                    requireMP4(version <= (name === "sgpd" ? 2 : 1) && size >= countAt + 4 &&
                        read32(data, at + countAt) <= 250000);
                } else if (["stco", "co64", "stts", "stss", "stsc", "ctts", "trun", "elst"].includes(name)) {
                    requireMP4(size >= 16 && read32(data, at + 12) <= 250000);
                }
                at += size;
            }
        }
        requireMP4(typeAt(data, 0) === root);
        walk(0, 8, data.length, 0);
        return children;
    }

    function supportedVideo(track) {
        const sample = file.getTrackById(track.id)?.mdia?.minf?.stbl?.stsd?.entries?.[0];
        if (sample?.type === "avc1")
            return /^avc1\.(42|4d|64)[0-9a-f]{4}$/i.test(track.codec);
        // Only hvc1 carries the complete, fixed decoder configuration in
        // the sample entry. The Main 10 profile alone also allows 8 bits.
        if (sample?.type !== "hvc1" || !/^hvc1\.2\.[0-9a-f]{1,8}\.[LH]\d{1,3}(?:\.[0-9a-f]{1,2}){0,6}$/i.test(track.codec))
            return false;
        const config = sample.hvcC;
        if (config?.configurationVersion !== 1 || config.general_profile_space !== 0 ||
            config.general_profile_idc !== 2 || config.chroma_format_idc !== 1 ||
            config.bit_depth_luma_minus8 !== 2 || config.bit_depth_chroma_minus8 !== 2 ||
            config.lengthSizeMinusOne !== 3 || config.size < config.hdr_size + 23)
            return false;
        // MP4Box 2.6.0 reads only one bit of numTemporalLayers. Check
        // all three bits in the original configuration before rewriting it.
        const flags = init[config.start + config.hdr_size + 21];
        if (((flags >> 3) & 7) !== 1 || !(flags & 4)) return false;
        return [32, 33, 34].every(type => {
            const groups = config.nalu_arrays.filter(group => group.nalu_type === type);
            const bytes = groups[0]?.[0]?.data;
            return groups.length === 1 && groups[0].completeness === 1 && groups[0].length === 1 &&
                bytes?.length >= 3 && bytes.length <= 4096 && bytes[0] === type * 2 && bytes[1] === 1;
        });
    }

    let offset = 0, mdat, file, movie, tracks, fragmented, init;
    async function metadata() {
        let ftyp, moov;
        for (let i = 0; i < 32; ++i) {
            const box = await atom(offset);
            offset = box.next;
            if (box.type === "ftyp") {
                requireMP4(!ftyp && box.size <= 4096);
                ftyp = await bytes(box.at, box.size);
            } else if (box.type === "moov") {
                requireMP4(ftyp && box.size <= 4 * MiB);
                moov = await bytes(box.at, box.size);
                break;
            } else if (box.type === "mdat") {
                requireMP4(!mdat);
                mdat = box;
            } else requireMP4(["free", "wide", "skip"].includes(box.type));
        }
        requireMP4(ftyp && moov);
        const boxes = inspect(moov, "moov");
        const entries = boxes.filter(b => b.name === "trak").length;
        requireMP4(entries >= 1 && entries <= 2 && boxes.filter(b => b.name === "dref").length === entries);
        await pause(0);
        check();
        file = MP4Box.createFile();
        file.onError = () => { throw new Error("Invalid MP4 metadata"); };
        file.onReady = info => { movie = info; };
        init = join([ftyp, moov]);
        init.buffer.fileStart = 0;
        file.appendBuffer(init.buffer);
        requireMP4(movie && movie.tracks.length === entries);
        await pause(0);
        check();
        tracks = movie.tracks.map(t => ({ ...t, samples: file.getTrackSamplesInfo(t.id), index: 0 }));
        const [picture] = tracks.filter(t => t.type === "video");
        requireMP4(picture && supportedVideo(picture));
        for (const t of tracks) {
            requireMP4(t.timescale > 0 && (t === picture || (t.type === "audio" && t.codec === "mp4a.40.2")));
            requireMP4(!t.edits || (t.edits.length === 1 && t.edits[0].media_time >= 0 &&
                       t.edits[0].media_rate_integer === 1 && !t.edits[0].media_rate_fraction));
        }
        fragmented = movie.isFragmented;
        const mime = 'video/mp4; codecs="' + tracks.map(t => t.codec).join(",") + '"';
        requireMP4(MediaSource.isTypeSupported(mime));
        if (fragmented) {
            requireMP4(!mdat && tracks.every(t => !t.samples.length));
        } else {
            for (let i = 0; !mdat && i < 32; ++i) {
                const box = await atom(offset);
                offset = box.next;
                if (box.type === "mdat") mdat = box;
                else requireMP4(["free", "wide", "skip"].includes(box.type));
            }
            requireMP4(mdat && tracks.every(t => t.samples.length && t.samples[0].is_sync));
            file.onSegment = () => {};
            for (const t of tracks) file.setSegmentOptions(t.id, null, { nbSamples: 32 });
            init = new Uint8Array(file.initializeSegmentation().buffer);
        }
        return mime;
    }

    // Preserve muxed movie fragments. Explicit file offsets used by some
    // MP4 writers must become moof-relative for MSE. Replace the removed
    // eight-byte field with a free box, keeping every trun offset valid.
    async function fragment() {
        for (let i = 0; i < 32; ++i) {
            const box = await atom(offset, true);
            if (!box || box.type === "mfra") return null;
            offset = box.next;
            if (["styp", "sidx", "emsg", "free", "prft"].includes(box.type)) continue;
            requireMP4(box.type === "moof" && box.size <= MiB);
            const moof = await bytes(box.at, box.size);
            const entries = inspect(moof, "moof");
            const view = new DataView(moof.buffer);
            const headers = entries.filter(b => b.name === "tfhd");
            requireMP4(headers.length && headers.length === entries.filter(b => b.name === "traf").length);
            for (const { at, size, parent } of headers) {
                requireMP4(size >= 16 && tracks.some(t => t.id === read32(moof, at + 12)));
                let flags = read32(moof, at + 8);
                if (flags & 1) {
                    requireMP4(size >= 24 && read64(moof, at + 16) === box.at);
                    moof.copyWithin(at + 16, at + 24, at + size);
                    view.setUint32(at, size - 8);
                    view.setUint32(at + size - 8, 8);
                    view.setUint32(at + size - 4, 0x66726565); // free
                    flags &= ~1;
                } else requireMP4((flags & 0x20000) || headers.length === 1);
                view.setUint32(at + 8, flags | 0x20000);
                requireMP4(entries.some(b => b.parent === parent && b.name === "tfdt") &&
                    entries.some(b => b.parent === parent && b.name === "trun" && (read32(moof, b.at + 8) & 1)));
            }
            const media = await atom(offset);
            requireMP4(media.type === "mdat" && media.size <= 16 * MiB);
            offset = media.next;
            return join([moof, await bytes(media.at, media.size)]);
        }
        throw new Error("Missing MP4 fragment");
    }

    let boundary;
    function locate(time) {
        const select = (track, seconds, key) => {
            const samples = track.samples;
            let lo = 0, hi = samples.length;
            while (lo + 1 < hi) {
                const mid = (lo + hi) >>> 1;
                if (samples[mid].dts <= seconds * track.timescale) lo = mid;
                else hi = mid;
            }
            if (key) while (lo > 0 && !samples[lo].is_sync) --lo;
            track.index = lo;
            return samples[lo].dts / track.timescale;
        };
        const picture = tracks.find(t => t.type === "video");
        const key = select(picture, time, true);
        boundary = key;
        for (const t of tracks) if (t !== picture) select(t, key, false);
    }

    // Materialize only the compressed samples for the next second. Each
    // MP4Box fragment uses the original DTS, composition offset and sync
    // sample flags. The two track fragments share a single SourceBuffer.
    async function progressive() {
        // Use the same time boundary for both tracks. Rounding each track
        // independently would accumulate drift in the network read windows.
        const earliest = Math.min(...tracks.map(t => t.index < t.samples.length
            ? t.samples[t.index].dts / t.timescale : Infinity));
        if (earliest === Infinity) return null;
        boundary = Math.max(boundary + 1, earliest + 0.001);
        const parts = [];
        let size = 0;
        for (const track of tracks) {
            const { index, samples } = track;
            if (index >= samples.length) continue;
            let last = index;
            while (last < samples.length && samples[last].dts < boundary * track.timescale) {
                const s = samples[last++];
                requireMP4(s.description_index === 0 && s.duration > 0 && s.size > 0 &&
                    s.offset >= mdat.at + mdat.prefix && s.offset + s.size <= mdat.next);
                size += s.size;
                requireMP4(last - index <= 512 && size <= 12 * MiB);
            }
            if (last > index) parts.push({ track, first: index, last });
        }
        requireMP4(parts.length);
        const selected = parts.flatMap(({ track, first, last }) => track.samples.slice(first, last));
        selected.sort((a, b) => a.offset - b.offset);
        try {
            for (const s of selected) {
                s.data = await bytes(s.offset, s.size);
                s.alreadyRead = s.size;
            }
            const output = [];
            for (const { track, first, last } of parts) {
                const segment = file.createFragment(track.id, first, last - 1);
                requireMP4(segment);
                output.push(new Uint8Array(segment.buffer));
                track.index = last;
            }
            return join(output);
        } finally {
            for (const s of selected) { s.data = undefined; s.alreadyRead = 0; }
        }
    }

    function contains(time) {
        for (let i = 0; i < video.buffered.length; ++i)
            if (video.buffered.start(i) <= time + 0.05 && video.buffered.end(i) > time) return true;
        return false;
    }

    try {
        signal.addEventListener("abort", close, { once: true });
        ctx.cleanup(close);
        check();
        requireMP4(typeof MediaSource === "function" && /^https?:/.test(ctx.url));
        listen(video, "encrypted", refuse);
        listen(video, "waitingforkey", refuse);
        startup = setTimeout(refuse, 15000);
        const mime = await metadata();
        let target = Math.max(0, Number(ctx.position) || 0);
        if (!fragmented) locate(target);
        let evicted = !fragmented && tracks.some(t => t.index > 0);
        const next = fragmented ? fragment : progressive;
        let part = await next();
        check();
        requireMP4(part);
        source = new MediaSource();
        await waitFor(source, "sourceopen", () => ctx.attach(source));
        listen(source, "sourceclose", refuse);
        listen(video, "error", refuse);
        buffer = source.addSourceBuffer(mime);
        if (Number.isSafeInteger(movie.duration) && movie.duration > 0 && movie.timescale)
            source.duration = movie.duration / movie.timescale;
        let positioned = false;
        const ready = () => {
            if (active.aborted || playing || video.readyState < 1 || !contains(target)) return;
            if (target && !positioned) {
                positioned = true;
                video.currentTime = target;
            }
            if (video.readyState < 2) return;
            playing = true;
            clearTimeout(startup);
            ctx.ready();
        };
        listen(video, "loadedmetadata", ready);
        listen(video, "loadeddata", ready);
        listen(video, "canplay", ready);
        listen(video, "timeupdate", () => wake?.());
        listen(video, "seeking", () => {
            if (!playing || contains(video.currentTime)) return;
            if (fragmented || !ranged || !tracks) { refuse(); return; }
            seekTo = video.currentTime;
            wake?.();
        });
        await waitFor(buffer, "updateend", () => buffer.appendBuffer(init));
        init = null;
        let retained = 0, history = [], finished = false;
        while (!active.aborted) {
            check();
            if (seekTo !== null) {
                target = seekTo;
                seekTo = null;
                if (buffer.buffered.length)
                    await waitFor(buffer, "updateend", () => buffer.remove(0, Infinity));
                locate(target);
                part = await next();
                retained = 0;
                history = [];
                finished = false;
                evicted = true;
            }
            const ranges = buffer.buffered;
            const last = ranges.length ? ranges.end(ranges.length - 1) : 0;
            const time = playing ? video.currentTime : target;
            if (ranges.length && time - ranges.start(0) > 20) {
                const cutoff = time - 12;
                await waitFor(buffer, "updateend", () => buffer.remove(0, cutoff));
                while (history.length && history[0].end <= cutoff) retained -= history.shift().bytes;
                evicted = true;
            }
            if (finished) {
                await new Promise(resolve => { wake = resolve; });
                wake = null;
                continue;
            }
            if (last > time + 18) { await pause(250); continue; }
            if (!part) part = await next();
            if (seekTo !== null) continue;
            if (!part) {
                requireMP4(playing || contains(target));
                if (source.readyState === "open") source.endOfStream();
                finished = true;
                releaseReader();
                if (!evicted || fragmented || !ranged) {
                    file = movie = tracks = null;
                    break;
                }
                continue;
            }
            requireMP4(retained + part.length <= 64 * MiB);
            await waitFor(buffer, "updateend", () => buffer.appendBuffer(part));
            const now = buffer.buffered;
            retained += part.length;
            history.push({ bytes: part.length, end: now.length ? now.end(now.length - 1) : 0 });
            part = null;
            ready();
            await pause(0);
        }
    } catch { refuse(); }
}

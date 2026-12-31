// SPDX-License-Identifier: GPL-3.0-only
//! Same 64-byte, little-endian numeric records as ReadyNativeProfile.h.
#[cfg(target_os = "macos")]
mod writer {
    use std::ffi::{CStr, CString};
    use std::fs::File;
    use std::io::{BufWriter, Write};
    use std::os::fd::{AsRawFd, FromRawFd};
    use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
    use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};
    use std::sync::mpsc::{self, Receiver, RecvTimeoutError, SyncSender, TryRecvError};
    use std::sync::{Arc, Mutex, OnceLock};
    use std::time::{Duration, Instant};
    /// Rows per file, then NAME.1.rnp, NAME.2.rnp and so on.
    const SEGMENT_ROWS: usize = 2_097_152;
    /// The unit tests rotate early. The process stream keeps the real limit even in a
    /// test build, because the Apple fixture profiles through `cargo test`.
    #[cfg(test)]
    const TEST_SEGMENT_ROWS: usize = 7;
    const MAX_SEGMENTS: u32 = 64;
    const KIND_TRUNCATED: u64 = 63;
    // A cold start can enqueue bursts while the writer is scheduled out or doing I/O.
    // Reserve room for 16 MiB of trace rows only after profiling has been enabled.
    const QUEUE_ROWS: usize = 262_144;
    const CLOSED: usize = 1 << (usize::BITS - 1);
    const IDLE_POLL: Duration = Duration::from_millis(50);
    const PAUSE_POLL: Duration = Duration::from_millis(100);
    const FINISH_TIMEOUT: Duration = Duration::from_secs(5);
    const MARKERS: &[&CStr] = &[
        c"early-off",
        c"early-main",
        c"early-force",
        c"early-beside",
        c"early-check",
        c"descriptors-sets",
        c"descriptors-buffer",
        c"encoders",
        c"dispatches",
        c"libraries",
        c"records",
        c"placement",
        c"surfaces",
        c"vertex-pull",
        c"storage-constant-views",
        c"submit-clock",
        c"send-large-now",
        c"inline-receive",
        c"inplace",
        c"pipeline-times",
        c"separate-blit-end",
        c"transfer-clock",
        c"pipeline-stats",
    ];
    static STREAM: OnceLock<Option<Stream>> = OnceLock::new();

    struct Stream {
        dir: File,
        markers: Box<[&'static CStr]>,
        detail: bool,
        queue: Queue,
        done: Mutex<Option<Receiver<()>>>,
    }

    struct Pending {
        kind: u32,
        start: u64,
        end: u64,
        values: [u64; 4],
    }

    #[derive(Default)]
    struct Shared {
        // Low bits count active enqueues. The high bit stops new ones.
        publishing: AtomicUsize,
        dropped: AtomicU64,
        paused: AtomicBool,
    }

    struct Queue {
        send: SyncSender<Pending>,
        shared: Arc<Shared>,
    }

    impl Queue {
        fn new(capacity: usize) -> (Self, Receiver<Pending>) {
            let (send, receive) = mpsc::sync_channel(capacity);
            let queue = Self {
                send,
                shared: Arc::default(),
            };
            (queue, receive)
        }

        fn push(&self, pending: Pending) {
            let shared = &self.shared;
            // Keep the existing atomic API for the crate's minimum Rust toolchain.
            #[allow(deprecated)]
            let admitted = shared.publishing.fetch_update(
                Ordering::AcqRel,
                Ordering::Acquire,
                |state| (state & CLOSED == 0).then(|| state + 1),
            );
            if admitted.is_err() {
                return;
            }
            if self.send.try_send(pending).is_err() {
                shared.dropped.fetch_add(1, Ordering::Relaxed);
            }
            shared.publishing.fetch_sub(1, Ordering::AcqRel);
        }

        fn close(&self) {
            self.shared.publishing.fetch_or(CLOSED, Ordering::AcqRel);
        }
    }

    struct Segments {
        name: String,
        /// None after an error or the last segment: profiling is off.
        out: Option<BufWriter<File>>,
        limit: usize,
        flushed: u64,
        rows: usize,
        index: u32,
    }
    fn create_file(dir: &File, name: &CStr) -> Option<File> {
        // SAFETY: independent private file under the validated open directory.
        let fd = unsafe {
            libc::openat(
                dir.as_raw_fd(),
                name.as_ptr(),
                libc::O_CREAT | libc::O_EXCL | libc::O_WRONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
                0o600 as libc::c_int,
            )
        };
        if fd < 0 {
            return None;
        }
        // SAFETY: successful openat transfers a fresh descriptor to File.
        Some(unsafe { File::from_raw_fd(fd) })
    }

    fn create(dir: &File, name: &str) -> Option<BufWriter<File>> {
        let name = CString::new(name).ok()?;
        Some(BufWriter::with_capacity(65536, create_file(dir, &name)?))
    }

    fn row(kind: u64, start: u64, end: u64, values: [u64; 4]) -> [u8; 64] {
        let [a, b, c, d] = values;
        let mut bytes = [0u8; 64];
        for (i, v) in [kind, start, end, a, b, c, d, 0].iter().enumerate() {
            bytes[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
        }
        bytes
    }
    impl Segments {
        fn new(dir: &File, name: String, limit: usize) -> Option<Self> {
            let out = create(dir, &format!("{name}.rnp"))?;
            Some(Segments {
                name,
                out: Some(out),
                limit,
                flushed: 0,
                rows: 0,
                index: 0,
            })
        }
        fn push(&mut self, dir: &File, kind: u32, start: u64, end: u64, values: [u64; 4]) {
            if self.out.is_some() && self.rows >= self.limit {
                self.rotate(dir, start, end);
            }
            let Some(out) = self.out.as_mut() else { return };
            if out
                .write_all(&row(kind.into(), start, end, values))
                .is_err()
            {
                self.disable();
                return;
            }
            self.rows += 1;
            if self.flushed == 0 || end.saturating_sub(self.flushed) >= 50_000_000 || kind == 22 {
                self.flush();
                self.flushed = end;
            }
        }

        fn disable(&mut self) {
            if let Some(out) = self.out.take() {
                // Avoid a second attempted write from BufWriter's Drop after an error.
                drop(out.into_parts());
            }
        }

        fn flush(&mut self) -> bool {
            if self.out.as_mut().is_some_and(|out| out.flush().is_ok()) {
                return true;
            }
            self.disable();
            false
        }

        fn finish(&mut self, dropped: u64, stamp: u64) -> bool {
            if dropped != 0 {
                if let Some(out) = self.out.as_mut() {
                    let mark = row(KIND_TRUNCATED, stamp, stamp, [u64::from(self.index), dropped, 0, 0]);
                    if out.write_all(&mark).is_err() {
                        self.disable();
                        return false;
                    }
                }
            }
            self.flush() && dropped == 0
        }

        fn rotate(&mut self, dir: &File, start: u64, end: u64) {
            if !self.flush() {
                return;
            }
            let next = self.index + 1;
            if next < MAX_SEGMENTS {
                if let Some(file) = create(dir, &format!("{}.{next}.rnp", self.name)) {
                    self.out = Some(file);
                    self.index = next;
                    self.rows = 0;
                    return;
                }
            }
            // Out of segments, or no next file: say that rows are missing, then stop.
            let mark = row(KIND_TRUNCATED, start, end, [u64::from(next), 0, 0, 0]);
            if let Some(out) = self.out.as_mut() {
                if out.write_all(&mark).is_ok() {
                    let _ = out.flush();
                }
            }
            self.disable();
        }
    }
    fn present(dir: &File, name: &CStr) -> bool {
        // SAFETY: stable directory descriptor and a NUL-terminated name.
        unsafe { libc::faccessat(dir.as_raw_fd(), name.as_ptr(), libc::F_OK, 0) == 0 }
    }

    fn write_rows(
        receive: Receiver<Pending>,
        shared: &Shared,
        dir: &File,
        mut segments: Segments,
        incomplete: &CStr,
    ) {
        let mut pause_checked = Instant::now();
        loop {
            if pause_checked.elapsed() >= PAUSE_POLL {
                shared.paused.store(present(dir, c"pause"), Ordering::Relaxed);
                pause_checked = Instant::now();
            }
            let pending = if shared.publishing.load(Ordering::Acquire) == CLOSED {
                // All producers left. It is now safe to stop once FIFO is empty.
                match receive.try_recv() {
                    Ok(pending) => pending,
                    Err(TryRecvError::Empty | TryRecvError::Disconnected) => break,
                }
            } else {
                match receive.recv_timeout(IDLE_POLL) {
                    Ok(pending) => pending,
                    Err(RecvTimeoutError::Timeout) => {
                        if segments.out.is_some() {
                            segments.flush();
                        }
                        continue;
                    }
                    Err(RecvTimeoutError::Disconnected) => return,
                }
            };
            segments.push(dir, pending.kind, pending.start, pending.end, pending.values);
        }
        if !segments.finish(shared.dropped.load(Ordering::Acquire), clock().max(1)) {
            return;
        }
        // SAFETY: the marker was created in this private directory at startup.
        if unsafe { libc::unlinkat(dir.as_raw_fd(), incomplete.as_ptr(), 0) } != 0 {
            eprintln!("READY_NATIVE_PROFILE could not clear the incomplete renderer trace marker");
        }
    }

    /// Called before request handling so a disabled profile never opens anything lazily.
    pub(crate) fn start() {
        STREAM.get_or_init(|| {
            let path = std::path::PathBuf::from(std::env::var_os("READY_NATIVE_PROFILE_DIR")?);
            if !path.is_absolute() {
                return None;
            }
            let dir = File::options()
                .read(true)
                .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
                .open(path)
                .ok()?;
            let st = dir.metadata().ok()?;
            // SAFETY: geteuid has no arguments.
            if st.uid() != unsafe { libc::geteuid() } || st.mode() & 0o077 != 0 {
                return None;
            }
            let markers = MARKERS.iter().copied().filter(|name| present(&dir, name)).collect();
            let name = format!("renderer-{}", std::process::id());
            let incomplete = CString::new(format!("{name}.rnp-incomplete")).ok()?;
            // The marker remains on overflow, output errors, and abnormal process exit, including
            // cases where the sink cannot write an in-band truncation row.
            drop(create_file(&dir, &incomplete)?);
            let segments = Segments::new(&dir, name, SEGMENT_ROWS)?;
            let writer_dir = dir.try_clone().ok()?;
            let (queue, pending) = Queue::new(QUEUE_ROWS);
            queue.shared.paused.store(present(&dir, c"pause"), Ordering::Relaxed);
            let shared = Arc::clone(&queue.shared);
            let (done, finished) = mpsc::sync_channel(1);
            let _ = clock();
            let _writer = std::thread::Builder::new()
                .name("ready-profile".into())
                .spawn(move || {
                    write_rows(pending, &shared, &writer_dir, segments, &incomplete);
                    let _ = done.try_send(());
                })
                .ok()?;
            Some(Stream {
                dir,
                markers,
                detail: std::env::var_os("READY_NATIVE_PROFILE_DETAIL").is_none_or(|v| v != "0"),
                queue,
                done: Mutex::new(Some(finished)),
            })
        });
    }

    fn stream() -> Option<&'static Stream> {
        STREAM.get().and_then(Option::as_ref)
    }

    #[allow(deprecated)]
    fn clock() -> u64 {
        static SCALE: OnceLock<(u32, u32)> = OnceLock::new();
        let &(n, d) = SCALE.get_or_init(|| {
            let mut t = libc::mach_timebase_info { numer: 0, denom: 0 };
            // SAFETY: writable timebase record.
            unsafe { libc::mach_timebase_info(&mut t) };
            (t.numer, t.denom)
        });
        if d == 0 {
            return 0;
        }
        // SAFETY: mach_absolute_time takes no pointers.
        (unsafe { libc::mach_absolute_time() } as u128 * n as u128 / d as u128) as u64
    }

    pub(crate) fn now() -> u64 {
        let Some(s) = stream() else { return 0 };
        if s.queue.shared.paused.load(Ordering::Relaxed) {
            0
        } else {
            clock()
        }
    }

    /// Startup markers are immutable for this renderer. Only the worker polls the pause marker.
    pub(crate) fn marker(name: &CStr) -> bool {
        stream().is_some_and(|s| s.markers.iter().any(|&marker| marker == name))
    }

    /// A separate file used by explicitly selected capture modes, not the numeric writer.
    pub(crate) fn private_file(name: &str) -> Option<BufWriter<File>> {
        create(&stream()?.dir, name)
    }

    /// Close ingress after the application's producers have stopped. If the sink cannot drain
    /// before the deadline, leave the incomplete marker and let the renderer exit.
    pub(crate) fn finish() {
        if let Some(s) = stream() {
            s.queue.close();
            if let Some(done) = s.done.lock().ok().and_then(|mut slot| slot.take()) {
                if done.recv_timeout(FINISH_TIMEOUT).is_err() {
                    eprintln!("READY_NATIVE_PROFILE incomplete renderer trace at shutdown");
                }
            }
        }
    }

    pub(crate) fn record(kind: u32, start: u64, end: u64, a: u64, b: u64, c: u64, d: u64) {
        if start == 0 || end < start {
            return;
        }
        let Some(s) = stream() else { return };
        if !s.detail && (40..=45).contains(&kind) {
            return;
        }
        s.queue.push(Pending {
            kind,
            start,
            end,
            values: [a, b, c, d],
        });
    }

    #[cfg(test)]
    mod tests {
        use super::*;
        use std::os::unix::fs::DirBuilderExt;
        use std::path::{Path, PathBuf};

        fn private(tag: &str) -> (PathBuf, File) {
            let path =
                std::env::temp_dir().join(format!("rnp-{tag}-{}-{}", std::process::id(), line!()));
            let _ = std::fs::remove_dir_all(&path);
            std::fs::DirBuilder::new()
                .mode(0o700)
                .create(&path)
                .unwrap();
            let dir = File::open(&path).unwrap();
            (path, dir)
        }
        fn words(path: &Path) -> Vec<[u64; 8]> {
            let bytes = std::fs::read(path).unwrap();
            assert_eq!(bytes.len() % 64, 0);
            bytes
                .chunks(64)
                .map(|r| {
                    std::array::from_fn(|i| {
                        u64::from_le_bytes(r[i * 8..i * 8 + 8].try_into().unwrap())
                    })
                })
                .collect()
        }
        fn segment(path: &Path, index: u32) -> PathBuf {
            if index == 0 {
                path.join("renderer-1.rnp")
            } else {
                path.join(format!("renderer-1.{index}.rnp"))
            }
        }

        fn pending(id: u64) -> Pending {
            Pending { kind: 30, start: 5, end: 6, values: [id, 0, 0, 0] }
        }

        #[test]
        fn overflow_keeps_accepted_fifo_rows_and_marks_trace_incomplete() {
            let (path, dir) = private("overflow");
            let marker = c"renderer-1.rnp-incomplete";
            drop(create_file(&dir, marker).unwrap());
            let segments = Segments::new(&dir, "renderer-1".into(), TEST_SEGMENT_ROWS).unwrap();
            let (queue, receive) = Queue::new(2);
            // No reader is running yet. A full push must return immediately.
            for id in [21, 17, 91] {
                queue.push(pending(id));
            }
            queue.close();
            write_rows(receive, &queue.shared, &dir, segments, marker);
            let rows = words(&segment(&path, 0));
            assert_eq!(rows.len(), 3);
            assert_eq!((rows[0][3], rows[1][3]), (21, 17));
            assert_eq!((rows[2][0], rows[2][4]), (KIND_TRUNCATED, 1));
            assert!(present(&dir, marker));
            std::fs::remove_dir_all(path).unwrap();
        }

        #[test]
        fn shutdown_drains_fifo_across_rotation_before_clearing_incomplete_marker() {
            let (path, dir) = private("shutdown");
            let marker = c"renderer-1.rnp-incomplete";
            drop(create_file(&dir, marker).unwrap());
            let segments = Segments::new(&dir, "renderer-1".into(), 2).unwrap();
            let (queue, receive) = Queue::new(8);
            std::thread::scope(|scope| {
                let shared = &queue.shared;
                let writer_dir = &dir;
                let writer = scope.spawn(move || write_rows(receive, shared, writer_dir, segments, marker));
                for id in [9, 8, 3, 5, 1] {
                    queue.push(pending(id));
                }
                queue.close();
                queue.push(pending(99));
                writer.join().unwrap();
            });
            let rows: Vec<_> = (0..3).flat_map(|i| words(&segment(&path, i))).collect();
            assert_eq!(rows.iter().map(|row| row[3]).collect::<Vec<_>>(), [9, 8, 3, 5, 1]);
            assert!(!present(&dir, marker));
            std::fs::remove_dir_all(path).unwrap();
        }

        #[test]
        fn shutdown_keeps_a_producer_admitted_before_queue_close() {
            let (path, dir) = private("active-producer");
            let marker = c"renderer-1.rnp-incomplete";
            drop(create_file(&dir, marker).unwrap());
            let segments = Segments::new(&dir, "renderer-1".into(), TEST_SEGMENT_ROWS).unwrap();
            let (queue, receive) = Queue::new(1);
            queue.shared.publishing.fetch_add(1, Ordering::AcqRel);
            queue.close();
            std::thread::scope(|scope| {
                let shared = &queue.shared;
                let writer_dir = &dir;
                let writer = scope.spawn(move || write_rows(receive, shared, writer_dir, segments, marker));
                assert!(queue.send.try_send(pending(33)).is_ok());
                queue.shared.publishing.fetch_sub(1, Ordering::AcqRel);
                writer.join().unwrap();
            });
            assert_eq!(words(&segment(&path, 0))[0][3], 33);
            assert!(!present(&dir, marker));
            std::fs::remove_dir_all(path).unwrap();
        }

        #[test]
        fn rotation_keeps_every_row_once_across_threads() {
            let (path, dir) = private("rotate");
            let out =
                Mutex::new(Segments::new(&dir, "renderer-1".into(), TEST_SEGMENT_ROWS).unwrap());
            std::thread::scope(|scope| {
                for t in 0..4u64 {
                    let (out, dir) = (&out, &dir);
                    scope.spawn(move || {
                        for i in 0..50 {
                            out.lock()
                                .unwrap()
                                .push(dir, 30, 1, 2, [t * 1000 + i, 0, 0, 0]);
                        }
                    });
                }
            });
            drop(out);
            let mut seen = Vec::new();
            for index in 0..29 {
                let rows = words(&segment(&path, index));
                assert_eq!(rows.len(), if index < 28 { 7 } else { 4 });
                seen.extend(rows.iter().map(|r| r[3]));
                let mode = std::fs::metadata(segment(&path, index)).unwrap().mode();
                assert_eq!(mode & 0o777, 0o600);
            }
            assert!(!segment(&path, 29).exists());
            seen.sort_unstable();
            let expected: Vec<u64> = (0..4)
                .flat_map(|t| (0..50).map(move |i| t * 1000 + i))
                .collect();
            assert_eq!(seen, expected);
            std::fs::remove_dir_all(path).unwrap();
        }

        #[test]
        fn hard_limit_ends_with_one_marker() {
            let (path, dir) = private("limit");
            let mut out = Segments::new(&dir, "renderer-1".into(), TEST_SEGMENT_ROWS).unwrap();
            for i in 0..64 * 7 + 20 {
                out.push(&dir, 30, 5, 6, [i, 0, 0, 0]);
            }
            drop(out);
            assert!(!segment(&path, 64).exists());
            let rows: Vec<_> = (0..64).flat_map(|i| words(&segment(&path, i))).collect();
            assert_eq!(rows.len(), 64 * 7 + 1);
            assert_eq!(rows[64 * 7][..4], [63, 5, 6, 64]);
            assert!(rows[..64 * 7]
                .iter()
                .enumerate()
                .all(|(i, r)| r[3] == i as u64));
            std::fs::remove_dir_all(path).unwrap();
        }

        #[test]
        fn blocked_segment_marks_truncation_and_disables() {
            let (path, dir) = private("blocked");
            let mut out = Segments::new(&dir, "renderer-1".into(), TEST_SEGMENT_ROWS).unwrap();
            std::fs::write(segment(&path, 1), b"keep").unwrap();
            for i in 0..20 {
                out.push(&dir, 30, 1, 2, [i, 0, 0, 0]);
            }
            drop(out);
            let rows = words(&segment(&path, 0));
            assert_eq!(rows.len(), 8);
            assert_eq!((rows[7][0], rows[7][3]), (63, 1));
            assert_eq!(std::fs::read(segment(&path, 1)).unwrap(), b"keep");
            std::fs::remove_dir_all(path).unwrap();
        }
    }
}
#[cfg(target_os = "macos")]
pub(crate) use writer::{finish, marker, now, private_file, record, start};
#[cfg(not(target_os = "macos"))]
pub(crate) fn now() -> u64 {
    0
}
#[cfg(not(target_os = "macos"))]
pub(crate) fn record(_: u32, _: u64, _: u64, _: u64, _: u64, _: u64, _: u64) {}
#[cfg(not(target_os = "macos"))]
pub(crate) fn start() {}
#[cfg(not(target_os = "macos"))]
pub(crate) fn finish() {}
#[cfg(not(target_os = "macos"))]
pub(crate) fn marker(_: &std::ffi::CStr) -> bool {
    false
}
#[cfg(not(target_os = "macos"))]
pub(crate) fn private_file(_: &str) -> Option<std::io::BufWriter<std::fs::File>> {
    None
}

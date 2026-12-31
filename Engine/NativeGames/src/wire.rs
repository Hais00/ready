// SPDX-License-Identifier: GPL-3.0-only
//! Bounded, little-endian wire format shared with ReadyNativeTransport.c.
//! No URLs, filenames, guest pointers, Vulkan handles or executable commands.
use super::*;
use crate::resources::{PreparedHeapTexture, Renderer};
use std::fs::File;
use std::io::{self, BufReader, Read, Write};
use std::mem::ManuallyDrop;
use std::os::fd::{AsRawFd, FromRawFd};

#[cfg(target_os = "macos")]
#[path = "intake.rs"]
mod intake;

const MAGIC: u32 = 0x314d4e52;
pub(crate) const BULK: usize = 64 << 20;
const HEADER: usize = 80;
const CAPABILITY_MAGIC: u64 = 0x524e4d0000000000;
const CAP_RING: u64 = 1;
const CAP_DEFERRED: u64 = 2;
const CAP_ASYNC: u64 = 4;
const CAP_SHARE: u64 = 8;
const CAP_CREATE_ASYNC: u64 = 16;
// Heaps grow, and op 26 query 3 tells how far.
const CAP_HEAP_ROOM: u64 = 32;
// Video memory twins of shared buffers: ops 67 and 68 (TWIN.md).
const CAP_TWIN: u64 = 64;
/// What a client of this process can count on. It needs no ring and no answer to
/// op 66: creations are answered on the thread that asks (maker.rs).
pub(crate) fn capabilities_here(twins: bool) -> u64 {
    let twins = if twins { CAP_TWIN } else { 0 };
    CAPABILITY_MAGIC | CAP_DEFERRED | CAP_ASYNC | CAP_SHARE | CAP_HEAP_ROOM | twins
}
const RING_SETUP: u32 = 57;
const EVENT_SETUP: u32 = 59;
const SHARE_SETUP: u32 = 60;
const PRESENT: u32 = 65;
const CREATE_ASYNC: u32 = 66;
const TWIN: u32 = 67;
const REFRESH: u32 = 68;
/// The inner request's arguments, in front of its payload.
const INNER: usize = 64;
const RING_MAGIC: u32 = 0x31524e52;
const RING_PREFIX: usize = 128;
const RING_SIZE: usize = 32 << 20;
const RING_NOTICE: usize = 16;

#[cfg(target_os = "macos")]
mod shared {
    use super::*;
    use std::ffi::CString;
    use std::os::fd::OwnedFd;
    use std::ptr::NonNull;
    use std::sync::atomic::{AtomicU64, Ordering};

    pub(super) struct Ring {
        base: NonNull<u8>,
        consumed: u64,
    }

    // SAFETY: the mapping stays valid until the sole Ring owner unmaps it. The intake
    // moves that owner between threads and takes every request through &mut Ring. The
    // other process accesses the cursors atomically and supplies only untrusted bytes.
    unsafe impl Send for Ring {}

    impl Ring {
        const LENGTH: usize = RING_PREFIX + RING_SIZE;

        pub(super) fn supported(out: &File) -> bool {
            // The authorized production renderer duplicates stdin for replies.
            // Test harnesses and other clients may instead use separate pipes.
            unsafe {
                let mut input: libc::stat = std::mem::zeroed();
                let mut output: libc::stat = std::mem::zeroed();
                libc::fstat(libc::STDIN_FILENO, &mut input) == 0
                    && libc::fstat(out.as_raw_fd(), &mut output) == 0
                    && input.st_mode & libc::S_IFMT == libc::S_IFSOCK
                    && output.st_mode & libc::S_IFMT == libc::S_IFSOCK
                    && input.st_ino == output.st_ino
                    && input.st_dev == output.st_dev
            }
        }

        fn allocate() -> io::Result<(Self, OwnedFd)> {
            let mut random = [0u8; 12];
            unsafe { libc::arc4random_buf(random.as_mut_ptr().cast(), random.len()) };
            let mut name = String::from("/rnm-");
            for byte in random {
                use std::fmt::Write as _;
                write!(&mut name, "{byte:02x}").unwrap();
            }
            let name = CString::new(name).unwrap();
            // Darwin POSIX shm objects cannot be resized after ftruncate.
            // The renderer allocates and unlinks the object before sharing it.
            unsafe {
                let fd = libc::shm_open(
                    name.as_ptr(),
                    libc::O_CREAT | libc::O_EXCL | libc::O_RDWR,
                    0o600 as libc::c_int,
                );
                if fd < 0 {
                    return Err(io::Error::last_os_error());
                }
                let fd = OwnedFd::from_raw_fd(fd);
                if libc::shm_unlink(name.as_ptr()) != 0
                    || libc::fcntl(fd.as_raw_fd(), libc::F_SETFD, libc::FD_CLOEXEC) != 0
                    || libc::ftruncate(fd.as_raw_fd(), Self::LENGTH as libc::off_t) != 0
                {
                    return Err(io::Error::last_os_error());
                }
                let base = libc::mmap(
                    std::ptr::null_mut(),
                    Self::LENGTH,
                    libc::PROT_READ | libc::PROT_WRITE,
                    libc::MAP_SHARED,
                    fd.as_raw_fd(),
                    0,
                );
                if base == libc::MAP_FAILED {
                    return Err(io::Error::last_os_error());
                }
                Ok((
                    Self {
                        base: NonNull::new(base.cast()).expect("non-null shared mapping"),
                        consumed: 0,
                    },
                    fd,
                ))
            }
        }

        pub(super) fn establish(out: &mut File) -> io::Result<Option<Self>> {
            let Ok((ring, fd)) = Self::allocate() else {
                out.write_all(&[0])?;
                return Ok(None);
            };
            let mut ready = [1u8];
            let mut data = libc::iovec {
                iov_base: ready.as_mut_ptr().cast(),
                iov_len: ready.len(),
            };
            // Align control storage for cmsghdr and limit its advertised size
            // to exactly one descriptor.
            let mut control = [0usize; 8];
            let sent = unsafe {
                let mut msg: libc::msghdr = std::mem::zeroed();
                msg.msg_iov = &mut data;
                msg.msg_iovlen = 1;
                msg.msg_control = control.as_mut_ptr().cast();
                let size = std::mem::size_of::<libc::c_int>() as u32;
                msg.msg_controllen = libc::CMSG_SPACE(size) as _;
                let header = libc::CMSG_FIRSTHDR(&msg);
                (*header).cmsg_len = libc::CMSG_LEN(size) as _;
                (*header).cmsg_level = libc::SOL_SOCKET;
                (*header).cmsg_type = libc::SCM_RIGHTS;
                libc::CMSG_DATA(header)
                    .cast::<libc::c_int>()
                    .write_unaligned(fd.as_raw_fd());
                loop {
                    let sent = libc::sendmsg(out.as_raw_fd(), &msg, 0);
                    if sent >= 0 || io::Error::last_os_error().kind() != io::ErrorKind::Interrupted
                    {
                        break sent;
                    }
                }
            };
            if sent == 1 {
                Ok(Some(ring))
            } else {
                // A failed one-byte send has no partial ancillary message.
                out.write_all(&[0])?;
                Ok(None)
            }
        }

        fn cursor(&self, offset: usize) -> &AtomicU64 {
            // The fixed offsets are aligned, in the mapping, and only accessed
            // atomically by the two peers. Every u64 bit pattern is valid.
            unsafe { AtomicU64::from_ptr(self.base.as_ptr().add(offset).cast()) }
        }

        /// Copies into private storage without giving Rust a reference to shared bytes.
        ///
        /// SAFETY: dst is disjoint from the mapping and writable for len bytes. The bytes
        /// need not be initialized. len cannot exceed the ring's capacity.
        unsafe fn copy(&self, position: u64, dst: *mut u8, len: usize) {
            if len == 0 {
                return;
            }
            let index = position as usize & (RING_SIZE - 1);
            let first = len.min(RING_SIZE - index);
            // Shared bytes are untrusted and may change during the copy. Never form
            // a Rust slice over them. Both source ranges stay within the fixed mapping.
            unsafe {
                let data = self.base.as_ptr().add(RING_PREFIX);
                libc::memcpy(dst.cast(), data.add(index).cast(), first);
                if first < len {
                    libc::memcpy(dst.add(first).cast(), data.cast(), len - first);
                }
            }
        }

        pub(super) fn inspect(&self, length: u64, posted: bool) -> Result<(Request, u64)> {
            if !(HEADER as u64..=RING_SIZE as u64).contains(&length) {
                return Err("invalid ring record length".into());
            }
            let end = self
                .consumed
                .checked_add(length)
                .ok_or("ring position overflow")?;
            let produced = self.cursor(64).load(Ordering::Acquire);
            if produced < end || produced - self.consumed > RING_SIZE as u64 {
                return Err("invalid ring producer position".into());
            }
            let mut header = [0; HEADER];
            // SAFETY: header is private storage of exactly HEADER bytes.
            unsafe { self.copy(self.consumed, header.as_mut_ptr(), HEADER) };
            let req = Request::parse(&header)?;
            // Descriptors are passed on the socket alone.
            if req.size as u64 != length - HEADER as u64
                || matches!(req.op, RING_SETUP | EVENT_SETUP)
                || (posted && !req.postable())
            {
                return Err("invalid ring request".into());
            }
            Ok((req, end))
        }

        pub(super) fn copy_payload(&mut self, end: u64, size: usize, bytes: &mut Vec<u8>) -> Result<()> {
            if size > RING_SIZE - HEADER
                || end.checked_sub(self.consumed) != Some((HEADER + size) as u64)
            {
                return Err("invalid ring payload extent".into());
            }
            bytes.clear();
            bytes.try_reserve(size)?;
            // SAFETY: spare capacity covers exactly the private destination needed for the
            // payload. copy writes every byte before set_len makes any of them readable.
            // inspect already accepted the producer cursor; release only after copying.
            unsafe {
                let dst = bytes.spare_capacity_mut().as_mut_ptr().cast();
                self.copy(self.consumed + HEADER as u64, dst, size);
                bytes.set_len(size);
            }
            self.consumed = end;
            self.cursor(0).store(end, Ordering::Release);
            Ok(())
        }

        #[cfg(test)]
        fn take(&mut self, length: u64, posted: bool, bytes: &mut Vec<u8>) -> Result<Request> {
            let (req, end) = self.inspect(length, posted)?;
            self.copy_payload(end, req.size, bytes)?;
            Ok(req)
        }
    }

    #[cfg(test)]
    mod tests {
        use super::*;

        fn publish(ring: &Ring, record: &[u8]) {
            for (i, byte) in record.iter().enumerate() {
                let offset = (ring.consumed as usize + i) & (RING_SIZE - 1);
                // SAFETY: this test is the sole producer and the reader
                // does not access the slot until the cursor is published.
                unsafe { ring.base.as_ptr().add(RING_PREFIX + offset).write(*byte) };
            }
            ring.cursor(64)
                .store(ring.consumed + record.len() as u64, Ordering::Release);
        }

        #[test]
        fn wrapping_record_is_copied_before_releasing_space() {
            for start in [RING_SIZE - 10, RING_SIZE - HEADER - 2] {
                let (mut ring, _) = Ring::allocate().unwrap();
                ring.consumed = start as u64;
                ring.cursor(0).store(ring.consumed, Ordering::Release);
                let mut record = [0; HEADER + 4];
                record[..4].copy_from_slice(&MAGIC.to_le_bytes());
                record[4..8].copy_from_slice(&4u32.to_le_bytes());
                record[8..16].copy_from_slice(&4u64.to_le_bytes());
                record[HEADER..].copy_from_slice(&[1, 2, 3, 4]);
                publish(&ring, &record);

                let mut bytes = vec![99; 8];
                assert!(ring.take((HEADER + 5) as u64, true, &mut bytes).is_err());
                assert!(ring.take(u64::MAX, true, &mut bytes).is_err());
                let (_, end) = ring.inspect(record.len() as u64, true).unwrap();
                assert!(ring.copy_payload(end, usize::MAX, &mut bytes).is_err());
                assert!(ring.copy_payload(end, 3, &mut bytes).is_err());
                assert_eq!(ring.consumed, start as u64);
                assert_eq!(ring.cursor(0).load(Ordering::Acquire), start as u64);
                assert_eq!(bytes, [99; 8]);

                let request = ring.take(record.len() as u64, true, &mut bytes).unwrap();
                assert_eq!(request.op, 4);
                assert_eq!(bytes, [1, 2, 3, 4]);
                assert_eq!(ring.cursor(0).load(Ordering::Acquire), end);
                // Simulate the producer reusing this exact slot after release.
                for i in 0..4 {
                    let offset = (start + HEADER + i) & (RING_SIZE - 1);
                    unsafe { ring.base.as_ptr().add(RING_PREFIX + offset).write(42) };
                }
                assert_eq!(bytes, [1, 2, 3, 4]);
            }
        }

        #[test]
        fn rejects_excess_producer_position_and_non_postable_op() {
            let (mut ring, _) = Ring::allocate().unwrap();
            let mut record = [0; HEADER];
            record[..4].copy_from_slice(&MAGIC.to_le_bytes());
            record[4..8].copy_from_slice(&1u32.to_le_bytes());
            publish(&ring, &record);

            let mut bytes = Vec::new();
            assert!(ring.take(HEADER as u64, true, &mut bytes).is_err());
            ring.cursor(64)
                .store(RING_SIZE as u64 + 1, Ordering::Release);
            assert!(ring.take(HEADER as u64, false, &mut bytes).is_err());
            assert_eq!(ring.consumed, 0);
        }
    }

    impl Drop for Ring {
        fn drop(&mut self) {
            unsafe { libc::munmap(self.base.as_ptr().cast(), Self::LENGTH) };
        }
    }
}
pub(crate) const COMMAND: usize = 88;
pub(crate) fn u32le(v: &[u8]) -> u32 {
    u32::from_le_bytes(v[..4].try_into().unwrap())
}
pub(crate) fn u64le(v: &[u8]) -> u64 {
    u64::from_le_bytes(v[..8].try_into().unwrap())
}

pub(crate) fn handshake(
    out: &mut impl Write,
    card: Card,
    status: u32,
    capabilities: u32,
) -> io::Result<()> {
    for word in [
        0x31474e52u32,
        1,
        status,
        card.vendor,
        card.device,
        if status == 0 { capabilities } else { 0 },
    ] {
        out.write_all(&word.to_le_bytes())?;
    }
    out.flush()
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct Request {
    pub op: u32,
    pub args: [u64; 8],
    pub size: usize,
}

impl Request {
    /// Sent without a reply. A posted failure is sticky, and asynchronous
    /// submissions and presents report theirs as events too.
    pub(crate) fn postable(&self) -> bool {
        matches!(
            self.op,
            4 | 7 | 11 | 53 | 56 | PRESENT | CREATE_ASYNC | TWIN | REFRESH
        ) || (self.op == 12 && matches!(self.args[1], 1 | 2))
    }

    fn parse(header: &[u8; HEADER]) -> Result<Self> {
        if u32le(header) != MAGIC {
            return Err("invalid wire version".into());
        }
        let op = u32le(&header[4..]);
        let size: usize = u64le(&header[8..]).try_into()?;
        let limit = Self::limit(op)?;
        if size > limit {
            return Err("oversized request".into());
        }
        let args = std::array::from_fn(|i| u64le(&header[16 + i * 8..]));
        Self::check(op, args, size)
    }

    /// A request of this process: the same limits and checks, and no header. What
    /// only sets a transport up is refused.
    pub(crate) fn here(op: u32, args: [u64; 8], size: usize) -> Result<Self> {
        if matches!(op, RING_SETUP | EVENT_SETUP | SHARE_SETUP | CREATE_ASYNC) {
            return Err("this request sets up a renderer process".into());
        }
        if size > Self::limit(op)? {
            return Err("oversized request".into());
        }
        Self::check(op, args, size)
    }

    /// What op 66 wraps: a creation that may compile, under the limits and
    /// checks it has on its own.
    pub(crate) fn inner(op: u64, payload: &[u8]) -> Result<(Self, &[u8])> {
        let op = match op {
            9 | 10 | 20 | 21 | 32 => op as u32,
            _ => return Err("this request cannot be created asynchronously".into()),
        };
        let (head, payload) = payload
            .split_at_checked(INNER)
            .ok_or("short creation request")?;
        if payload.len() > Self::limit(op)? {
            return Err("oversized request".into());
        }
        let args = std::array::from_fn(|i| u64le(&head[i * 8..]));
        Ok((Self::check(op, args, payload.len())?, payload))
    }

    fn limit(op: u32) -> Result<usize> {
        Ok(match op {
            2 => 256 << 20, // compiled Metal library
            4 | 7 | 12 => BULK,
            9 | 10 => 8192,
            19 | 26 | 28 | 30 => 64,
            20 => 8192 + crate::state::OPTIONS,
            32 => 8192 + crate::state::TARGET_OPTIONS,
            21 => 8 << 20,
            CREATE_ASYNC => INNER + (8 << 20),
            23 => crate::specialize::MAX_BYTES,
            1 | 3 | 5 | 6 | 8 | 11 | 13 | 14 | 15 | 16 | 17 | 18 | 22 | 24 | 25 | 27 | 29 | 31 => 0,
            RING_SETUP | EVENT_SETUP | PRESENT | TWIN | 58 => 0,
            REFRESH => crate::upload::MAX_BYTES,
            SHARE_SETUP => 127, // A bootstrap service name.
            54 => 0,            // Read the two render-stage buffer write masks.
            56 => crate::upload::MAX_BYTES,
            55 => 0, // Explicit mapped readback window.
            53 => 0, // Return a private automatic texture reservation.
            47 => 0, // Read the maximum threadgroup memory length.
            36 => 0, // A fence is created on the session device with no external data.
            _ => return Err("unknown request".into()),
        })
    }

    fn check(op: u32, args: [u64; 8], size: usize) -> Result<Self> {
        if (matches!(op, RING_SETUP | EVENT_SETUP) && args != [0; 8])
            || (op == 58 && (args[0] > 1 || args[1..] != [0; 7]))
        {
            return Err("unexpected transport arguments".into());
        }
        // Mode 2 is asynchronous and carries its serial.
        if op == 12 && (args[1] > 2 || (args[1] == 2) != (args[2] != 0) || args[3..] != [0; 5]) {
            return Err("invalid submission arguments".into());
        }
        if op == SHARE_SETUP && (size == 0 || args[1..] != [0; 7]) {
            return Err("invalid share setup".into());
        }
        if op == PRESENT
            && (args[0] == 0
                || !(1..=16384).contains(&args[1])
                || !(1..=16384).contains(&args[2])
                || args[3] == 0
                || args[4..] != [0; 4])
        {
            return Err("invalid presentation arguments".into());
        }
        if op == CREATE_ASYNC && (args[0] == 0 || args[2..] != [0; 6] || size < INNER) {
            return Err("invalid asynchronous creation".into());
        }
        if op == TWIN && (args[0] == 0 || args[1..] != [0; 7]) {
            return Err("invalid twin request".into());
        }
        if op == REFRESH
            && (args[0] == 0
                || args[0].checked_mul(crate::twin::RECORD as u64) != Some(size as u64)
                || args[1..] != [0; 7])
        {
            return Err("invalid twin refresh".into());
        }
        if op == 56 {
            crate::upload::validate(args, size)?;
        }
        if op == 55 {
            crate::readback::validate(args)?;
        }
        if op == 54 && (args[0] == 0 || args[1..] != [0; 7]) {
            return Err("invalid render mask query".into());
        }
        if op == 53 && (args[0] == 0 || args[1] == 0 || args[2..] != [0; 6]) {
            return Err("invalid heap texture alias arguments".into());
        }
        if op == 36 && args != [0; 8] {
            return Err("unexpected fence creation arguments".into());
        }
        if op == 32 {
            let v = usize::try_from(args[2])?;
            let f = size
                .checked_sub(crate::state::TARGET_OPTIONS)
                .and_then(|n| n.checked_sub(v))
                .ok_or("short attachment state")?;
            if args[0] == 0
                || !(1..=4096).contains(&v)
                || f > 4096
                || (args[1] == 0) != (f == 0)
                || args[6] > 1 // bit 0 disables rasterization
                || args[7] != 0
            {
                return Err("invalid render pipeline names or reserved fields".into());
            }
        }
        // The fixed texture record is present only for the size query
        // and for allocations. Reject short or extraneous records up front.
        if matches!(op, 26 | 28 | 30) {
            let wants_texture = op != 26 || args[0] == 1;
            if (op == 26 && args[0] > 3) || size != if wants_texture { 64 } else { 0 } {
                return Err("invalid resource descriptor size".into());
            }
        }
        Ok(Self { op, args, size })
    }
}

fn reply(out: &mut impl Write, status: u32, result: u64, bytes: &[u8]) -> io::Result<()> {
    let mut header = [0; 24];
    header[..4].copy_from_slice(&MAGIC.to_le_bytes());
    header[4..8].copy_from_slice(&status.to_le_bytes());
    header[8..16].copy_from_slice(&result.to_le_bytes());
    header[16..].copy_from_slice(&(bytes.len() as u64).to_le_bytes());
    out.write_all(&header)?;
    out.write_all(bytes)?;
    out.flush()
}

// AppKit can end an animated preview between the last GPU completion and
// delivery of its reply. Treat that one peer closing like EOF, but only
// after it received a successful submission. Never absorb a partial input,
// a renderer failure, an error reply or an initialization failure.
fn peer_closed(submitted: bool, error: &io::Error) -> bool {
    submitted
        && matches!(
            error.kind(),
            io::ErrorKind::BrokenPipe | io::ErrorKind::ConnectionReset
        )
}

pub(crate) fn serve(renderer: &mut Renderer, out: &mut File) -> Result<()> {
    let result = serve_requests(renderer, out);
    result.and(renderer.drain_work())
}

fn prepare_payload(bytes: &mut Vec<u8>, size: usize) -> Result<()> {
    bytes.clear();
    bytes.try_reserve(size)?;
    bytes.resize(size, 0);
    Ok(())
}

struct Header {
    request: Request,
    mode: u64,
    read_start: u64,
    received: u64,
    #[cfg(target_os = "macos")]
    ring_end: Option<u64>,
}

/// The first read retains its separate disconnect policy. Once a frame begins, a short
/// or malformed frame is an error even if the peer disconnects after a submission.
enum InputEnd {
    Eof,
    FirstRead(io::Error),
    Framing(String),
}

struct Input<'a> {
    file: &'a File,
    #[cfg(target_os = "macos")]
    cancel: Option<std::os::unix::net::UnixStream>,
}

impl Read for Input<'_> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        #[cfg(target_os = "macos")]
        if let Some(cancel) = &self.cancel {
            return intake::read(self.file.as_raw_fd(), cancel.as_raw_fd(), buf);
        }
        self.file.read(buf)
    }
}

struct Reader<'a> {
    input: BufReader<Input<'a>>,
    #[cfg(target_os = "macos")]
    ring: Option<shared::Ring>,
}

impl Reader<'_> {
    fn header(&mut self) -> std::result::Result<Header, InputEnd> {
        let mut bytes = [0; HEADER];
        let read_start = crate::profile::now();
        match self.input.read(&mut bytes[..1]) {
            Ok(0) => return Err(InputEnd::Eof),
            Ok(_) => (),
            Err(error) => return Err(InputEnd::FirstRead(error)),
        }
        let received = crate::profile::now();
        let mut read = || -> Result<Header> {
            self.input.read_exact(&mut bytes[1..4])?;
            if u32le(&bytes) == RING_MAGIC {
                #[cfg(target_os = "macos")]
                {
                    self.input.read_exact(&mut bytes[4..RING_NOTICE])?;
                    let posted = match u32le(&bytes[4..]) {
                        0 => false,
                        1 => true,
                        _ => return Err("invalid ring notice flags".into()),
                    };
                    let ring = self.ring.as_ref().ok_or("ring notice before setup")?;
                    let (request, end) = ring.inspect(u64le(&bytes[8..]), posted)?;
                    return Ok(Header {
                        request,
                        mode: if posted { 2 } else { 1 },
                        read_start,
                        received,
                        ring_end: Some(end),
                    });
                }
                #[cfg(not(target_os = "macos"))]
                return Err("unavailable ring transport".into());
            }
            self.input.read_exact(&mut bytes[4..])?;
            Ok(Header {
                request: Request::parse(&bytes)?,
                mode: 0,
                read_start,
                received,
                #[cfg(target_os = "macos")]
                ring_end: None,
            })
        };
        read().map_err(|error| InputEnd::Framing(error.to_string()))
    }

    fn payload(&mut self, head: &Header, bytes: &mut Vec<u8>) -> Result<()> {
        #[cfg(target_os = "macos")]
        if let Some(end) = head.ring_end {
            return self.ring.as_mut().expect("validated ring notice")
                .copy_payload(end, head.request.size, bytes);
        }
        // Read::read_exact needs initialized storage. Keep the socket path as-is.
        prepare_payload(bytes, head.request.size)?;
        self.input.read_exact(bytes)?;
        Ok(())
    }
}

struct Handler<'a> {
    renderer: &'a mut Renderer,
    out: &'a mut File,
    ring_supported: bool,
    submitted: bool,
    posted_error: Option<String>,
}

impl Handler<'_> {
    fn ended(&self, end: InputEnd) -> Result<()> {
        match end {
            InputEnd::Eof => (),
            InputEnd::FirstRead(error) if peer_closed(self.submitted, &error) => (),
            InputEnd::FirstRead(error) => return Err(error.into()),
            InputEnd::Framing(error) => return Err(error.into()),
        }
        self.posted_error
            .as_ref()
            .map_or(Ok(()), |error| Err(error.clone().into()))
    }

    /// False if the peer closed during a successful reply after a submission.
    fn handle(
        &mut self,
        head: &Header,
        bytes: &[u8],
        read_end: u64,
        queued: Option<(u64, u64)>,
        prepared: Option<&PreparedHeapTexture>,
    ) -> Result<bool> {
        let Header {
            request,
            mode,
            read_start,
            received,
            ..
        } = *head;
        let op = request.op;
        if op == EVENT_SETUP {
            if !self.ring_supported || self.posted_error.is_some() {
                return Err("invalid event setup".into());
            }
            self.renderer.open_events(self.out)?;
            return Ok(true);
        }
        if op == RING_SETUP {
            return Err("invalid ring setup".into());
        }
        let size = request.size;
        let twins = self.renderer.twins.allowed;
        let submission = op == 12;
        let now = crate::profile::now();
        let end = if queued.is_some() { read_end } else { now };
        if read_start != 0 && read_start <= received && received <= end {
            crate::profile::record(23, read_start, received, op as u64, size as u64, mode, 0);
            crate::profile::record(24, received, end, op as u64, size as u64, mode, 0);
        }
        // Queue depth includes this request and other ready requests when it was published.
        if let Some((enqueued, depth)) = queued {
            if enqueued != 0 && enqueued <= now {
                crate::profile::record(64, enqueued, now, op as u64, size as u64, mode, depth);
            }
        }
        // The failure is sticky. A caller may ignore a release reply, and
        // subsequent dependent work must never run after a failed upload.
        let result = if let Some(error) = &self.posted_error {
            self.renderer.refuse(&request, error);
            Err(error.clone().into())
        } else if let Some(prepared) = prepared {
            self.renderer.process_preflight(request, bytes, Some(prepared))
        } else {
            self.renderer.process(request, bytes)
        };
        if now != 0 {
            crate::profile::record(
                21,
                now,
                crate::profile::now(),
                op as u64,
                size as u64,
                mode,
                u64::from(result.is_err()),
            );
        }
        match result {
            Ok(_) if mode == 2 => self.submitted |= submission,
            Ok((value, payload)) => {
                let value = if op == 1 {
                    let shared = CAP_RING | CAP_ASYNC | CAP_SHARE | CAP_CREATE_ASYNC;
                    CAPABILITY_MAGIC
                        | CAP_DEFERRED
                        | CAP_HEAP_ROOM
                        | if self.ring_supported { shared } else { 0 }
                        | if self.ring_supported && twins {
                            CAP_TWIN
                        } else {
                            0
                        }
                } else {
                    value
                };
                match reply(self.out, 0, value, payload) {
                    Ok(()) => self.submitted |= submission,
                    Err(error) if peer_closed(self.submitted, &error) => return Ok(false),
                    Err(error) => return Err(error.into()),
                }
            }
            Err(error) => {
                if mode == 2 {
                    if self.posted_error.is_none() {
                        self.posted_error = Some(crate::diagnostic::describe(op, error.as_ref()));
                    }
                } else {
                    let message = self
                        .posted_error
                        .clone()
                        .unwrap_or_else(|| crate::diagnostic::describe(op, error.as_ref()));
                    let len = message.len().min(1023);
                    reply(self.out, 1, 0, &message.as_bytes()[..len])?;
                }
            }
        }
        Ok(true)
    }
}

fn serve_requests(renderer: &mut Renderer, out: &mut File) -> Result<()> {
    // SAFETY: standard input stays open for the process and is never closed here.
    let stdin = ManuallyDrop::new(unsafe { File::from_raw_fd(libc::STDIN_FILENO) });
    let mut reader = Reader {
        input: BufReader::new(Input {
            file: &stdin,
            #[cfg(target_os = "macos")]
            cancel: None,
        }),
        #[cfg(target_os = "macos")]
        ring: None,
    };
    #[cfg(target_os = "macos")]
    let ring_supported = shared::Ring::supported(out);
    #[cfg(not(target_os = "macos"))]
    let ring_supported = false;
    let mut handler = Handler {
        renderer,
        out,
        ring_supported,
        submitted: false,
        posted_error: None,
    };
    #[cfg(target_os = "macos")]
    let mut ring_attempted = false;
    let mut bytes = Vec::new();
    loop {
        // Committed work may still be held back for batching. A burst goes
        // together, but the last one must not wait for the next request.
        if handler.renderer.unflushed() && reader.input.buffer().is_empty() && !readable(&stdin) {
            handler.renderer.flush();
        }
        let head = match reader.header() {
            Ok(head) => head,
            Err(end) => return handler.ended(end),
        };
        #[cfg(target_os = "macos")]
        if head.request.op == RING_SETUP {
            if !ring_supported || ring_attempted {
                return Err("invalid ring setup".into());
            }
            ring_attempted = true;
            reader.ring = shared::Ring::establish(handler.out)?;
            if head.read_start != 0 {
                crate::profile::record(
                    22,
                    head.read_start,
                    crate::profile::now(),
                    u64::from(reader.ring.is_some()),
                    0,
                    0,
                    0,
                );
            }
            if !crate::profile::marker(c"inline-receive") {
                bytes = Vec::new();
                if let Some(result) = intake::run(&mut reader, &mut handler) {
                    return result;
                }
            }
            continue;
        }
        reader.payload(&head, &mut bytes)?;
        if !handler.handle(&head, &bytes, 0, None, None)? {
            return Ok(());
        }
        // Large libraries are needed only at creation. Reuse frame-sized packets.
        if bytes.capacity() > 8 << 20 {
            bytes = Vec::new();
        }
    }
}

/// Whether a read of the descriptor would return at once.
fn readable(file: &File) -> bool {
    let mut wait = libc::pollfd {
        fd: file.as_raw_fd(),
        events: libc::POLLIN,
        revents: 0,
    };
    // SAFETY: one valid entry and no timeout.
    unsafe { libc::poll(&mut wait, 1, 0) > 0 }
}

pub(crate) fn serve_device(
    instance: &rt::Instance,
    physical: &rt::PhysicalDevice,
    device: &rt::Device,
    card: Card,
    reply: i32,
    callbacks: output::Callbacks,
) -> Result<()> {
    // The C++ wrapper owns this descriptor until the device has drained.
    let mut out = ManuallyDrop::new(unsafe { File::from_raw_fd(reply) });
    let setup = output::Output::new(instance, device, callbacks)
        .and_then(|output| Renderer::new(instance, physical, device, output));
    let mut renderer = match setup {
        Ok(value) => value,
        Err(e) => {
            handshake(&mut *out, card, 1, 0)?;
            return Err(e);
        }
    };
    handshake(&mut *out, card, 0, renderer.output.caps())?;
    serve(&mut renderer, &mut out)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn asynchronous_requests_have_strict_arguments() {
        let parse = |op: u32, size: u64, args: &[u64]| {
            let mut h = [0; HEADER];
            h[..4].copy_from_slice(&MAGIC.to_le_bytes());
            h[4..8].copy_from_slice(&op.to_le_bytes());
            h[8..16].copy_from_slice(&size.to_le_bytes());
            for (word, arg) in h[16..].chunks_exact_mut(8).zip(args) {
                word.copy_from_slice(&arg.to_le_bytes());
            }
            Request::parse(&h)
        };
        assert!(parse(12, 0, &[0, 2, 1]).unwrap().postable());
        assert!(parse(PRESENT, 0, &[5, 1, 16384, 1]).unwrap().postable());
        assert!(parse(7, 4, &[5, 0, 0, 1, 1]).unwrap().postable());
        assert!(!parse(12, 0, &[0, 0]).unwrap().postable());
        assert!(!parse(EVENT_SETUP, 0, &[]).unwrap().postable());
        assert!(parse(SHARE_SETUP, 127, &[u64::MAX]).is_ok());
        for (op, size, args) in [
            (12, 0, &[0, 2, 0][..]),
            (12, 0, &[0, 1, 1]),
            (12, 0, &[0, 3]),
            (EVENT_SETUP, 0, &[1]),
            (EVENT_SETUP, 1, &[]),
            (SHARE_SETUP, 0, &[1]),
            (SHARE_SETUP, 128, &[1]),
            (SHARE_SETUP, 1, &[1, 1]),
            (PRESENT, 0, &[0, 1, 1, 1]),
            (PRESENT, 0, &[5, 0, 1, 1]),
            (PRESENT, 0, &[5, 1, 16385, 1]),
            (PRESENT, 0, &[5, 1, 1, 0]),
            (PRESENT, 0, &[5, 1, 1, 1, 1]),
            (PRESENT, 1, &[5, 1, 1, 1]),
        ] {
            assert!(parse(op, size, args).is_err(), "{op} {size} {args:?}");
        }
    }

    #[test]
    fn short_socket_payload_is_a_framing_failure() {
        use std::os::fd::OwnedFd;
        use std::os::unix::net::UnixStream;

        let (receiver, mut sender) = UnixStream::pair().unwrap();
        let receiver = File::from(OwnedFd::from(receiver));
        let mut frame = [0; HEADER + 2];
        frame[..4].copy_from_slice(&MAGIC.to_le_bytes());
        frame[4..8].copy_from_slice(&4u32.to_le_bytes());
        frame[8..16].copy_from_slice(&5u64.to_le_bytes());
        frame[HEADER..].copy_from_slice(&[1, 2]);
        sender.write_all(&frame).unwrap();
        drop(sender);

        let mut reader = Reader {
            input: BufReader::new(Input {
                file: &receiver,
                #[cfg(target_os = "macos")]
                cancel: None,
            }),
            #[cfg(target_os = "macos")]
            ring: None,
        };
        let Ok(head) = reader.header() else { panic!("missing socket header") };
        assert_eq!(head.request.size, 5);
        let mut bytes = Vec::new();
        assert!(reader.payload(&head, &mut bytes).is_err());
        assert!(matches!(reader.header(), Err(InputEnd::Eof)));
    }

    #[test]
    fn asynchronous_creation_keeps_the_limits_of_what_it_wraps() {
        let parse = |size: u64, args: &[u64]| {
            let mut h = [0; HEADER];
            h[..4].copy_from_slice(&MAGIC.to_le_bytes());
            h[4..8].copy_from_slice(&CREATE_ASYNC.to_le_bytes());
            h[8..16].copy_from_slice(&size.to_le_bytes());
            for (word, arg) in h[16..].chunks_exact_mut(8).zip(args) {
                word.copy_from_slice(&arg.to_le_bytes());
            }
            Request::parse(&h)
        };
        assert!(parse(65, &[1, 9]).unwrap().postable());
        for (size, args) in [
            (63, &[1, 9][..]),
            (65, &[0, 9]),
            (65, &[1, 9, 1]),
            (INNER as u64 + (8 << 20) + 1, &[1, 21]),
        ] {
            assert!(parse(size, args).is_err(), "{size} {args:?}");
        }
        let payload = |args: &[u64], rest: usize| {
            let mut out = vec![0; INNER + rest];
            for (word, arg) in out.chunks_exact_mut(8).zip(args) {
                word.copy_from_slice(&arg.to_le_bytes());
            }
            out
        };
        let bytes = payload(&[7], 3);
        let (inner, rest) = Request::inner(9, &bytes).unwrap();
        assert_eq!(
            (inner.op, inner.args[0], inner.size, rest.len()),
            (9, 7, 3, 3)
        );
        assert!(Request::inner(9, &payload(&[7], 8192)).is_ok());
        assert!(Request::inner(9, &payload(&[7], 8193)).is_err());
        assert!(Request::inner(9, &[0; 63]).is_err());
        // The attachment state and names of op 32 are checked as on their own.
        let size = crate::state::TARGET_OPTIONS;
        assert!(Request::inner(32, &payload(&[1, 0, 1], size + 1)).is_ok());
        assert!(Request::inner(32, &payload(&[1, 0, 1], size)).is_err());
        assert!(Request::inner(32, &payload(&[1, 0, 1, 0, 0, 0, 2], size + 1)).is_err());
        for other in [2, 11, 12, 23, 66, 1 << 32 | 9] {
            assert!(Request::inner(other, &payload(&[1], 4)).is_err(), "{other}");
        }
    }

    #[test]
    fn render_targets_require_state_and_matching_names() {
        let header = |v: u64, f: u64, bytes: usize| {
            let mut h = [0; HEADER];
            h[..4].copy_from_slice(&MAGIC.to_le_bytes());
            h[4..8].copy_from_slice(&32u32.to_le_bytes());
            h[8..16].copy_from_slice(&(bytes as u64).to_le_bytes());
            h[16..24].copy_from_slice(&1u64.to_le_bytes());
            h[24..32].copy_from_slice(&f.to_le_bytes());
            h[32..40].copy_from_slice(&v.to_le_bytes());
            Request::parse(&h)
        };
        let size = crate::state::TARGET_OPTIONS;
        assert_eq!(size, 1028);
        assert!(header(1, 0, size + 1).is_ok());
        assert!(header(1, 2, size + 2).is_ok());
        assert!(header(4096, 2, size + 8192).is_ok());
        assert!(header(1, 0, size).is_err());
        assert!(header(1, 2, size + 1).is_err());
        assert!(header(1, 0, size + 2).is_err());
        assert!(header(4097, 0, size + 4097).is_err());
        assert!(header(4096, 2, size + 8193).is_err());
    }
    #[test]
    fn memory_limit_query_carries_no_payload() {
        let mut h = [0; HEADER];
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        h[4..8].copy_from_slice(&47u32.to_le_bytes());
        assert_eq!(Request::parse(&h).unwrap().op, 47);
        h[8] = 1;
        assert!(Request::parse(&h).is_err());
    }
    #[test]
    fn fence_request_carries_no_arguments_or_payload() {
        let mut h = [0; HEADER];
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        h[4..8].copy_from_slice(&36u32.to_le_bytes());
        assert_eq!(Request::parse(&h).unwrap().op, 36);
        for i in [8, 16, HEADER - 1] {
            h[i] = 1;
            assert!(Request::parse(&h).is_err());
            h[i] = 0;
        }
    }

    #[test]
    fn render_masks_require_one_handle_and_no_data() {
        let mut h = [0; HEADER];
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        h[4..8].copy_from_slice(&54u32.to_le_bytes());
        assert!(Request::parse(&h).is_err());
        h[16] = 1;
        assert_eq!(Request::parse(&h).unwrap().op, 54);
        for i in [8, 24, HEADER - 1] {
            h[i] = 1;
            assert!(Request::parse(&h).is_err());
            h[i] = 0;
        }
    }
    #[test]
    fn rejects_bad_lengths_before_payload() {
        let mut h = [0; HEADER];
        assert!(Request::parse(&h).is_err());
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        h[4..8].copy_from_slice(&12u32.to_le_bytes());
        h[8..16].copy_from_slice(&u64::MAX.to_le_bytes());
        assert!(Request::parse(&h).is_err());
        h[8..16].copy_from_slice(&88u64.to_le_bytes());
        assert_eq!(Request::parse(&h).unwrap().size, 88);
        h[4..8].copy_from_slice(&1u32.to_le_bytes());
        assert!(Request::parse(&h).is_err());
        h[4..8].copy_from_slice(&24u32.to_le_bytes());
        assert!(Request::parse(&h).is_err());
        h[8..16].copy_from_slice(&0u64.to_le_bytes());
        assert_eq!(Request::parse(&h).unwrap().op, 24);
    }
    #[test]
    fn heap_alias_needs_two_ids_and_no_payload() {
        let mut h = [0; HEADER];
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        h[4..8].copy_from_slice(&53u32.to_le_bytes());
        assert!(Request::parse(&h).is_err());
        h[16] = 1;
        assert!(Request::parse(&h).is_err());
        h[24] = 2;
        assert!(Request::parse(&h).is_ok());
        h[32] = 3;
        assert!(Request::parse(&h).is_err());
        h[32] = 0;
        h[8] = 1;
        assert!(Request::parse(&h).is_err());
    }

    #[test]
    fn heap_queries_require_exact_descriptor_size() {
        let mut h = [0; HEADER];
        h[..4].copy_from_slice(&MAGIC.to_le_bytes());
        for (op, kind, needed) in [
            (25u32, 1u64, 0u64),
            (26, 0, 0),
            (26, 1, 64),
            (26, 2, 0),
            (27, 1, 0),
            (28, 1, 64),
        ] {
            h[4..8].copy_from_slice(&op.to_le_bytes());
            h[16..24].copy_from_slice(&kind.to_le_bytes());
            for n in [0u64, 1, 63, 64, 65, u64::MAX] {
                h[8..16].copy_from_slice(&n.to_le_bytes());
                assert_eq!(Request::parse(&h).is_ok(), n == needed);
            }
        }
    }

    #[test]
    fn closing_a_live_preview_can_cancel_its_last_reply() {
        use io::ErrorKind;
        for kind in [ErrorKind::BrokenPipe, ErrorKind::ConnectionReset] {
            let error = io::Error::from(kind);
            assert!(!peer_closed(false, &error));
            assert!(peer_closed(true, &error));
        }
        for kind in [
            ErrorKind::UnexpectedEof,
            ErrorKind::InvalidData,
            ErrorKind::TimedOut,
            ErrorKind::WriteZero,
        ] {
            assert!(!peer_closed(true, &io::Error::from(kind)));
        }
    }

    #[test]
    fn launcher_bootstrap() {
        for (vendor, device) in [(0x1002, 0x687f), (0x10de, 0x1e07)] {
            let mut out = Vec::new();
            handshake(
                &mut out,
                Card {
                    vendor,
                    device,
                    pci: [0; 4],
                },
                0,
                1,
            )
            .unwrap();
            assert_eq!(out.len(), 24);
            assert_eq!(&out[..4], b"RNG1");
            assert_eq!(u32le(&out[12..]), vendor);
            assert_eq!(u32le(&out[16..]), device);
            assert_eq!(u32le(&out[20..]), 1);
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
//! Reduce socket traffic for mapped Shared heap buffers. The service
//! compares bytes only after a synchronous GPU completion. No assumptions
//! about which indirect addresses a shader wrote and no lossy checksums.
use crate::Result;

pub(crate) const WINDOW: usize = 32 << 20;
const PAGE: usize = 4096;
const MAX_BYTES: usize = 256 << 20;
const MAX_WINDOWS: usize = 48;
const FULL: u64 = 0;
const UNCHANGED: u64 = 1;
const SPARSE: u64 = 2;

// Aggregate sizes only. The wire payload excludes headers and has no
// bearing on how many bytes the GPU itself reads over the physical bus.
#[derive(Default)]
pub(crate) struct Traffic {
    requests: u64,
    requested: u64,
    sent: u64,
    full: u64,
    skipped: u64,
    sparse: u64,
    gpu: u64,
}

impl Traffic {
    pub fn record(&mut self, gpu: bool, requested: u64, reply: (u64, &[u8])) {
        self.requests += 1;
        self.requested = self.requested.saturating_add(requested);
        self.sent = self.sent.saturating_add(reply.1.len() as u64);
        self.gpu += u64::from(gpu);
        match reply.0 {
            FULL => self.full += 1,
            UNCHANGED => self.skipped += 1,
            SPARSE => self.sparse += 1,
            _ => debug_assert!(false, "unexpected readback encoding"),
        }
    }
}

impl Drop for Traffic {
    fn drop(&mut self) {
        if self.requests != 0 {
            eprintln!("READY_NATIVE_METAL readbacks={} deviceLocal={} requested={} payload={} full={} unchanged={} sparse={}",
                self.requests, self.gpu, self.requested, self.sent, self.full, self.skipped, self.sparse);
        }
    }
}

struct Entry {
    id: u64,
    offset: u64,
    bytes: Vec<u8>,
}

#[derive(Default)]
pub(crate) struct Readbacks {
    entries: Vec<Entry>,
    packet: Vec<u8>,
}

pub(crate) fn validate(a: [u64; 8]) -> Result<()> {
    if a[0] == 0
        || !a[1].is_multiple_of(WINDOW as u64)
        || !(1..=WINDOW as u64).contains(&a[2])
        || a[1].checked_add(a[2]).is_none()
        || a[3..] != [0; 5]
    {
        return Err("invalid dirty readback window".into());
    }
    Ok(())
}

impl Readbacks {
    // Handles are strictly increasing for one connection. A normal read
    // invalidates all windows: a client copying padded rows may consume
    // only some of the data returned by that request.
    pub(crate) fn forget(&mut self, id: u64) {
        self.entries.retain(|e| e.id != id);
    }

    pub(crate) fn uploaded(&mut self, id: u64, offset: u64, bytes: &[u8]) {
        for entry in self.entries.iter_mut().filter(|e| e.id == id) {
            let start = offset.max(entry.offset);
            let end = (offset + bytes.len() as u64).min(entry.offset + entry.bytes.len() as u64);
            if start < end {
                entry.bytes[(start - entry.offset) as usize..(end - entry.offset) as usize]
                    .copy_from_slice(&bytes[(start - offset) as usize..(end - offset) as usize]);
            }
        }
    }

    // Only the guest request for a complete window can seed the baseline.
    // Once its reply is started the wire either delivers it completely or
    // closes the session, so no acknowledgement/generation packet is needed.
    pub(crate) fn read<'a>(
        &'a mut self,
        id: u64,
        offset: u64,
        current: &'a [u8],
    ) -> (u64, &'a [u8]) {
        debug_assert!(!current.is_empty() && current.len() <= WINDOW);
        let Some(entry) = self
            .entries
            .iter_mut()
            .find(|e| e.id == id && e.offset == offset)
        else {
            // Fixed memory budget. Falling back to a normal reply is valid
            // under pressure and avoids evicting every entry in a frame ring.
            let used: usize = self.entries.iter().map(|e| e.bytes.len()).sum();
            let mut bytes = Vec::new();
            if self.entries.len() < MAX_WINDOWS
                && current.len() <= MAX_BYTES - used
                && self.entries.try_reserve(1).is_ok()
                && bytes.try_reserve_exact(current.len()).is_ok()
            {
                bytes.extend_from_slice(current);
                self.entries.push(Entry { id, offset, bytes });
            }
            return (FULL, current);
        };
        let old = &mut entry.bytes;
        if old.len() != current.len() {
            self.forget(id);
            return (FULL, current);
        }
        let mask = current.len().div_ceil(PAGE).div_ceil(8);
        self.packet.clear();
        // Keep the scratch packet at most one window. For a dense change
        // use the existing mapping as the response, without a second copy.
        if self.packet.try_reserve(current.len()).is_err() {
            old.copy_from_slice(current);
            return (FULL, current);
        }
        self.packet.resize(mask, 0);
        for (page, (before, now)) in old.chunks_mut(PAGE).zip(current.chunks(PAGE)).enumerate() {
            if before == now {
                continue;
            }
            if self.packet.len() + now.len() >= current.len() {
                old.copy_from_slice(current);
                return (FULL, current);
            }
            self.packet[page / 8] |= 1 << (page % 8);
            self.packet.extend_from_slice(now);
            before.copy_from_slice(now);
        }
        if self.packet.len() == mask {
            (UNCHANGED, &[])
        } else {
            (SPARSE, &self.packet)
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exact_pages_tail_uploads_and_invalidation() {
        let mut r = Readbacks::default();
        let mut b = vec![0u8; 10 * PAGE + 3];
        assert_eq!(r.read(7, 0, &b), (FULL, b.as_slice()));
        assert_eq!(r.read(7, 0, &b), (UNCHANGED, &[][..]));
        b[PAGE] = 4;
        b[2 * PAGE + 1] = 5;
        b[10 * PAGE + 2] = 6;
        let (mode, bytes) = r.read(7, 0, &b);
        assert_eq!(mode, SPARSE);
        assert_eq!(&bytes[..2], &[0b110, 0b100]);
        assert_eq!(&bytes[2..2 + 2 * PAGE], &b[PAGE..3 * PAGE]);
        assert_eq!(&bytes[2 + 2 * PAGE..], &[0, 0, 6]);
        assert_eq!(r.read(7, 0, &b).0, UNCHANGED);
        b[4095..4097].copy_from_slice(&[11, 12]);
        r.uploaded(7, 4095, &[11, 12]);
        assert_eq!(r.read(7, 0, &b).0, UNCHANGED);
        b.fill(11);
        assert_eq!(r.read(7, 0, &b), (FULL, b.as_slice()));
        assert_eq!(r.read(7, 0, &b).0, UNCHANGED);
        r.forget(7);
        assert_eq!(r.read(7, 0, &b).0, FULL);
        assert_eq!(r.read(8, 0, &b).0, FULL);
    }

    #[test]
    fn cross_window_upload_is_clipped_and_cache_is_bounded() {
        let mut r = Readbacks::default();
        let mut b = [0; 19];
        let offset = WINDOW as u64;
        assert_eq!(r.read(1, offset, &b).0, FULL);
        r.uploaded(1, offset - 2, &[1, 2, 3, 4, 5]);
        b[..3].copy_from_slice(&[3, 4, 5]);
        assert_eq!(r.read(1, offset, &b).0, UNCHANGED);
        for i in 2..=MAX_WINDOWS as u64 {
            r.read(i, 0, &b);
        }
        assert_eq!(r.read(200, 0, &b).0, FULL);
        assert_eq!(r.read(200, 0, &b).0, FULL);
        assert_eq!(r.entries.len(), MAX_WINDOWS);
        r.forget(1);
        assert_eq!(r.read(200, 0, &b).0, FULL);
        assert_eq!(r.read(200, 0, &b).0, UNCHANGED);
    }

    #[test]
    fn refuses_ambiguous_window_or_payload_length() {
        let mut a = [1, WINDOW as u64, 13, 0, 0, 0, 0, 0];
        assert!(validate(a).is_ok());
        for (index, bad) in [
            (0, 0),
            (1, 1),
            (2, 0),
            (2, WINDOW as u64 + 1),
            (4, 1),
            (7, 1),
        ] {
            let saved = a[index];
            a[index] = bad;
            assert!(validate(a).is_err());
            a[index] = saved;
        }
    }
}

// SPDX-License-Identifier: GPL-3.0-only
//! The command records of a few frames, to study their order and dependencies offline.
//!
//! Opt-in: a file `records` in the profile directory at renderer start. The frames kept are
//! [`KEPT`] in a row every [`EVERY`]. They go to `records-PID.bin` as they came, each submission
//! after a header of eight little-endian words: the magic number, the frame, the number of
//! records, the bytes with the inline data, whether it is part of the asynchronous stream, and
//! three zeros. The records hold what the title gave its command buffers: keep the file private.
use std::io::{BufWriter, Write};

const MAGIC: u64 = 0x3143_4552_594d_4452;
const KEPT: u64 = 3;
const EVERY: u64 = 150;
const FILE: usize = 512 << 20;

pub(super) struct Collector {
    out: BufWriter<std::fs::File>,
    frame: u64,
    left: usize,
}

impl Collector {
    pub(super) fn from_marker() -> Option<std::cell::RefCell<Self>> {
        if !crate::profile::marker(c"records") {
            return None;
        }
        // The check before serving makes a renderer of its own in the same process.
        static MADE: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        let pid = std::process::id();
        let name = match MADE.fetch_add(1, std::sync::atomic::Ordering::Relaxed) {
            0 => format!("records-{pid}.bin"),
            n => format!("records-{pid}-{n}.bin"),
        };
        let out = crate::profile::private_file(&name)?;
        Some(std::cell::RefCell::new(Self {
            out,
            frame: 0,
            left: FILE,
        }))
    }

    pub(super) fn submission(&mut self, work: crate::commands::Commands<'_>, mode: u64) {
        let bytes = work.size() + 64;
        if self.frame % EVERY >= KEPT || bytes > self.left {
            return;
        }
        self.left -= bytes;
        let (count, size) = (work.count(), work.size() as u64);
        for word in [MAGIC, self.frame, count, size, mode, 0, 0, 0] {
            let _ = self.out.write_all(&word.to_le_bytes());
        }
        let _ = self.out.write_all(work.records.as_flattened());
        let _ = self.out.write_all(work.bytes);
    }

    pub(super) fn frame(&mut self) {
        self.frame += 1;
        if self.frame % EVERY == KEPT {
            let _ = self.out.flush();
        }
    }
}

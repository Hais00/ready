// SPDX-License-Identifier: GPL-3.0-only
//! A snapshot may touch disjoint parts of one buffer. Check the entire
//! transfer before publishing even its first byte, then issue one blit pass.
use crate::{wire::u64le, Result};
use std::ops::Range;

pub(crate) const MAX_BYTES: usize = 16 << 20;
const HEADER: usize = 16;
const MAX_SPANS: u64 = 32;

#[derive(Debug)]
pub(crate) struct Span {
    pub offset: u64,
    pub source: Range<usize>,
}

pub(crate) fn validate(a: [u64; 8], len: usize) -> Result<()> {
    if a[0] == 0
        || !(2..=MAX_SPANS).contains(&a[1])
        || a[2..] != [0; 6]
        || !(a[1] as usize * (HEADER + 4)..=MAX_BYTES).contains(&len)
        || !len.is_multiple_of(4)
    {
        return Err("invalid Metal upload header".into());
    }
    Ok(())
}

pub(crate) fn parse(a: [u64; 8], packet: &[u8], capacity: u64) -> Result<Vec<Span>> {
    validate(a, packet.len())?;
    let count = a[1] as usize;
    let mut cursor = count * HEADER;
    let mut spans = Vec::with_capacity(count);
    let mut limit = 0;
    for header in packet[..cursor].chunks_exact(HEADER) {
        let offset = u64le(header);
        let length = u64le(&header[8..]);
        if length == 0 || offset < limit || offset > capacity || length > capacity - offset {
            return Err("unordered or out-of-range Metal upload".into());
        }
        let size = usize::try_from(length)?;
        if size > packet.len() - cursor {
            return Err("short Metal upload".into());
        }
        let end = cursor + size;
        let next = end.next_multiple_of(4);
        if packet[end..next].iter().any(|&b| b != 0) {
            return Err("invalid Metal upload padding".into());
        }
        spans.push(Span {
            offset,
            source: cursor..end,
        });
        cursor = next;
        limit = offset + length;
    }
    if cursor != packet.len() {
        return Err("trailing Metal upload bytes".into());
    }
    Ok(spans)
}

#[cfg(test)]
mod tests {
    use super::*;
    const ARGS: [u64; 8] = [9, 2, 0, 0, 0, 0, 0, 0];

    fn packet() -> Vec<u8> {
        let mut bytes = vec![];
        for value in [4u64, 3, 10, 5] {
            bytes.extend(value.to_le_bytes());
        }
        bytes.extend([1, 2, 3, 0, 4, 5, 6, 7, 8, 0, 0, 0]);
        bytes
    }

    #[test]
    fn exact_spans_and_padding() {
        let p = packet();
        let s = parse(ARGS, &p, 15).unwrap();
        assert_eq!(s[0].offset, 4);
        assert_eq!(s[1].offset, 10);
        assert_eq!(&p[s[0].source.clone()], &[1, 2, 3]);
        assert_eq!(&p[s[1].source.clone()], &[4, 5, 6, 7, 8]);
        assert!(parse(ARGS, &p, 14).is_err());
        for len in 0..p.len() {
            assert!(parse(ARGS, &p[..len], 15).is_err());
        }
        for i in [35, 41, 42, 43] {
            let mut bad = packet();
            bad[i] = 1;
            assert!(parse(ARGS, &bad, 15).is_err());
        }
        let mut trailing = packet();
        trailing.extend([0; 4]);
        assert!(parse(ARGS, &trailing, 15).is_err());
    }

    #[test]
    fn reject_overlap_overflow_and_unbounded_counts() {
        for (word, value) in [
            (0, u64::MAX),
            (1, 0),
            (1, u64::MAX),
            (2, 6),
            (2, 1),
            (3, 0),
            (3, u64::MAX),
        ] {
            let mut bytes = packet();
            bytes[word * 8..word * 8 + 8].copy_from_slice(&value.to_le_bytes());
            assert!(parse(ARGS, &bytes, u64::MAX).is_err());
        }
        for (word, value) in [
            (0, 0),
            (1, 0),
            (1, 1),
            (1, 33),
            (1, u64::MAX),
            (4, 1),
            (7, 1),
        ] {
            let mut a = ARGS;
            a[word] = value;
            assert!(parse(a, &packet(), 15).is_err());
        }
        assert!(validate(ARGS, MAX_BYTES + 4).is_err());
        assert!(validate(ARGS, MAX_BYTES).is_ok());
    }
}

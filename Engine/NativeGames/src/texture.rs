// SPDX-License-Identifier: GPL-3.0-only
// Metal uses texels for the origin and extent, but pitches of compressed
// mip levels count rows of blocks, even when the last mip is one texel.
use super::*;

pub const LIMIT: u64 = 512 << 20;
#[derive(Clone, Copy, Debug)]
pub struct Shape {
    pub w: u32,
    pub h: u32,
    pub format: u32,
    pub slices: u32,
    pub depth: u32,
    volume: bool,
    pub levels: u32,
    block: u32,
    bytes: u32,
}

fn block(format: u32) -> Result<(u32, u32)> {
    match format {
        1 | 10..=14 | 253 => Ok((1, 1)),
        20 | 22..=25 | 30..=34 | 250 => Ok((1, 2)),
        53..=55 | 60 | 62..=65 | 70..=74 | 80 | 81 | 90..=94 | 252 => Ok((1, 4)),
        103..=105 | 110 | 112..=115 | 260 | 261 => Ok((1, 8)),
        123..=125 => Ok((1, 16)),
        130 | 131 | 140 | 141 => Ok((4, 8)),
        132..=135 | 142 | 143 | 150..=153 => Ok((4, 16)),
        _ => Err("unsupported pixel format".into()),
    }
}

impl Shape {
    pub fn new(
        w: u32,
        h: u32,
        format: u32,
        kind: u32,
        levels: u32,
        layers: u32,
        bc: bool,
    ) -> Result<Self> {
        let volume = kind == 7;
        let depth = if volume { layers } else { 1 };
        if w == 0
            || h == 0
            || w > if kind == 9 {
                1 << 27
            } else if volume {
                2048
            } else {
                16384
            }
            || h > if volume { 2048 } else { 16384 }
            || levels == 0
            || levels > 1 + w.max(h).max(depth).ilog2()
            || layers == 0
            || layers > 2048
        {
            return Err("invalid texture dimensions".into());
        }
        let slices = match kind {
            0 | 9 if layers == 1 && h == 1 && levels == 1 => 1,
            1 if h == 1 && levels == 1 => layers,
            2 if layers == 1 => 1,
            7 => 1,
            3 => layers,
            5 if w == h && layers == 1 => 6,
            6 if w == h && layers <= 2048 / 6 => layers * 6,
            _ => return Err("invalid texture array".into()),
        };
        let (block, bytes) = block(format)?;
        if block != 1 && (!bc || !matches!(kind, 2 | 3 | 5 | 6 | 7)) {
            return Err("block compression unavailable".into());
        }
        let shape = Self {
            w,
            h,
            format,
            slices,
            depth,
            volume,
            levels,
            block,
            bytes,
        };
        if shape.size() > LIMIT {
            return Err("texture allocation limit".into());
        }
        Ok(shape)
    }
    // The packet carries one image plane. For a volume the plane is
    // a z coordinate, while an array uses a constant slice at every mip.
    pub fn place(&self, slice: u32, level: u32, x: u32, y: u32) -> rt::TexturePlace {
        let (slice, z) = if self.volume { (0, slice) } else { (slice, 0) };
        rt::TexturePlace {
            slice,
            level,
            origin: [x, y, z],
        }
    }

    fn level(&self, n: u32) -> [u32; 2] {
        [(self.w >> n).max(1), (self.h >> n).max(1)]
    }
    fn layout(&self, w: u32, h: u32) -> [u64; 2] {
        [
            u64::from(w.div_ceil(self.block)) * u64::from(self.bytes),
            u64::from(h.div_ceil(self.block)),
        ]
    }
    pub fn size(&self) -> u64 {
        (0..self.levels)
            .map(|level| {
                let [w, h] = self.level(level);
                let [pitch, rows] = self.layout(w, h);
                pitch * rows * u64::from(self.slices) * u64::from((self.depth >> level).max(1))
            })
            .sum()
    }
    pub fn region(&self, from: rt::TexturePlace, size: [u32; 3]) -> Result<[u64; 2]> {
        let [x, y, z] = from.origin;
        let [w, h, d] = size;
        if from.level >= self.levels
            || from.slice >= self.slices
            || d != 1
            || z >= (self.depth >> from.level).max(1)
            || matches!(self.format, 260 | 261)
            || w == 0
            || h == 0
        {
            return Err("invalid texture subresource".into());
        }
        let [mw, mh] = self.level(from.level);
        if x > mw
            || y > mh
            || w > mw - x
            || h > mh - y
            || !x.is_multiple_of(self.block)
            || !y.is_multiple_of(self.block)
            || (!w.is_multiple_of(self.block) && x + w != mw)
            || (!h.is_multiple_of(self.block) && y + h != mh)
        {
            return Err("invalid image region".into());
        }
        Ok(self.layout(w, h))
    }
    pub fn can_generate(&self) -> bool {
        self.block == 1
            && matches!(
                self.format,
                10 | 12 | 20 | 22 | 25 | 30 | 32 | 60 | 62 | 65 | 70
                    ..=72 | 80 | 81 | 90 | 92 | 94 | 110 | 112 | 115
            )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn layout_and_limits() {
        let color = Shape::new(3840, 2160, 80, 2, 1, 1, false).unwrap();
        assert_eq!(color.size(), 33_177_600);
        assert!(Shape::new(u32::MAX, 0, 80, 2, 1, 1, true).is_err());
        assert!(Shape::new(16384, 16384, 80, 2, 1, 1, true).is_err());
        assert!(Shape::new(16384, 16384, 10, 2, 1, 1, true).is_ok());
        assert!(Shape::new(0, 512, 80, 2, 1, 1, true).is_err());
        assert!(Shape::new(8, 8, 115, 2, 4, 1, false).is_ok());
        assert!(Shape::new(8, 8, 115, 2, 5, 1, false).is_err());
        let cube = Shape::new(8, 8, 115, 6, 4, 2, false).unwrap();
        assert_eq!(cube.size(), (64 + 16 + 4 + 1) * 8 * 12);
        assert!(cube
            .region(
                rt::TexturePlace {
                    slice: 12,
                    ..Default::default()
                },
                [1, 1, 1]
            )
            .is_err());
        assert!(Shape::new(8, 9, 115, 5, 1, 1, true).is_err());
        assert!(Shape::new(16, 16, 115, 6, 1, 342, true).is_err());
    }
    #[test]
    fn volumes_and_linear_textures() {
        let t = Shape::new(8, 4, 115, 7, 4, 4, false).unwrap();
        assert_eq!(t.size(), (128 + 16 + 2 + 1) * 8);
        assert!(t.region(t.place(1, 1, 0, 0), [4, 2, 1]).is_ok());
        assert!(t.region(t.place(2, 1, 0, 0), [4, 2, 1]).is_err());
        assert!(Shape::new(8, 2, 53, 9, 1, 1, false).is_err());
        assert!(Shape::new(8, 1, 53, 9, 1, 1, false).is_ok());
        assert!(Shape::new(8, 1, 53, 0, 1, 1, false).is_ok());
        assert!(Shape::new(1, 1, 115, 7, 3, 4, false).is_ok());
        assert!(Shape::new(1, 1, 115, 7, 4, 4, false).is_err());
        assert!(Shape::new(8, 2, 130, 7, 1, 2, false).is_err());
        let volume = Shape::new(192, 192, 140, 7, 1, 96, true).unwrap();
        assert_eq!(volume.size(), 48 * 48 * 8 * 96);
        assert!(volume
            .region(volume.place(95, 0, 0, 0), [192, 192, 1])
            .is_ok());
        assert!(volume
            .region(volume.place(96, 0, 0, 0), [192, 192, 1])
            .is_err());
        let stencil = Shape::new(8, 8, 260, 2, 1, 1, false).unwrap();
        assert_eq!(stencil.size(), 512);
        assert!(!stencil.can_generate());
        assert!(stencil
            .region(stencil.place(0, 0, 0, 0), [8, 8, 1])
            .is_err());
    }
    #[test]
    fn compressed_edge_mips() {
        let bc = Shape::new(10, 8, 130, 3, 4, 2, true).unwrap();
        assert_eq!(bc.size(), (6 + 2 + 1 + 1) * 8 * 2);
        let edge = rt::TexturePlace {
            level: 0,
            slice: 1,
            origin: [8, 4, 0],
        };
        assert_eq!(bc.region(edge, [2, 4, 1]).unwrap(), [8, 1]);
        assert!(bc.region(edge, [1, 4, 1]).is_err());
        assert!(bc
            .region(
                rt::TexturePlace {
                    origin: [3, 0, 0],
                    ..edge
                },
                [4, 4, 1]
            )
            .is_err());
        assert_eq!(
            bc.region(
                rt::TexturePlace {
                    level: 3,
                    ..Default::default()
                },
                [1, 1, 1]
            )
            .unwrap(),
            [8, 1]
        );
        assert!(!bc.can_generate());
        assert!(Shape::new(8, 8, 131, 2, 1, 1, false).is_err());
        assert!(Shape::new(8, 8, 129, 2, 1, 1, true).is_err());
    }
}

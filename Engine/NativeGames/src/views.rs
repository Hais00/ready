// SPDX-License-Identifier: GPL-3.0-only
//! Native texture views over a texture or a buffer. The runtime keeps the
//! device storage, while Ready keeps heap reservations, slots and charges.
use super::{checked32, rt, Buffer, HashMap, Renderer, Result, Shape, Texture};
use std::ops::Range;

enum Parent {
    Buffer(Buffer),
    Texture(Texture),
}

#[derive(Default)]
pub(super) struct Views {
    parents: HashMap<u64, u64>,
    children: HashMap<u64, usize>,
    // No lookup in the command stream or resource API reaches a retired ID.
    retired: HashMap<u64, Parent>,
}

impl Views {
    pub(super) fn root(&self, mut id: u64) -> u64 {
        // IDs strictly decrease along this chain, even for retired parents.
        while let Some(&parent) = self.parents.get(&id) {
            id = parent;
        }
        id
    }

    /// Whether a released buffer lives on under its views in shared memory.
    pub(super) fn lends_memory(&self) -> bool {
        (self.retired.values()).any(|p| matches!(p, Parent::Buffer(buffer) if buffer.shared))
    }

    pub(super) fn link(&mut self, child: u64, parent: u64) {
        debug_assert!(child > parent);
        self.parents.insert(child, parent);
        *self.children.entry(parent).or_default() += 1;
    }

    fn detach(&mut self, child: u64) -> Option<u64> {
        let parent = self.parents.remove(&child)?;
        let count = self.children.get_mut(&parent).unwrap();
        *count -= 1;
        if *count > 0 {
            return None;
        }
        self.children.remove(&parent);
        Some(parent)
    }
}

fn interval(first: u64, count: u64) -> Result<Range<u32>> {
    let first = checked32(first)?;
    if count == 0 {
        return Err("empty texture view range".into());
    }
    let end = first
        .checked_add(checked32(count)?)
        .ok_or("texture view range overflow")?;
    Ok(first..end)
}

fn channels(packed: u64) -> Result<Option<rt::TextureSwizzleChannels>> {
    if packed == u64::MAX {
        return Ok(None);
    }
    let [r, g, b, a] = checked32(packed)?.to_le_bytes();
    let component = |value: u8| rt::TextureSwizzle::try_from(u32::from(value));
    Ok(Some(rt::TextureSwizzleChannels::new(
        component(r)?,
        component(g)?,
        component(b)?,
        component(a)?,
    )))
}

pub(super) fn view_shape(d: &rt::TextureDescriptor, bc: bool) -> Result<Shape> {
    let layers = if d.texture_type == rt::TextureType::Type3D {
        d.depth
    } else {
        d.array_length
    };
    Shape::new(
        d.width,
        d.height,
        d.pixel_format.into(),
        d.texture_type.into(),
        d.mipmap_level_count,
        layers,
        bc,
    )
}

/// Op 29.
pub(super) struct TextureView {
    format: rt::PixelFormat,
    kind: rt::TextureType,
    levels: Range<u32>,
    slices: Range<u32>,
    swizzle: Option<rt::TextureSwizzleChannels>,
}

impl TextureView {
    pub(super) fn parse(a: [u64; 8]) -> Result<Self> {
        Ok(Self {
            format: rt::PixelFormat::try_from(checked32(a[1])?)?,
            kind: rt::TextureType::try_from(checked32(a[2])?)?,
            levels: interval(a[3], a[4])?,
            slices: interval(a[5], a[6])?,
            swizzle: channels(a[7])?,
        })
    }

    pub(super) fn make(
        self,
        parent: &rt::Texture,
        index: Option<u32>,
    ) -> std::result::Result<rt::Texture, rt::Error> {
        let (format, kind, levels, slices) = (self.format, self.kind, self.levels, self.slices);
        match self.swizzle {
            Some(swizzle) => parent
                .new_texture_view_with_swizzle(format, kind, levels, slices, swizzle, index),
            None => parent.new_texture_view(format, kind, levels, slices, index),
        }
    }
}

/// Op 30.
pub(super) struct BufferView {
    descriptor: rt::TextureDescriptor,
    offset: u64,
    pitch: u64,
    in_place: bool,
    /// The runtime keeps an image of its own beside the buffer.
    pub(super) copies: bool,
}

impl BufferView {
    pub(super) fn plan(
        buffer: &rt::Buffer,
        descriptor: rt::TextureDescriptor,
        offset: u64,
        pitch: u64,
    ) -> Result<Self> {
        // Texel buffers are always in place. A linear image can
        // require the runtime's synchronized GPU-side backing.
        let texels = descriptor.texture_type == rt::TextureType::TextureBuffer;
        let copies = !texels
            && buffer
                .texture_copy_cause(&descriptor, offset, pitch)?
                .is_some();
        Ok(Self {
            descriptor,
            offset,
            pitch,
            in_place: !texels && !copies,
            copies,
        })
    }

    pub(super) fn make(
        self,
        buffer: &rt::Buffer,
        index: Option<u32>,
    ) -> std::result::Result<rt::Texture, rt::Error> {
        if self.in_place {
            // Do not silently allocate an uncharged fallback.
            buffer.new_texture_in_place(&self.descriptor, index, self.offset, self.pitch)
        } else {
            buffer.new_texture(&self.descriptor, index, self.offset, self.pitch)
        }
    }
}

impl Renderer {
    /// The last child drops first. A deep chain of derived views is released
    /// iteratively; no lookup sees a parent that waits for its children.
    pub(super) fn release(&mut self, mut id: u64) -> Result<()> {
        self.maker.forget(id);
        if self.views.retired.contains_key(&id) {
            return Err("retired Metal object".into());
        }
        if self.views.children.contains_key(&id) {
            let resource = if let Some(texture) = self.textures.remove(&id) {
                Parent::Texture(texture)
            } else {
                Parent::Buffer(self.buffers.remove(&id).ok_or("unknown view parent")?)
            };
            self.views.retired.insert(id, resource);
            return Ok(());
        }
        loop {
            self.release_leaf(id)?;
            let Some(parent) = self.views.detach(id) else {
                break;
            };
            match self.views.retired.remove(&parent) {
                Some(Parent::Buffer(buffer)) => {
                    self.buffers.insert(parent, buffer);
                }
                Some(Parent::Texture(texture)) => {
                    self.textures.insert(parent, texture);
                }
                None => break,
            }
            id = parent;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn view_ranges_and_swizzles() {
        assert_eq!(interval(2, 3).unwrap(), 2..5);
        assert!(interval(0, 0).is_err());
        assert!(interval(u32::MAX.into(), 1).is_err());
        assert!(interval(0, u64::MAX).is_err());
        assert_eq!(channels(u64::MAX).unwrap(), None);
        assert_eq!(
            channels(0x05040302).unwrap(),
            Some(rt::TextureSwizzleChannels::DEFAULT)
        );
        let bgra = channels(0x05020304).unwrap().unwrap();
        assert_eq!(bgra.red, rt::TextureSwizzle::Blue);
        assert_eq!(bgra.blue, rt::TextureSwizzle::Red);
        assert!(channels(0x06000000).is_err());
        assert!(channels(1u64 << 32).is_err());
    }
    #[test]
    fn view_shape_distinguishes_mip_depth_cube_faces_and_aspects() {
        let mut d = rt::TextureDescriptor::new(
            rt::TextureType::Type3D,
            rt::PixelFormat::try_from(70u32).unwrap(),
            4,
            4,
        );
        d.depth = 2;
        let volume = view_shape(&d, false).unwrap();
        assert_eq!((volume.slices, volume.depth, volume.size()), (1, 2, 128));
        d.depth = 1;
        d.texture_type = rt::TextureType::CubeArray;
        d.array_length = 2;
        let cubes = view_shape(&d, false).unwrap();
        assert_eq!((cubes.slices, cubes.depth), (12, 1));
        d.texture_type = rt::TextureType::Type2D;
        d.array_length = 1;
        for format in [250u32, 252, 253, 260, 261] {
            d.pixel_format = rt::PixelFormat::try_from(format).unwrap();
            let aspect = view_shape(&d, false).unwrap();
            assert_eq!(aspect.format, format);
            assert_eq!(aspect.slices, 1);
        }
    }

    #[test]
    fn view_parents_wait_for_all_children() {
        let mut views = Views::default();
        views.link(2, 1);
        views.link(3, 1);
        views.link(4, 3);
        assert_eq!(views.root(4), 1);
        assert_eq!(views.root(1), 1);
        assert_eq!(views.root(99), 99);
        assert_eq!(views.detach(2), None);
        assert_eq!(views.root(4), 1);
        assert_eq!(views.detach(4), Some(3));
        assert_eq!(views.detach(3), Some(1));
        assert!(views.children.is_empty() && views.parents.is_empty());
    }
}

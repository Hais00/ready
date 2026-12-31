// SPDX-License-Identifier: GPL-3.0-only
//! Native render state beyond the original single-color command.
use super::*;
use crate::commands::{float, load, store};
use crate::resources::{checked32 as u, Renderer};

fn face(fields: &[u64]) -> Result<rt::StencilDescriptor> {
    let ops = u(fields[1])?;
    if ops >> 24 != 0 {
        return Err("invalid stencil operations".into());
    }
    let mut face = rt::StencilDescriptor::default();
    face.stencil_compare_function = rt::CompareFunction::try_from(u(fields[0])?)?;
    face.stencil_failure_operation = rt::StencilOperation::try_from(ops & 255)?;
    face.depth_failure_operation = rt::StencilOperation::try_from((ops >> 8) & 255)?;
    face.depth_stencil_pass_operation = rt::StencilOperation::try_from(ops >> 16)?;
    face.read_mask = u(fields[2])?;
    face.write_mask = u(fields[3])?;
    Ok(face)
}

pub fn depth_stencil(flags: u32, a: [u64; 10]) -> Result<rt::DepthStencilDescriptor> {
    if flags != 0 || a[1] > 1 {
        return Err("invalid depth stencil flags".into());
    }
    let mut d = rt::DepthStencilDescriptor::default();
    d.depth_compare_function = rt::CompareFunction::try_from(u(a[0])?)?;
    d.depth_write_enabled = a[1] != 0;
    d.front_face_stencil = face(&a[2..6])?;
    d.back_face_stencil = face(&a[6..10])?;
    Ok(d)
}

// One record for each occupied color location (0..7), depth (8) and stencil
// (9). A packet must end with BeginAttachments before any other command.
#[derive(Default)]
pub struct Targets {
    // The simple encoder path checks this once per command.
    mask: u16,
    records: [[u64; 10]; 10],
}

impl Targets {
    pub fn pending(&self) -> bool {
        self.mask != 0
    }

    pub fn add(&mut self, slot: u32, a: [u64; 10]) -> Result<()> {
        let i = slot as usize;
        if i >= self.records.len()
            || self.mask & (1 << i) != 0
            || a[0] == 0
            || a[9] != 0
            || (i >= 8 && a[6..9] != [0; 3])
        {
            return Err("invalid or duplicate render attachment".into());
        }
        // Vulkan requires both aspects to address one image view.
        if i >= 8 && self.mask & (1 << (i ^ 1)) != 0 && self.records[i ^ 1][..3] != a[..3] {
            return Err("depth and stencil require one subresource".into());
        }
        load(a[3])?;
        store(a[4])?;
        self.records[i] = a;
        self.mask |= 1 << i;
        Ok(())
    }

    pub fn begin(
        &mut self,
        renderer: &Renderer,
        flags: u32,
        a: [u64; 10],
    ) -> Result<rt::RenderPassDescriptor> {
        if flags != 0
            || a[4..] != [0; 6]
            || a[3] > 1
            || (a[2] == 0 && a[3] != 0)
            || (!self.pending() && (a[0] == 0 || a[1] == 0 || a[0] > 16384 || a[1] > 16384))
        {
            return Err("invalid render pass header".into());
        }
        let mut pass = rt::RenderPassDescriptor::default();
        if a[2] != 0 {
            let buffer = renderer.buffer(a[2])?;
            if buffer.length() < 8 {
                return Err("short visibility result buffer".into());
            }
            pass.visibility_result_buffer = Some(buffer.clone());
            pass.visibility_result_type = match a[3] {
                0 => rt::VisibilityResultType::Reset,
                _ => rt::VisibilityResultType::Accumulate,
            };
        }
        if !self.pending() {
            // With no image to imply a count, Metal requires an explicit
            // raster sample count. This bridge only accepts single sampling.
            pass.default_raster_sample_count = 1;
        }
        pass.render_target_width = u(a[0])?;
        pass.render_target_height = u(a[1])?;
        let mask = std::mem::take(&mut self.mask);
        for (i, r) in self.records.iter().enumerate() {
            if mask & (1 << i) == 0 {
                continue;
            }
            let texture = Some(renderer.texture(r[0])?.clone());
            let (slice, level) = (u(r[1])?, u(r[2])?);
            let (load_action, store_action) = (load(r[3])?, store(r[4])?);
            match i {
                8 => {
                    let z = &mut pass.depth_attachment;
                    z.texture = texture;
                    z.slice = slice;
                    z.level = level;
                    z.load_action = load_action;
                    z.store_action = store_action;
                    z.clear_depth = float(r[5])?;
                }
                9 => {
                    let s = &mut pass.stencil_attachment;
                    s.texture = texture;
                    s.slice = slice;
                    s.level = level;
                    s.load_action = load_action;
                    s.store_action = store_action;
                    s.clear_stencil = u(r[5])?;
                }
                _ => {
                    let color = &mut pass.color_attachments[i];
                    color.texture = texture;
                    color.slice = slice;
                    color.level = level;
                    color.load_action = load_action;
                    color.store_action = store_action;
                    color.clear_color =
                        rt::ClearColor::new(float(r[5])?, float(r[6])?, float(r[7])?, float(r[8])?);
                }
            }
        }
        Ok(pass)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn render_targets_preserve_depth_only_and_sparse_colors() -> Result<()> {
        let library = rt::Library::from_metallib(include_bytes!(concat!(
            env!("OUT_DIR"),
            "/Probe.metallib"
        )))?;
        let vertex = rt::FunctionDescriptor::new(library.function("ready_quad")?);
        let mut d = rt::RenderPipelineDescriptor::new(rt::StageSource::Function(vertex));
        let mut bytes = [0; state::TARGET_OPTIONS];
        assert!(state::targets(&mut d, &bytes).is_err());
        d.rasterization_enabled = false;
        state::targets(&mut d, &bytes)?;
        d.rasterization_enabled = true;
        d.depth_format = Some(rt::PixelFormat::Depth32FloatStencil8);
        d.stencil_format = d.depth_format;
        state::targets(&mut d, &bytes)?;
        assert!(d.fragment.is_none() && d.color_attachments.iter().all(Option::is_none));
        let words = [80u32, 1, 9, 1, 0, 0, 1, 0, 0];
        let index = state::OPTIONS + 6 * 36; // slot seven
        for (i, w) in words.iter().enumerate() {
            bytes[index + i * 4..index + i * 4 + 4].copy_from_slice(&w.to_le_bytes());
        }
        state::targets(&mut d, &bytes)?;
        assert!(d.color_attachments[..7].iter().all(Option::is_none));
        let last = d.color_attachments[7].as_ref().unwrap();
        assert_eq!(last.pixel_format, rt::PixelFormat::BGRA8Unorm);
        assert!(last.blending_enabled);
        assert_eq!(
            last.write_mask,
            metal2vulkan::metal::ColorWriteMask::try_from(9u32)?
        );
        bytes[state::OPTIONS + 4] = 1;
        assert!(state::targets(&mut d, &bytes).is_err());
        Ok(())
    }
    #[test]
    fn front_back_and_operation_validation() {
        let mut a = [1, 1, 2, 0x020100, 0x7f, 0x1f, 7, 0x070605, 0xfe, 0x02];
        let d = depth_stencil(0, a).unwrap();
        assert_eq!(d.front_face_stencil.read_mask, 0x7f);
        assert_eq!(
            d.front_face_stencil.depth_stencil_pass_operation,
            rt::StencilOperation::Replace
        );
        assert_eq!(d.back_face_stencil.write_mask, 2);
        assert_eq!(
            d.back_face_stencil.depth_stencil_pass_operation,
            rt::StencilOperation::DecrementWrap
        );
        assert!(depth_stencil(1, a).is_err());
        a[7] = 8;
        assert!(depth_stencil(0, a).is_err());
    }
    #[test]
    fn slots_and_depth_stencil_alias() {
        let mut t = Targets::default();
        let r = [8, 2, 1, 2, 1, 0, 0, 0, 0, 0];
        t.add(8, r).unwrap();
        let mut wrong = r;
        wrong[1] = 0;
        assert!(t.add(9, wrong).is_err());
        t.add(9, r).unwrap();
        assert!(t.add(8, r).is_err());
        assert!(t.add(10, r).is_err());
        wrong[4] = 2;
        assert!(t.add(1, wrong).is_err());
    }
}

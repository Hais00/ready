// SPDX-License-Identifier: GPL-3.0-only
use super::*;
use crate::wire::u32le;
use metal2vulkan::{metal, pipeline};

pub const VERTEX_SLOTS: usize = 31;
pub const OPTIONS: usize = (8 + VERTEX_SLOTS * 6) * 4;
pub const TARGET_OPTIONS: usize = OPTIONS + 7 * 36;

fn yes(v: u32) -> Result<bool> {
    match v {
        0 => Ok(false),
        1 => Ok(true),
        _ => Err("invalid property".into()),
    }
}

pub fn sampler(bytes: &[u8]) -> Result<rt::SamplerDescriptor> {
    if bytes.len() != 64 {
        return Err("invalid sampler".into());
    }
    let word = |i: usize| u32le(&bytes[4 * i..]);
    // Every runtime sampler already has a descriptor-table slot. The
    // guest chooses whether it may export that slot as an MTLResourceID.
    yes(word(13))?;
    if word(14) | word(15) != 0 {
        return Err("unsupported sampler descriptor".into());
    }
    let mut d = rt::SamplerDescriptor::new();
    d.min_filter = rt::SamplerMinMagFilter::try_from(word(0))?;
    d.mag_filter = rt::SamplerMinMagFilter::try_from(word(1))?;
    d.mip_filter = rt::SamplerMipFilter::try_from(word(2))?;
    d.s_address_mode = rt::SamplerAddressMode::try_from(word(3))?;
    d.t_address_mode = rt::SamplerAddressMode::try_from(word(4))?;
    d.r_address_mode = rt::SamplerAddressMode::try_from(word(5))?;
    d.max_anisotropy = word(6);
    d.normalized_coordinates = yes(word(7))?;
    d.compare_function = rt::CompareFunction::try_from(word(8))?;
    d.border_color = rt::SamplerBorderColor::try_from(word(9))?;
    d.lod_min_clamp = f32::from_bits(word(10));
    d.lod_max_clamp = f32::from_bits(word(11));
    d.lod_average = yes(word(12))?;
    if d.lod_min_clamp.is_nan()
        || d.lod_max_clamp.is_nan()
        || d.lod_min_clamp > d.lod_max_clamp
        || !(1..=16).contains(&d.max_anisotropy)
    {
        return Err("invalid sampler limits".into());
    }
    Ok(d)
}

fn blend(color: &mut rt::ColorAttachmentDescriptor, bytes: &[u8]) -> Result<()> {
    let word = |i: usize| u32le(&bytes[4 * i..]);
    color.blending_enabled = yes(word(0))?;
    color.write_mask = metal::ColorWriteMask::try_from(word(1))?;
    color.source_rgb_blend_factor = metal::BlendFactor::try_from(word(2))?;
    color.destination_rgb_blend_factor = metal::BlendFactor::try_from(word(3))?;
    color.rgb_blend_operation = metal::BlendOperation::try_from(word(4))?;
    color.source_alpha_blend_factor = metal::BlendFactor::try_from(word(5))?;
    color.destination_alpha_blend_factor = metal::BlendFactor::try_from(word(6))?;
    color.alpha_blend_operation = metal::BlendOperation::try_from(word(7))?;
    Ok(())
}

pub fn targets(d: &mut rt::RenderPipelineDescriptor, bytes: &[u8]) -> Result<()> {
    if bytes.len() != TARGET_OPTIONS {
        return Err("invalid attachment state".into());
    }
    render(d, &bytes[..OPTIONS])?;
    for (slot, record) in d.color_attachments[1..]
        .iter_mut()
        .zip(bytes[OPTIONS..].chunks_exact(36))
    {
        let format = u32le(record);
        if format == 0 {
            if record[4..].iter().any(|&v| v != 0) {
                return Err("state for missing color attachment".into());
            }
        } else {
            let mut color = rt::ColorAttachmentDescriptor::new(rt::PixelFormat::try_from(format)?);
            blend(&mut color, &record[4..])?;
            *slot = Some(color);
        }
    }
    if d.rasterization_enabled
        && d.depth_format.is_none()
        && d.stencil_format.is_none()
        && d.color_attachments.iter().all(Option::is_none)
    {
        return Err("empty render pipeline".into());
    }
    Ok(())
}

pub fn render(d: &mut rt::RenderPipelineDescriptor, bytes: &[u8]) -> Result<()> {
    if bytes.len() != OPTIONS {
        return Err("invalid pipeline state".into());
    }
    let word = |i: usize| u32le(&bytes[4 * i..]);
    if let Some(color) = d.color_attachments[0].as_mut() {
        blend(color, &bytes[..32])?;
    }
    let rt::StageSource::Function(vertex) = &d.vertex else {
        return Err("invalid vertex stage".into());
    };
    let properties = vertex
        .function
        .properties(&metal2vulkan::Budget::standard())?;
    // A vertex-id shader takes its inputs only from the bound buffers,
    // even if the caller supplied a descriptor shared by other shaders.
    let mut v = pipeline::VertexDescriptor::new();
    for attr in properties.vertex_attributes().unwrap_or(&[]) {
        let i = attr.attribute_index() as usize;
        if i >= VERTEX_SLOTS {
            return Err("invalid vertex attribute".into());
        }
        let at = 8 + i * 3;
        let slot = word(at + 2);
        if slot >= VERTEX_SLOTS as u32 || word(at) == 0 {
            if !attr.is_active() {
                continue;
            }
            return Err("unbound vertex attribute".into());
        }
        let format = metal::VertexFormat::try_from(word(at))?;
        let source = pipeline::VertexAttributeDescriptor::new(format, word(at + 1), slot);
        v.attributes.insert(i as u32, source);
        let info = 8 + VERTEX_SLOTS * 3 + slot as usize * 3;
        // Metal's dynamic stride uses NSUIntegerMax. The fixed-width wire
        // reserves u32::MAX and keeps a zero constant stride distinct.
        let stride = word(info);
        let mut layout =
            pipeline::VertexBufferLayoutDescriptor::new((stride != u32::MAX).then_some(stride));
        layout.step_function = metal::VertexStepFunction::try_from(word(info + 1))?;
        layout.step_rate = word(info + 2);
        v.layouts.insert(slot, layout);
    }
    if !v.attributes.is_empty() {
        d.vertex_descriptor = Some(v);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn wire_bounds() {
        assert_eq!(OPTIONS, 776);
        assert!(sampler(&[0; 63]).is_err());
        assert!(sampler(&[0; 64]).is_err());
        let mut input = [0u8; 64];
        input[6 * 4] = 1;
        input[7 * 4] = 1;
        assert!(sampler(&input).is_ok());
        input[13 * 4] = 1;
        assert!(sampler(&input).is_ok());
        input[13 * 4] = 2;
        assert!(sampler(&input).is_err());
        input[13 * 4] = 0;
        input[14 * 4] = 1;
        assert!(sampler(&input).is_err());
        input[14 * 4] = 0;
        input[5 * 4] = 255;
        assert!(sampler(&input).is_err());
    }
}

// SPDX-License-Identifier: GPL-3.0-only
use super::*;

pub(crate) fn exercise(device: &rt::Device) -> Result<()> {
    let library =
        rt::Library::from_metallib(include_bytes!(concat!(env!("OUT_DIR"), "/Probe.metallib")))?;
    let source = rt::FunctionDescriptor::new(library.function("ready_transform")?);
    let descriptor = rt::ComputePipelineDescriptor::new(rt::StageSource::Function(source));
    let state = device.new_compute_pipeline_state(&descriptor, |_| Ok(Vec::new()))?;
    state.finish_pipeline()?;
    let queue = device.new_command_queue(3)?;
    const WORDS: u32 = 4096;
    let size = u64::from(WORDS) * 4;
    let block = device.take_block(rt::MemoryClass::Shared, size)?;
    let buffer = device.new_buffer(block.id, 0, size, Some(0))?;
    let words = buffer
        .contents()
        .ok_or("shared memory is not mapped")?
        .as_ptr()
        .cast::<u32>();
    for i in 0..WORDS {
        unsafe { words.add(i as usize).write(i + 1) };
    }
    let commands = queue.command_buffer()?;
    let mut encoder = commands.compute_command_encoder(rt::DispatchType::Serial)?;
    encoder.set_compute_pipeline_state(&state)?;
    encoder.set_buffer(Some(&buffer), 0, 0)?;
    encoder.dispatch_threadgroups([WORDS / 64, 1, 1], [64, 1, 1])?;
    encoder.end_encoding();
    commands.commit()?;
    commands.wait_until_completed()?;
    if commands.status() != rt::CommandBufferStatus::Completed {
        return Err("compute submission failed".into());
    }
    for i in 0..WORDS {
        let actual = unsafe { words.add(i as usize).read() };
        if actual != (((i + 1) * 11 + i) ^ 0x254A8713) {
            return Err(format!("shared buffer mismatch at index {i}").into());
        }
    }
    drop((commands, buffer));
    device.release_block(block)?;
    eprintln!(
        "READY_NATIVE_METAL verified compute_words={WORDS} unified={}",
        device.has_unified_memory()
    );
    render(device, &library, &queue)
}

fn render(device: &rt::Device, library: &rt::Library, queue: &rt::CommandQueue) -> Result<()> {
    let source = |name| -> Result<_> {
        Ok(rt::StageSource::Function(rt::FunctionDescriptor::new(
            library.function(name)?,
        )))
    };
    let format = rt::PixelFormat::BGRA8Unorm;
    let mut setup = rt::RenderPipelineDescriptor::new(source("ready_quad")?);
    setup.fragment = Some(source("ready_gradient")?);
    setup.color_attachments[0] = Some(rt::ColorAttachmentDescriptor::new(format));
    let state = device.new_render_pipeline_state(&setup, |_| Ok(Vec::new()))?;
    state.finish_pipeline()?;
    let mut d = rt::TextureDescriptor::new(rt::TextureType::Type2D, format, 64, 64);
    d.usage = rt::TextureUsage::RENDER_TARGET;
    d.storage_mode = rt::StorageMode::Private;
    let texture = device.new_texture(&d, Some(rt::IndexClass::Texture.range().start))?;
    let mut pass = rt::RenderPassDescriptor::default();
    pass.color_attachments[0].texture = Some(texture.clone());
    pass.color_attachments[0].load_action = rt::LoadAction::Clear;
    pass.color_attachments[0].store_action = rt::StoreAction::Store;
    let block = device.take_block(rt::MemoryClass::Shared, 16384)?;
    let buffer = device.new_buffer(block.id, 0, 16384, Some(0))?;
    let commands = queue.command_buffer()?;
    let mut render = commands.render_command_encoder(&pass)?;
    render.set_render_pipeline_state(&state)?;
    let color = [1.0_f32, 0., 0., 1.].map(f32::to_ne_bytes);
    render.set_fragment_bytes(color.as_flattened(), 0)?;
    render.draw_primitives(rt::PrimitiveType::Triangle, 0, 3, 1, 0)?;
    render.end_encoding();
    let mut blit = commands.blit_command_encoder()?;
    let layout = rt::BufferLayout {
        offset: 0,
        bytes_per_row: 256,
        bytes_per_image: 16384,
    };
    blit.copy_from_texture_to_buffer(
        &texture,
        rt::TexturePlace::default(),
        [64, 64, 1],
        &buffer,
        layout,
    )?;
    blit.end_encoding();
    commands.commit()?;
    commands.wait_until_completed()?;
    if commands.status() != rt::CommandBufferStatus::Completed {
        return Err("draw failed".into());
    }
    let bytes = buffer.contents().ok_or("no readback")?;
    let image = unsafe { std::slice::from_raw_parts(bytes.as_ptr(), 16384) };
    for (i, pixel) in image.as_chunks::<4>().0.iter().enumerate() {
        let expected = if i % 64 < 32 {
            [0, 0, 255, 255]
        } else {
            [255, 0, 0, 255]
        };
        if *pixel != expected {
            return Err(format!("pixel mismatch at {i}: {pixel:?}").into());
        }
    }
    drop((commands, buffer));
    device.release_block(block)?;
    eprintln!("READY_NATIVE_METAL verified render_pixels=4096 storage=private");
    Ok(())
}

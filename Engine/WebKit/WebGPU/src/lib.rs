// SPDX-License-Identifier: GPL-3.0-only
//! A WebGPU pass is self-contained. No WebKit object identifiers or native
//! pointers survive a submission. Only the validated output is returned.
use ash::vk;
use std::io::{self, Read, Write};
use std::os::fd::FromRawFd;
use std::time::Duration;
use wgpu::{util::DeviceExt, *};

const MAX: usize = 16 << 20;
const MAX_RESULT: usize = 32 << 20;
type Result<T> = std::result::Result<T, &'static str>;

struct Card {
    device: Device,
    queue: Queue,
    _instance: Instance,
}

impl Card {
    // The launcher has opened the real Vulkan loader and the owner's ICD.
    // The exclusive list is mandatory even when a system ICD exists.
    unsafe fn open(
        loader: vk::PFN_vkGetInstanceProcAddr,
        driver: vk::PFN_vkGetInstanceProcAddr,
        vendor: u32,
        device_id: u32,
    ) -> Result<Self> {
        let entry = ash::Entry::from_static_fn(ash::StaticFn {
            get_instance_proc_addr: loader,
        });
        let version = vk::API_VERSION_1_3;
        let flags = InstanceFlags::empty();
        let mut names = hal::vulkan::Instance::desired_extensions(&entry, version, flags)
            .map_err(|_| "loader extensions")?;
        names.push(ash::lunarg::direct_driver_loading::NAME);
        let pointers: Vec<_> = names.iter().map(|name| name.as_ptr()).collect();
        let drivers = [
            vk::DirectDriverLoadingInfoLUNARG::default().pfn_get_instance_proc_addr(Some(driver))
        ];
        let mut direct = vk::DirectDriverLoadingListLUNARG::default()
            .mode(vk::DirectDriverLoadingModeLUNARG::EXCLUSIVE)
            .drivers(&drivers);
        let app = vk::ApplicationInfo::default()
            .application_name(c"Ready WebGPU")
            .api_version(version);
        let info = vk::InstanceCreateInfo::default()
            .application_info(&app)
            .enabled_extension_names(&pointers)
            .push_next(&mut direct);
        let raw = entry
            .create_instance(&info, None)
            .map_err(|_| "exclusive Vulkan instance")?;
        let native = hal::vulkan::Instance::from_raw(
            entry,
            raw,
            version,
            0,
            None,
            names,
            flags,
            Default::default(),
            false,
            None,
        )
        .map_err(|_| "Vulkan adapter")?;
        let instance = Instance::from_hal::<hal::api::Vulkan>(native);
        let adapter = instance
            .enumerate_adapters(Backends::VULKAN)
            .into_iter()
            .find(|a| {
                let i = a.get_info();
                i.backend == Backend::Vulkan && i.vendor == vendor && i.device == device_id
            })
            .ok_or("owner mismatch or unsupported device")?;
        let (device, queue) =
            pollster::block_on(adapter.request_device(&DeviceDescriptor::default()))
                .map_err(|_| "WebGPU device creation")?;
        eprintln!("READY_WEBGPU Vulkan {vendor:04x}:{device_id:04x}");
        Ok(Self {
            device,
            queue,
            _instance: instance,
        })
    }
}

struct Packet<'a>(&'a [u8]);
impl<'a> Packet<'a> {
    fn take(&mut self, n: usize) -> Result<&'a [u8]> {
        let (value, rest) = self.0.split_at_checked(n).ok_or("short packet")?;
        self.0 = rest;
        Ok(value)
    }
    fn u32(&mut self) -> Result<u32> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }
    fn limit(&mut self, max: u32) -> Result<u32> {
        let n = self.u32()?;
        if n > max {
            return Err("field exceeds limit");
        }
        Ok(n)
    }
    fn text(&mut self, max: u32) -> Result<&'a str> {
        let size = self.limit(max)?;
        std::str::from_utf8(self.take(size as usize)?).map_err(|_| "invalid UTF-8")
    }
    fn stage(&mut self, device: &Device) -> Result<(ShaderModule, &'a str)> {
        let source = self.text(1024 * 1024)?;
        let entry = self.text(1024)?;
        if source.is_empty() || entry.is_empty() {
            return Err("empty shader");
        }
        // Public wgpu API performs WGSL validation, resource bounds checks
        // and SPIR-V generation. Never accept native shader binaries.
        let module = device.create_shader_module(ShaderModuleDescriptor {
            label: None,
            source: ShaderSource::Wgsl(source.into()),
        });
        Ok((module, entry))
    }
}

struct Input {
    group: u32,
    binding: u32,
    kind: u32,
    buffer: Buffer,
}
fn format(v: u32) -> Result<VertexFormat> {
    use VertexFormat::*;
    [
        Float32, Float32x2, Float32x3, Float32x4, Uint32, Uint32x2, Uint32x3, Uint32x4, Sint32,
        Sint32x2, Sint32x3, Sint32x4,
    ]
    .get(v as usize)
    .copied()
    .ok_or("vertex format")
}

impl Card {
    fn run(&self, width: u32, height: u32, packet: &mut Packet) -> Result<Vec<u8>> {
        if packet.u32()? != 0x31574752 {
            return Err("unknown version");
        }
        let kind = packet.u32()?;
        let d = &self.device;
        let mut render = None;
        let mut compute = None;
        let mut texture = None;
        let mut clear = Color::TRANSPARENT;
        let mut row_bytes = 0;
        let mut slots = 0;
        if kind == 1 {
            let target = [
                TextureFormat::Rgba8Unorm,
                TextureFormat::Bgra8Unorm,
                TextureFormat::Rgba8UnormSrgb,
                TextureFormat::Bgra8UnormSrgb,
                TextureFormat::Rgb10a2Unorm,
                TextureFormat::Rgba16Float,
            ][packet.limit(5)? as usize];
            // The target performs the conversion from linear WGSL floats
            // (including the clear). Preserve its exact packed representation.
            row_bytes = width * target.block_copy_size(None).ok_or("color format")?;
            if u64::from(row_bytes) * u64::from(height) > MAX_RESULT as u64 {
                return Err("target too large");
            }
            let topology = [
                PrimitiveTopology::PointList,
                PrimitiveTopology::LineList,
                PrimitiveTopology::LineStrip,
                PrimitiveTopology::TriangleList,
                PrimitiveTopology::TriangleStrip,
            ][packet.limit(4)? as usize];
            let front_face = [FrontFace::Ccw, FrontFace::Cw][packet.limit(1)? as usize];
            let cull_mode = [None, Some(Face::Front), Some(Face::Back)][packet.limit(2)? as usize];
            for v in [&mut clear.r, &mut clear.g, &mut clear.b, &mut clear.a] {
                *v = f32::from_bits(packet.u32()?) as f64;
                if !v.is_finite() {
                    return Err("invalid clear");
                }
            }
            let (vs, vertex) = packet.stage(d)?;
            let (fs, fragment) = packet.stage(d)?;
            slots = packet.limit(8)?;
            let mut arrays = Vec::new();
            for _ in 0..slots {
                let stride = packet.limit(2048)? as u64;
                let step =
                    [VertexStepMode::Vertex, VertexStepMode::Instance][packet.limit(1)? as usize];
                let mut attrs = Vec::new();
                for _ in 0..packet.limit(16)? {
                    attrs.push(VertexAttribute {
                        format: format(packet.u32()?)?,
                        offset: packet.limit(2048)? as u64,
                        shader_location: packet.limit(15)?,
                    });
                }
                arrays.push((stride, step, attrs));
            }
            let layouts: Vec<_> = arrays
                .iter()
                .map(|(stride, step, attrs)| VertexBufferLayout {
                    array_stride: *stride,
                    step_mode: *step,
                    attributes: attrs,
                })
                .collect();
            render = Some(d.create_render_pipeline(&RenderPipelineDescriptor {
                label: None,
                layout: None,
                vertex: VertexState {
                    module: &vs,
                    entry_point: Some(vertex),
                    buffers: &layouts,
                    compilation_options: Default::default(),
                },
                fragment: Some(FragmentState {
                    module: &fs,
                    entry_point: Some(fragment),
                    targets: &[Some(target.into())],
                    compilation_options: Default::default(),
                }),
                primitive: PrimitiveState {
                    topology,
                    front_face,
                    cull_mode,
                    ..Default::default()
                },
                depth_stencil: None,
                multisample: Default::default(),
                multiview: None,
                cache: None,
            }));
            texture = Some(d.create_texture(&TextureDescriptor {
                label: None,
                size: Extent3d {
                    width,
                    height,
                    depth_or_array_layers: 1,
                },
                mip_level_count: 1,
                sample_count: 1,
                dimension: TextureDimension::D2,
                format: target,
                usage: TextureUsages::RENDER_ATTACHMENT | TextureUsages::COPY_SRC,
                view_formats: &[],
            }));
        } else if kind == 2 {
            let (cs, entry) = packet.stage(d)?;
            compute = Some(d.create_compute_pipeline(&ComputePipelineDescriptor {
                label: None,
                layout: None,
                module: &cs,
                entry_point: Some(entry),
                compilation_options: Default::default(),
                cache: None,
            }));
        } else {
            return Err("unknown pass");
        }

        let (x, y, z, first) = (packet.u32()?, packet.u32()?, packet.u32()?, packet.u32()?);
        if x == 0 || y == 0 || (x as u64) * (y as u64) > 16_777_216 {
            return Err("work limit");
        }
        let mut inputs = Vec::new();
        let mut output_size = 0u64;
        let mut groups = 0;
        let mut vertices = 0;
        for _ in 0..packet.limit(32)? {
            let group = packet.limit(3)?;
            let binding = packet.limit(255)?;
            let kind = packet.limit(3)?;
            let length = packet.limit(MAX as u32)?;
            if length == 0 || length % 4 != 0 {
                return Err("input length");
            }
            let usage = match kind {
                0 => BufferUsages::UNIFORM,
                1 => BufferUsages::STORAGE,
                2 => {
                    output_size += length as u64;
                    BufferUsages::STORAGE | BufferUsages::COPY_SRC
                }
                _ => {
                    vertices += 1;
                    BufferUsages::VERTEX
                }
            };
            if kind != 3 {
                groups = groups.max(group + 1);
            }
            let buffer = d.create_buffer_init(&util::BufferInitDescriptor {
                label: None,
                contents: packet.take(length as usize)?,
                usage,
            });
            inputs.push(Input {
                group,
                binding,
                kind,
                buffer,
            });
        }
        if vertices != slots || packet.0.len() % 16 != 0 || packet.0.len() > 1023 * 16 {
            return Err("bad input count");
        }
        let mut jobs = vec![(x, y, z, first)];
        while !packet.0.is_empty() {
            jobs.push((packet.u32()?, packet.u32()?, packet.u32()?, packet.u32()?));
        }
        let mut work = 0u64;
        for &(x, y, z, first) in &jobs {
            if x == 0 || y == 0 || (kind == 2 && (z == 0 || first != 0)) {
                return Err("command bounds");
            }
            let count = u64::from(x) * u64::from(y);
            work =
                work.saturating_add(count.saturating_mul(if kind == 2 { u64::from(z) } else { 1 }));
        }
        if work > if kind == 2 { 1_048_576 } else { 16_777_216 } {
            return Err("batch work limit");
        }
        let mut bind_groups = Vec::new();
        for group in 0..groups {
            let layout = if let Some(p) = &render {
                p.get_bind_group_layout(group)
            } else {
                compute.as_ref().unwrap().get_bind_group_layout(group)
            };
            let entries: Vec<_> = inputs
                .iter()
                .filter(|v| v.kind != 3 && v.group == group)
                .map(|v| BindGroupEntry {
                    binding: v.binding,
                    resource: v.buffer.as_entire_binding(),
                })
                .collect();
            bind_groups.push(d.create_bind_group(&BindGroupDescriptor {
                label: None,
                layout: &layout,
                entries: &entries,
            }));
        }
        let pitch = row_bytes.next_multiple_of(COPY_BYTES_PER_ROW_ALIGNMENT);
        if render.is_some() {
            if output_size != 0 {
                return Err("render pass side effects");
            }
            output_size = u64::from(pitch) * u64::from(height);
        }
        // The wire limit applies to tightly packed rows. Only the local
        // readback allocation includes the per-row copy alignment.
        if output_size == 0 || (render.is_none() && output_size > MAX as u64) {
            return Err("output size");
        }
        let read = d.create_buffer(&BufferDescriptor {
            label: None,
            size: output_size,
            usage: BufferUsages::COPY_DST | BufferUsages::MAP_READ,
            mapped_at_creation: false,
        });
        let mut encoder = d.create_command_encoder(&Default::default());
        if let Some(pipeline) = &render {
            let target = texture.as_ref().unwrap();
            let view = target.create_view(&Default::default());
            {
                let mut pass = encoder.begin_render_pass(&RenderPassDescriptor {
                    color_attachments: &[Some(RenderPassColorAttachment {
                        view: &view,
                        resolve_target: None,
                        depth_slice: None,
                        ops: Operations {
                            load: LoadOp::Clear(clear),
                            store: StoreOp::Store,
                        },
                    })],
                    ..Default::default()
                });
                pass.set_pipeline(pipeline);
                for (n, group) in bind_groups.iter().enumerate() {
                    pass.set_bind_group(n as u32, group, &[]);
                }
                for v in inputs.iter().filter(|v| v.kind == 3) {
                    if v.binding >= slots {
                        return Err("vertex slot");
                    }
                    pass.set_vertex_buffer(v.binding, v.buffer.slice(..));
                }
                for &(x, y, z, first) in &jobs {
                    pass.draw(
                        z..z.checked_add(x).ok_or("vertex overflow")?,
                        first..first.checked_add(y).ok_or("instance overflow")?,
                    );
                }
            }
            encoder.copy_texture_to_buffer(
                target.as_image_copy(),
                TexelCopyBufferInfo {
                    buffer: &read,
                    layout: TexelCopyBufferLayout {
                        offset: 0,
                        bytes_per_row: Some(pitch),
                        rows_per_image: Some(height),
                    },
                },
                target.size(),
            );
        } else {
            if z == 0 || first != 0 || u64::from(x) * u64::from(y) * u64::from(z) > 1_048_576 {
                return Err("dispatch limit");
            }
            {
                let mut pass = encoder.begin_compute_pass(&Default::default());
                pass.set_pipeline(compute.as_ref().unwrap());
                for (n, group) in bind_groups.iter().enumerate() {
                    pass.set_bind_group(n as u32, group, &[]);
                }
                for &(x, y, z, _) in &jobs {
                    pass.dispatch_workgroups(x, y, z);
                }
            }
            let mut offset = 0;
            for v in inputs.iter().filter(|v| v.kind == 2) {
                encoder.copy_buffer_to_buffer(&v.buffer, 0, &read, offset, v.buffer.size());
                offset += v.buffer.size();
            }
        }
        let submission = self.queue.submit([encoder.finish()]);
        let (tx, rx) = std::sync::mpsc::channel();
        read.slice(..).map_async(MapMode::Read, move |status| {
            let _ = tx.send(status);
        });
        d.poll(PollType::Wait {
            submission_index: Some(submission),
            timeout: Some(Duration::from_secs(1)),
        })
        .map_err(|_| "GPU timeout")?;
        rx.recv_timeout(Duration::from_millis(100))
            .map_err(|_| "no completion")?
            .map_err(|_| "readback")?;
        let bytes = read.slice(..).get_mapped_range();
        if render.is_none() || pitch == row_bytes {
            return Ok(bytes.to_vec());
        }
        let mut packed = Vec::with_capacity(row_bytes as usize * height as usize);
        for row in bytes.chunks_exact(pitch as usize) {
            packed.extend_from_slice(&row[..row_bytes as usize]);
        }
        Ok(packed)
    }
}

fn serve(card: &Card, mut out: std::fs::File) -> Result<()> {
    let mut input = io::stdin().lock();
    loop {
        let mut header = [0; 24];
        match input.read(&mut header[..1]) {
            Ok(0) => return Ok(()),
            Ok(_) => (),
            Err(_) => return Err("read"),
        }
        input.read_exact(&mut header[1..]).map_err(|_| "header")?;
        let mut req = Packet(&header);
        if req.u32()? != 17 {
            return Err("invalid operation");
        }
        let (width, height) = (req.limit(4096)?, req.limit(2560)?);
        if width == 0
            || height == 0
            || width * height > (MAX_RESULT / 4) as u32
            || req.u32()? != 0
            || req.u32()? != 0
        {
            return Err("invalid header");
        }
        let mut body = vec![0; req.limit(MAX as u32)? as usize];
        input.read_exact(&mut body).map_err(|_| "body")?;
        card.device.push_error_scope(ErrorFilter::Validation);
        let result = card.run(width, height, &mut Packet(&body));
        let error = pollster::block_on(card.device.pop_error_scope());
        let data = result?;
        if error.is_some() || data.len() > MAX_RESULT {
            return Err("WebGPU validation");
        }
        out.write_all(&(data.len() as u32).to_le_bytes())
            .and_then(|_| out.write_all(&data))
            .map_err(|_| "write")?;
    }
}

#[no_mangle]
pub unsafe extern "C" fn ready_wgpu_run(
    loader: vk::PFN_vkGetInstanceProcAddr,
    driver: vk::PFN_vkGetInstanceProcAddr,
    vendor: u32,
    device: u32,
    replies: i32,
) -> i32 {
    // The dedicated client exits on validation or device failure. The
    // launcher treats an empty reply or EOF as a request for local replay.
    std::panic::set_hook(Box::new(|_| eprintln!("READY_WEBGPU refused submission")));
    let response = std::panic::catch_unwind(|| {
        let card = Card::open(loader, driver, vendor, device)?;
        serve(&card, std::fs::File::from_raw_fd(replies))
    });
    match response {
        Ok(Ok(())) => 0,
        Ok(Err(reason)) => {
            eprintln!("READY_WEBGPU {reason}");
            1
        }
        Err(_) => 1,
    }
}

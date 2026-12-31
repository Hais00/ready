// SPDX-License-Identifier: GPL-3.0-only
// Queue serialization and resource lifetimes for Ready's resident outputs.
use super::*;
use std::ffi::c_void;
use std::ptr;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Callbacks {
    pub mode: u32,
    pub(crate) context: *mut c_void,
    start: unsafe extern "C" fn(
        *mut c_void,
        vk::Instance,
        vk::PhysicalDevice,
        vk::Device,
        vk::PFN_vkGetInstanceProcAddr,
        vk::PFN_vkGetDeviceProcAddr,
        vk::Queue,
        u32,
        *const *const c_char,
        u32,
    ) -> bool,
    frame: unsafe extern "C" fn(
        *mut c_void,
        vk::Image,
        vk::ImageLayout,
        u32,
        u32,
        *mut *const u8,
        *mut usize,
    ) -> bool,
    stop: unsafe extern "C" fn(*mut c_void),
    /// Under the queue lock: records and submits one encode on a free slot.
    pub(crate) submit:
        unsafe extern "C" fn(*mut c_void, vk::Image, vk::ImageLayout, u32, u32, *mut u32) -> bool,
    /// Waits for the slot's encode. With a null `bytes` that is all; otherwise
    /// it also answers the packet and frees the slot, as a failure does.
    pub(crate) collect:
        unsafe extern "C" fn(*mut c_void, u32, *mut *const u8, *mut usize, *mut u64) -> bool,
}

pub(crate) struct Output {
    callbacks: Callbacks,
    device: rt::Device,
    failed: bool,
    frames: u64,
    sent: u64,
}

pub(crate) fn options(mode: u32, physical: &rt::PhysicalDevice) -> Result<rt::DeviceOptions> {
    let checked = physical.check()?;
    let mut options = rt::DeviceOptions::default();
    options.fold_terminal_blit_barriers = !crate::profile::marker(c"separate-blit-end");
    options.prefer_storage_constant_views = crate::profile::marker(c"storage-constant-views");
    options.pull_vertices = crate::profile::marker(c"vertex-pull");
    // Early copies (EARLY.md). The forced lanes are for tests on unified memory, the check for
    // tests anywhere: it is slow.
    options.early = [
        (c"early-off", rt::Early::Off),
        (c"early-main", rt::Early::Main),
        (c"early-force", rt::Early::Force),
        (c"early-beside", rt::Early::ForceBeside),
    ]
    .into_iter()
    .find(|(name, _)| crate::profile::marker(name))
    .map_or(rt::Early::Auto, |(_, early)| early);
    options.early_check = crate::profile::marker(c"early-check");
    options.early_gate_timing = crate::profile::marker(c"transfer-clock");
    options.pipeline_statistics = crate::profile::marker(c"pipeline-stats");
    // Where the runtime keeps its descriptors: Auto unless a marker says.
    options.descriptors = [
        (c"descriptors-sets", rt::Descriptors::Sets),
        (c"descriptors-buffer", rt::Descriptors::Buffer),
    ]
    .into_iter()
    .find(|(name, _)| crate::profile::marker(name))
    .map_or(rt::Descriptors::Auto, |(_, descriptors)| descriptors);
    // The launcher scopes this private directory by profile, game and GPU.
    if let Some(dir) = std::env::var_os("READY_NATIVE_GPU_CACHE") {
        use std::os::unix::fs::MetadataExt;
        let path = Path::new(&dir);
        if path.is_absolute()
            && path.canonicalize().is_ok_and(|p| p == path)
            && path.metadata().is_ok_and(|m| {
                m.is_dir() && m.uid() == unsafe { libc::geteuid() } && (m.mode() & 0o077) == 0
            })
        {
            options.pipeline_cache_dir = Some(path.to_owned());
        }
    }
    match mode {
        0 => {}
        1 => {
            for ext in [
                ash::khr::external_memory_fd::NAME,
                ash::ext::image_drm_format_modifier::NAME,
            ] {
                options.extensions.push(rt::DeviceExtension::new(ext));
            }
        }
        2 if checked.float16 => {}
        2 => return Err("PyroWave requires shaderFloat16".into()),
        _ => return Err("unknown presentation mode".into()),
    }
    Ok(options)
}

/// Says which way the runtime made `device` keep its descriptors.
pub(crate) fn report_descriptors(device: &rt::Device) {
    eprintln!(
        "READY_NATIVE_METAL descriptor_buffer={}",
        device.counters().gauges().descriptor_buffer
    );
}

/// The image of a drawable the owner's output of `mode` can read, in its home layout.
pub(crate) fn drawable(
    texture: &rt::Texture,
    sent_width: u64,
    sent_height: u64,
    mode: u32,
) -> Result<(vk::Image, vk::ImageLayout)> {
    let desc = texture.descriptor();
    if u64::from(desc.width) != sent_width || u64::from(desc.height) != sent_height {
        return Err("drawable size mismatch".into());
    }
    let (image, home, usage) = texture
        .ready_color_image()
        .ok_or("unsupported drawable image")?;
    let needed = if mode == 1 {
        vk::ImageUsageFlags::TRANSFER_SRC
    } else {
        vk::ImageUsageFlags::SAMPLED
    };
    if !usage.contains(needed) {
        return Err("drawable lacks the required usage".into());
    }
    Ok((image, home))
}

impl Output {
    pub fn new(instance: &rt::Instance, device: &rt::Device, callbacks: Callbacks) -> Result<Self> {
        if callbacks.mode != 0 {
            let raw = device.raw();
            let extensions: Vec<_> = device
                .extensions()
                .iter()
                .map(|name| name.as_ptr())
                .collect();
            let gipa = instance.raw().0.static_fn().get_instance_proc_addr;
            let gdpa = raw.instance.fp_v1_0().get_device_proc_addr;
            // Each native endpoint copies the extension list and borrows only
            // this runtime's live instance, device and queue.
            let started = device.with_present_queue(|queue| unsafe {
                (callbacks.start)(
                    callbacks.context,
                    raw.instance.handle(),
                    raw.physical_device,
                    raw.device.handle(),
                    gipa,
                    gdpa,
                    queue,
                    raw.queue_family_index,
                    extensions.as_ptr(),
                    extensions.len() as u32,
                )
            });
            if !started {
                return Err("unable to open selected native output".into());
            }
        }
        Ok(Self {
            callbacks,
            device: device.clone(),
            failed: false,
            frames: 0,
            sent: 0,
        })
    }

    pub fn mode(&self) -> u32 {
        self.callbacks.mode
    }
    /// For the presenter, which calls the encoder from its own threads and
    /// must be dropped before this output.
    pub(crate) fn callbacks(&self) -> Callbacks {
        self.callbacks
    }
    pub fn caps(&self) -> u32 {
        match self.mode() {
            1 => 3,
            2 => 5,
            _ => 1,
        }
    }

    pub fn present(
        &mut self,
        texture: &rt::Texture,
        sent_width: u64,
        sent_height: u64,
        mode: u32,
    ) -> Result<&[u8]> {
        if self.failed || mode != self.mode() || !matches!(mode, 1 | 2) {
            return Err("output not available".into());
        }
        let desc = texture.descriptor();
        let (image, home) = drawable(texture, sent_width, sent_height, mode)?;
        let mut bytes = ptr::null();
        let mut len = 0usize;
        // A guest cannot send an image or a layout. We only present after
        // finish(), and keep the live texture until the port/encoder is done.
        let ok = self.device.with_present_queue(|_| unsafe {
            (self.callbacks.frame)(
                self.callbacks.context,
                image,
                home,
                desc.width,
                desc.height,
                &mut bytes,
                &mut len,
            )
        });
        if !ok
            || (mode == 1 && len != 0)
            || (mode == 2 && (bytes.is_null() || !(8..=16 << 20).contains(&len)))
        {
            self.failed = true;
            return Err("external presentation failed".into());
        }
        self.frames += 1;
        self.sent += len as u64;
        if mode == 1 {
            return Ok(&[]);
        }
        // C++ owns this one packet until the next &mut self call or Drop.
        Ok(unsafe { std::slice::from_raw_parts(bytes, len) })
    }
}
impl Drop for Output {
    fn drop(&mut self) {
        if self.device.counters().gauges().descriptor_buffer != 0 {
            eprintln!(
                "READY_NATIVE_METAL descriptor_bytes_written={}",
                self.device.counters().metrics().descriptor_bytes_written
            );
        }
        if self.mode() != 0 {
            self.device
                .with_present_queue(|_| unsafe { (self.callbacks.stop)(self.callbacks.context) });
            eprintln!(
                "READY_NATIVE_METAL route={} frames={} payload={}",
                self.mode(),
                self.frames,
                self.sent
            );
        }
    }
}

#[cfg(all(test, target_os = "macos"))]
impl Callbacks {
    // Mode zero has no display/encoder callbacks. Refuse accidental use.
    pub(crate) fn test_framebuffer() -> Self {
        unsafe extern "C" fn start(
            _: *mut c_void,
            _: vk::Instance,
            _: vk::PhysicalDevice,
            _: vk::Device,
            _: vk::PFN_vkGetInstanceProcAddr,
            _: vk::PFN_vkGetDeviceProcAddr,
            _: vk::Queue,
            _: u32,
            _: *const *const c_char,
            _: u32,
        ) -> bool {
            false
        }
        unsafe extern "C" fn frame(
            _: *mut c_void,
            _: vk::Image,
            _: vk::ImageLayout,
            _: u32,
            _: u32,
            _: *mut *const u8,
            _: *mut usize,
        ) -> bool {
            false
        }
        unsafe extern "C" fn stop(_: *mut c_void) {}
        unsafe extern "C" fn submit(
            _: *mut c_void,
            _: vk::Image,
            _: vk::ImageLayout,
            _: u32,
            _: u32,
            _: *mut u32,
        ) -> bool {
            false
        }
        unsafe extern "C" fn collect(
            _: *mut c_void,
            _: u32,
            _: *mut *const u8,
            _: *mut usize,
            _: *mut u64,
        ) -> bool {
            false
        }
        Callbacks {
            mode: 0,
            context: std::ptr::null_mut(),
            start,
            frame,
            stop,
            submit,
            collect,
        }
    }
}

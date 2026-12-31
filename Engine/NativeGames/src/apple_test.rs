// SPDX-License-Identifier: GPL-3.0-only
//! Opt-in development test. Exercise the translator on the Mac's integrated GPU.
//! This module is excluded from ReadyNativeGPU. Production always requires
//! the session owner, a matching PCI identity and the selected vendor driver.
use super::*;
use std::ffi::CString;
use std::fs::File;
use std::os::fd::AsFd;
use std::os::unix::net::UnixStream;
use std::path::PathBuf;

#[test]
#[ignore = "requires a locally built Ready.app and a MetalBench test peer"]
fn metalbench() -> Result<()> {
    let dir = PathBuf::from(std::env::var_os("READY_TEST_APPLE_APP").ok_or("missing test bundle")?)
        .canonicalize()?
        .join("Contents/Frameworks");
    let loader = dir.join("libvulkan.1.dylib");
    let driver = dir.join("libvulkan_kosmickrisp.dylib");
    for path in [&loader, &driver] {
        if path.canonicalize()? != *path || !path.is_file() {
            return Err("missing or redirected Apple Vulkan dependency".into());
        }
    }
    let socket = UnixStream::from(std::io::stdin().as_fd().try_clone_to_owned()?);
    if !socket.peer_addr()?.is_unnamed() {
        return Err("expected the local test socket pair".into());
    }
    let mut replies = File::from(socket.as_fd().try_clone_to_owned()?);
    // SAFETY: the test runner has verified the signed Ready bundle. Only its
    // Apple Vulkan ICD is passed to the loader, in exclusive mode. Keep the
    // library mapped until the standalone test process terminates.
    let target = CString::new(driver.as_os_str().as_bytes())?;
    let instance = unsafe {
        let handle = libc::dlopen(target.as_ptr(), libc::RTLD_LOCAL | libc::RTLD_NOW);
        if handle.is_null() {
            return Err("Apple Vulkan ICD unavailable".into());
        }
        let symbol = libc::dlsym(handle, c"vk_icdGetInstanceProcAddr".as_ptr());
        if symbol.is_null() {
            return Err("missing Apple Vulkan ICD entry".into());
        }
        let get: vk::PFN_vkGetInstanceProcAddr = std::mem::transmute(symbol);
        rt::Instance::with_drivers(Some(&loader), &[], &[get])?
    };
    let physical = instance
        .physical_devices()?
        .into_iter()
        .find(|p| {
            let props = unsafe { instance.raw().1.get_physical_device_properties(p.raw()) };
            props.vendor_id == 0x106b && props.device_type == vk::PhysicalDeviceType::INTEGRATED_GPU
        })
        .ok_or("an integrated Apple GPU is required")?;
    let props = unsafe {
        instance
            .raw()
            .1
            .get_physical_device_properties(physical.raw())
    };
    eprintln!(
        "Apple Vulkan test device {:?}",
        props.device_name_as_c_str()?
    );
    crate::profile::start();
    let device = rt::Device::new(&physical, output::options(0, &physical)?)?;
    output::report_descriptors(&device);
    for kind in [rt::IndexClass::Texture, rt::IndexClass::Sampler] {
        let r = kind.range();
        device.grant_indices(kind, r.start, r.end - r.start)?;
    }
    // Ensure both compute and render work before serving the real workload.
    verify::exercise(&device)?;
    let fresh = || -> Result<resources::Renderer> {
        let output =
            output::Output::new(&instance, &device, output::Callbacks::test_framebuffer())?;
        resources::Renderer::new(&instance, &physical, &device, output)
    };
    fresh()?.exercise_session()?;
    fresh()?.exercise_drop_in_flight()?;
    timing::exercise(fresh()?)?;
    twin::exercise(fresh()?)?;
    fresh()?.exercise_creation()?;
    let result = {
        let output =
            output::Output::new(&instance, &device, output::Callbacks::test_framebuffer())?;
        let mut renderer = resources::Renderer::new(&instance, &physical, &device, output)?;
        renderer.exercise_async_uploads()?;
        wire::serve(&mut renderer, &mut replies)
    };
    if !device.quiesce(Duration::from_secs(12)) {
        return Err("Apple test device did not drain".into());
    }
    drop(device);
    if !instance.wait_until_devices_torn_down(Duration::from_secs(30)) {
        return Err("Apple test device teardown timed out".into());
    }
    crate::profile::finish();
    result
}

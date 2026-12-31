// SPDX-License-Identifier: GPL-3.0-only
//! Ready's native game renderer. All Vulkan handles stay in this owner-admitted process.
use ash::vk;
use metal2vulkan_runtime as rt;
use std::{
    ffi::{c_char, CStr, OsStr},
    os::unix::ffi::OsStrExt,
    path::Path,
    time::Duration,
};

#[cfg(all(test, target_os = "macos"))]
mod apple_test;
mod attachments;
mod commands;
mod compile_queue;
mod compiler;
mod diagnostic;
mod events;
mod gpu_readback;
mod heap;
mod inbox;
mod inplace;
mod local;
mod output;
mod present;
mod profile;
mod readback;
mod resources;
mod share;
mod specialize;
mod state;
mod texture;
mod timing;
mod transfer_clock;
mod twin;
mod upload;
mod verify;
mod wire;
type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
struct Card {
    vendor: u32,
    device: u32,
    pci: [u32; 4],
}

impl Card {
    fn accepts(self, driver: vk::DriverId) -> bool {
        matches!(
            (self.vendor, driver),
            (0x1002, vk::DriverId::MESA_RADV) | (0x10de, vk::DriverId::NVIDIA_PROPRIETARY)
        )
    }

    fn select(self, instance: &rt::Instance) -> Result<rt::PhysicalDevice> {
        let (_, api) = instance.raw();
        let mut selected = None;
        for physical in instance.physical_devices()? {
            let raw = physical.raw();
            // The owner supplies a physical PCI address, not just a vendor preference.
            let extensions = unsafe { api.enumerate_device_extension_properties(raw) }?;
            if !extensions
                .iter()
                .any(|e| e.extension_name_as_c_str().ok() == Some(ash::ext::pci_bus_info::NAME))
            {
                continue;
            }
            let mut pci = vk::PhysicalDevicePCIBusInfoPropertiesEXT::default();
            let mut driver = vk::PhysicalDeviceDriverProperties::default();
            let mut props = vk::PhysicalDeviceProperties2::default()
                .push_next(&mut pci)
                .push_next(&mut driver);
            unsafe { api.get_physical_device_properties2(raw, &mut props) };
            let p = props.properties;
            if p.vendor_id != self.vendor
                || p.device_id != self.device
                || !self.accepts(driver.driver_id)
                || self.pci
                    != [
                        pci.pci_domain,
                        pci.pci_bus,
                        pci.pci_device,
                        pci.pci_function,
                    ]
            {
                continue;
            }
            if selected.is_some() {
                return Err("ambiguous OpenPCI adapter".into());
            }
            eprintln!(
                "READY_NATIVE_METAL adapter={:04x}:{:04x} driver={} vulkan={}.{}.{}",
                self.vendor,
                self.device,
                driver.driver_id.as_raw(),
                vk::api_version_major(p.api_version),
                vk::api_version_minor(p.api_version),
                vk::api_version_patch(p.api_version)
            );
            selected = Some(physical);
        }
        selected.ok_or_else(|| "no matching Ready Vulkan device".into())
    }
}

fn run(
    instance: &rt::Instance,
    card: Card,
    reply: i32,
    diagnostic: bool,
    callbacks: output::Callbacks,
) -> Result<()> {
    let physical = card.select(instance)?;
    let device = rt::Device::new(&physical, output::options(callbacks.mode, &physical)?)?;
    output::report_descriptors(&device);
    for kind in [rt::IndexClass::Texture, rt::IndexClass::Sampler] {
        let r = kind.range();
        device.grant_indices(kind, r.start, r.end - r.start)?;
    }
    let result = if diagnostic {
        verify::exercise(&device)
    } else {
        wire::serve_device(instance, &physical, &device, card, reply, callbacks)
    };
    if !device.quiesce(Duration::from_secs(10)) {
        return Err("command queue did not drain".into());
    }
    if profile::marker(c"pipeline-stats") {
        report_pipeline_statistics(&device);
    }
    result
}

/// Compilation statistics use anonymous ordinals and are published only after the device drains.
fn report_pipeline_statistics(device: &rt::Device) {
    let stats = device.take_pipeline_statistics();
    eprintln!(
        "READY_PIPELINE_STATS active={} support={} created={} queried={} executable_records={} empty={} failed={} omitted={} unrecognized={} heavy_uncaptured={} fallback_creates={} invalid_local_memory={}",
        u64::from(stats.active), stats.support, stats.created, stats.queried, stats.samples.len(), stats.empty,
        stats.failed, stats.omitted, stats.unrecognized, stats.heavy_uncaptured, stats.fallback_creates, stats.invalid_local_memory,
    );
    let at = profile::now();
    profile::record(82, at, at, 0, u64::from(stats.active), stats.queried, stats.samples.len() as u64);
    profile::record(82, at, at, 1, stats.empty, stats.failed, stats.omitted);
    profile::record(82, at, at, 2, stats.unrecognized, stats.heavy_uncaptured, stats.fallback_creates);
    profile::record(82, at, at, 3, stats.created, stats.support, 0);
    profile::record(82, at, at, 4, stats.invalid_local_memory, 0, 0);
    for sample in stats.samples {
        let key = (sample.class << 32) | sample.executable;
        profile::record(83, at, at, sample.pipeline, key, sample.stages, sample.subgroup_size);
        profile::record(85, at, at, sample.pipeline, key, sample.isa_status, sample.isa_instructions);
        for (kind, value) in sample.statistics {
            profile::record(84, at, at, sample.pipeline, key, kind, value);
        }
    }
}

/// # Safety
/// Caller holds Ready's loader and the acquired backend (including its ICD resolver) throughout.
/// The fixed-width PCI tuple and live callbacks are supplied by the C++ owner client.
/// The client keeps its output context and native libraries alive until this call returns.
#[no_mangle]
pub unsafe extern "C" fn ready_native_metal_run(
    loader: *const c_char,
    driver: vk::PFN_vkGetInstanceProcAddr,
    vendor: u32,
    device: u32,
    address: *const [u32; 4],
    reply: i32,
    diagnostic: bool,
    callbacks: *const output::Callbacks,
) -> i32 {
    if loader.is_null() || address.is_null() || callbacks.is_null() {
        return 64;
    }
    let path = Path::new(OsStr::from_bytes(
        unsafe { CStr::from_ptr(loader) }.to_bytes(),
    ));
    let card = Card {
        vendor,
        device,
        pci: unsafe { *address },
    };
    let instance = match unsafe { rt::Instance::with_drivers(Some(path), &[], &[driver]) } {
        Ok(v) => v,
        Err(e) => {
            eprintln!("READY_NATIVE_METAL instance: {e}");
            return 1;
        }
    };
    profile::start();
    let result = run(&instance, card, reply, diagnostic, unsafe { *callbacks });
    if !instance.wait_until_devices_torn_down(Duration::from_secs(30)) {
        // Never unload live driver functions. Exit this isolated client. The
        // service owns the lifetime of the client and reclaims it on exit.
        eprintln!("READY_NATIVE_METAL teardown timeout");
        std::process::exit(2);
    }
    profile::finish();
    if let Err(e) = result {
        eprintln!("READY_NATIVE_METAL refused: {e}");
        1
    } else {
        0
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_driver() {
        let amd = Card {
            vendor: 0x1002,
            device: 0x687f,
            pci: [0; 4],
        };
        let rtx = Card {
            vendor: 0x10de,
            device: 0x1e07,
            pci: [0; 4],
        };
        assert!(amd.accepts(vk::DriverId::MESA_RADV));
        assert!(rtx.accepts(vk::DriverId::NVIDIA_PROPRIETARY));
        assert!(!amd.accepts(vk::DriverId::NVIDIA_PROPRIETARY));
        assert!(!rtx.accepts(vk::DriverId::MESA_RADV));
        assert!(!rtx.accepts(vk::DriverId::GOOGLE_SWIFTSHADER));
    }
}

# Native Vulkan uploads over external PCIe

Ready can move large, dedicated upload sources out of the system DMA window.
The Darwin Wine presentation layer and the per-process Linux Wine renderer use
the same [implementation](../Engine/Host/DirectVulkan/ReadyVulkanUploads.cpp).
Windows applications keep their usual Vulkan entry points. Ready neither installs
a layer in the game's directory nor changes the driver's DMA limit.

| Workload | Upload path | Disable in a fresh launch |
| --- | --- | --- |
| Native Vulkan | Transfer-source buffers described below | `READY_VK_UPLOADS=0` on the host |
| Direct3D 8–11 | [DXVK dynamic inputs](../Engine/Windows/DXVK.md) | `DXVK_CONFIG=dxvk.enableDynamicBufferUploads=False` in the game |
| Direct3D 12 | [vkd3d-proton UPLOAD heaps](BUILD_READY_STACK.md#direct3d-12-uploads-on-external-cards) | `VKD3D_CONFIG=no_upload_staging` in the game |

The native path excludes the DXVK and vkd3d engine names to avoid staging the
translators' own transfer rings. Descriptor uploads have separate controls.
The [resident GLCache](BUSY_DISK.md) applies only to NVIDIA.

## Selection

The default covers discrete NVIDIA proprietary and AMD RADV drivers with Vulkan
1.2 or newer. A Vulkan 1.1 application can use the timeline semaphore extension.
The device needs a spare transfer-capable queue and compatible, separate
device-local and coherent host memory types. A protected or multi-device request,
a custom allocation callback, or an incompatible feature chain keeps the ordinary
path. If the extended device request fails, Ready retries the original request
unless the driver reported device loss.

A candidate must be a nonsparse buffer with only `TRANSFER_SRC` usage, between
4 and 512 MiB. Ready advertises a [preference for dedicated memory](https://docs.vulkan.org/refpages/latest/refpages/source/VkMemoryDedicatedRequirements.html)
when the allocator asks. Applications may ignore it. A promotion requires a
[dedicated allocation](https://docs.vulkan.org/refpages/latest/refpages/source/VkMemoryDedicatedAllocateInfo.html)
naming that buffer, a compatible system memory type, and support for an ordinary
binding of the private destination. The source becomes active only after a
successful bind. The caller can abandon an allocation and bind a different one.

Suballocated blocks, readback and storage buffers, device-address buffers,
external or shared allocations and mixed usage stay on the original path.
A shader write or an alias of the memory could otherwise make a CPU copy stale.
Both application queries return the same memory types. By default Ready hides
CPU access to the external card's BAR when separate coherent system RAM exists.
`READY_HIDE_BAR_MEMORY=0` restores the driver's properties.

## Data flow and limits

1. Ready allocates device-local memory for the public buffer and binds a private
   transfer destination to that same memory. The public buffer keeps its original
   usage and sharing mode. The game maps ordinary CPU pages, which retain their
   contents across unmap and remap for the allocation's lifetime.
2. Recording a buffer copy or a buffer-to-image copy records byte ranges. Both
   copy APIs, their KHR aliases and secondary command buffers are covered.
   Image footprints use the pinned Vulkan-Headers block dimensions, row stride,
   depth and array layers. Unknown formats or extension-defined footprints use a
   conservative range. Large padded layouts bound the number of row records.
3. At queue submission Ready merges the ranges and compares the CPU bytes with
   the last submitted values. It includes writes made after command recording.
   Unchanged data can be read from VRAM again. If another queue could still read
   adjacent bytes, only bytes that actually changed are written.
4. A private queue uploads the changes through up to eight 1 MiB coherent slots.
   A timeline value protects each slot until the copy completes. A later batch
   can reuse a slot without waiting for a full frame. An application queue waits
   for the relevant writes before its transfers and signals when its reads are
   complete. Ready keeps the original submit arrays, synchronization chains and
   fence. A later host signal or signal on another queue refreshes outstanding
   reads before releasing the consumer. See [Vulkan synchronization](https://docs.vulkan.org/spec/latest/chapters/synchronization.html).

The [policy](../Engine/Host/DirectVulkan/ReadyVulkanUploadPolicy.hpp) caps private
storage at 1 GiB per device and a quarter of the target heap. When the application
enables `VK_EXT_memory_budget`, Ready checks the reported headroom as well.
Reservation or setup failures before promotion keep the requested driver
allocation. Driver errors after binding propagate to the caller. A failed
submission can be retried without losing pending data.

Linux processes with shared coherent pages need no guest copy. For a staged
mapping, including a WoW64 child, Ready reads only the referenced bytes through
the checked guest memory service. It also checks outstanding reads before host
signals and cross-queue publication. An explicit unmap preserves the entire
mapped range for future copies and remaps. The driver never receives a guest
pointer. Set `READY_VK_GUEST_RANGES=0` on the host for the full guest mirror
with the same VRAM policy. `READY_LINUX_UPLOAD` counts staged source reads
at submission and signal time. It excludes mapping setup and unmap.

The cost is extra CPU comparisons, a second CPU view holding previously submitted
bytes, command recording and a local VRAM write. CPU pages are committed on
demand and can reach twice the promoted size. A first read of a large buffer
still sends the data over the link. The 8 MiB limit applies to this staging
ring, excluding other allocations, command buffers, other devices and clients.
There is no promised frame-rate improvement.

## Build and verification

Follow the [complete build](BUILD_READY_STACK.md#the-complete-app) and
[Linux Wine recipe](../Engine/LinuxWine/README.md#reproduce-locally). Rebuild
the display module as well as the resident host. Rebuild the guest Vulkan
library and prefix helper for the WoW64 and Linux graphics changes. Package all matching inputs.

From the repository root, with the same build variables and a local SwiftShader
ICD that implements external memory file descriptors, run the CPU checks.

```sh
python3 -B Scripts/test_game_port.py --engine-build "$OUT" --qt "$QT" \
  --icd "$SWIFTSHADER_ICD" --work "$WORK"
python3 -B Engine/Wine/tests/test_wow64_vulkan.py \
  --wine-build "$WINE_BUILD" --vulkan "$OUT/vulkan"
python3 -B Engine/LinuxWine/test_prefix_graphics.py \
  --app "$APP" --mingw "$MINGW" --work "$WORK"
```

`WINE_BUILD` is the active revision directory under `$WORK/wine/revisions`.
The [software adapter](../Engine/Host/DirectVulkan/tests/upload-icd.hpp)
uses real SwiftShader objects and copies behind simulated queue and memory
topologies. It exercises both proc-address paths, including the actual
Darwin presentation layer. The [Linux Wine/FEX fixture](../Engine/LinuxWine/test_vulkan_uploads.py)
runs the two PE architectures on that CPU device. Use its `--whole-maps` option
to compare the full guest mirror with range reads. The tests cover abandoned bindings, rejected allocation,
submission retry, partial writes, late host/queue signals and a ring wrap.
The presentation tests use a shared file to keep the simulated panel's image
alive across device teardown. The application and driver retain separate
mappings. A real external card is required to measure DMA use and timing.

Build the same [readback probe](../Engine/Host/DirectVulkan/tests/vulkan-uploads.cpp)
for Windows. These programs load `vulkan-1.dll` directly.

```sh
for cpu in i686 x86_64; do
  "$MINGW/bin/$cpu-w64-mingw32-clang++" -std=c++17 -O2 -static \
    -I"$OUT/vulkan/include" Engine/Host/DirectVulkan/tests/vulkan-uploads.cpp \
    -o "$WORK/native-$cpu.exe"
done
```

Run the program in each Wine backend with a writable output filename as the
first argument. Add `--pressure` to hold six additional 32 MiB sources while
reading only 4 KiB from each per submission. The test uses no surface, store
or game assets. Expect `PASS Vulkan native 50546424 bytes` or
`PASS Vulkan native 52119288 bytes` under pressure. Repeat with
`READY_VK_UPLOADS=0` and compare the results. Use the same Windows binary
and a fresh process for each configuration.

Set `READY_VK_UPLOAD_TRACE=1` on the host to log queue reservation, individual
promotions and a per-device summary. The final `READY_VK_UPLOAD` line reports
peak promoted bytes, ring bytes, source bytes examined, bytes actually queued,
internal batches, slot or signal waits and application submissions using the
path. For the DMA peak, compare `RK_SERVICE_DMA program=… peak=…` for the
rendering process in each run. Its byte count includes the driver's other
allocations. The cumulative owner peak also includes other clients. Neither
counter measures total Thunderbolt traffic.

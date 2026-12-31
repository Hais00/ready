# DXVK dynamic input buffers in Ready

Ready builds [DXVK 3.2.1](https://github.com/doitsujin/dxvk/tree/83247ae03db742faee609d31619a86dcdbfe0a3e)
with the ordered changes in [source.json](source.json). The
[dynamic buffer patch](patches/dxvk-dynamic-buffer-uploads.patch) follows the descriptor
heap, descriptor reuse, host allocation cache and shader cache patches. The
[Windows recipe](build.py) applies the same source to ARM64EC for Darwin Wine, x86-64
for Linux Wine and the optional Darwin translation path, and i686 for 32-bit games
in both Wines. It installs the upstream zlib license and the revision and patch hashes
in each build's DXVK directory.

## Activation and rollback

The default requires a discrete NVIDIA proprietary or AMD RADV device with private
device-local memory and coherent system memory on a heap of at most 2 GiB. If Vulkan
advertises any CPU-visible device-local type the optimization stays off. It needs no
CPU access to BAR memory. The heap size is a selection criterion. The platform's
separate DMA limit is still 2,047 MiB and the service can impose a smaller budget.

Set `DXVK_CONFIG=dxvk.enableDynamicBufferUploads=False` in a fresh game process for
the previous path. In an existing `DXVK_CONFIG`, separate options with a semicolon.
The switch leaves descriptor uploads and shader caching alone. With
`DXVK_LOG_LEVEL=info`, `Dynamic buffer uploads to private VRAM enabled` reports a
compatible device. `Streaming dynamic buffers to private VRAM` confirms that a copy
was actually queued. Workloads using only small constants can show the first line
alone.

## What moves

- D3D10 uses the D3D11 buffer implementation. On the immediate context a dynamic
  [WRITE_DISCARD](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_map)
  still returns DXVK's normal mapped slice. Only `Unmap` publishes that generation,
  so a flush during the map cannot copy unfinished bytes. Vertex, index, constant,
  shader input and indirect argument buffers are eligible. Full `UpdateSubresource`
  replacements of mapped default constant buffers use the same path. Constants
  smaller than 256 bytes stay direct to avoid extra work on tiny per-draw updates.
- The command thread renames the backing allocation once, so descriptors, vertex
  and index bindings, indirect dispatch and copies all see the same GPU address.
  The command list keeps source and destination alive even if the game immediately
  drops the resource. Once the GPU completes, DXVK can recycle the immediate
  context's mapped source even when the game retains the buffer. A recorded
  deferred list owns its data for replay and obtains a fresh destination each time.
- `WRITE_NO_OVERWRITE` supplies no modified byte range. On the first preserving
  immediate map, DXVK switches that buffer back to direct updates. While recording
  it can clone the current CPU bytes into a fresh slice. After submission or a GPU
  write it can require a one-time readback. A nonblocking map can report
  `DXGI_ERROR_WAS_STILL_DRAWING`. Subsequent appends avoid full-buffer copies.
- D3D8 forwards buffer locks to D3D9. Dynamic write-only buffers in the default pool
  start a generation on [DISCARD](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dlock).
  The last unlock publishes the declared range. Forward, disjoint NOOVERWRITE
  appends copy only new bytes. A gap fill, overlap, nested lock or
  `ProcessVertices` output restores direct backing when needed. The CPU mapping
  remains available for further locks. The existing user-pointer draw ring also
  uploads the vertices and indices it actually filled. Managed buffers, software-only
  vertex processing and games that ignore lock ranges retain their normal lock path.
- [Staging and CPU-readable D3D11 resources](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_usage),
  shared or imported resources, UAVs, render targets, stream output and textures
  retain DXVK's existing handling. Readback copies read the current generation.

DXVK groups up to 256 regions per buffer pair in the submission's first transfer
command buffer. A dedicated transfer queue signals the graphics queue before any
consumer. On a shared queue the transfer barrier covers subsequent reads and
writes, including indirect fetch and readback. This works independently of the
descriptor binding model.

The optimization accepts buffers up to 4 MiB. Each command list allows up to
32,768 copies and 16 MiB, charging a new destination's full rounded allocation
even for a short D3D9 lock. Across contexts the limit for live private slices
is the smaller of 256 MiB and one sixteenth of the selected heap. DXVK also checks its normal heap
budget. Unsupported usages, exhausted allowances and failed private allocations
keep the mapped data as the backing store. There is no second mapped upload ring.
The allocator can retain free chunks for reuse, so DMA peaks also depend on how
many resources are created together, how long lists remain in flight and whether
the game retains deferred lists.

## Reproducing the checks

After building the Windows libraries as in the
[stack guide](../../Docs/BUILD_READY_STACK.md), run from the Ready repository root.
Use the work directory that contains `llvm-mingw` and `windows`.

```sh
TREE="$WORK/windows/dxvk-v3.2.1"
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$TREE/src/dxvk" -I"$TREE/include/vulkan/include" \
  Engine/Windows/tests/dxvk_dynamic_policy.cpp -o "$WORK/dynamic-policy"
"$WORK/dynamic-policy"
for cpu in x86_64 i686; do
  compiler="$WORK/llvm-mingw/bin/$cpu-w64-mingw32-clang++"
  "$compiler" -std=c++17 -O2 -static Engine/Windows/tests/dxvk_dynamic.cpp \
    -ld3d11 -ld3dcompiler_47 -ldxguid -o "$WORK/dynamic-$cpu.exe"
  "$compiler" -std=c++17 -O2 -static Engine/Windows/tests/dxvk_dynamic9.cpp \
    -luser32 -o "$WORK/dynamic9-$cpu.exe"
  "$compiler" -std=c++17 -O2 -static -DTEST_D3D8 Engine/Windows/tests/dxvk_dynamic9.cpp \
    -luser32 -o "$WORK/dynamic8-$cpu.exe"
done
```

The policy check uses the real patched header and pinned Vulkan declarations without
opening a device. For the other probes run one executable at a time in the selected
Wine with matching DXVK libraries, once with defaults and once with the rollback
switch. Each takes an optional output file as its first argument. The D3D8 and
D3D9 probes defer surface creation and check 256 off-screen tile colours.

The D3D11 probe also exercises DXVK's D3D10 map wrapper. It tests a flush while
mapped, partial writes, a GPU update before a preserving map, list replay, 2,049
queued renames and an indirect compute dispatch reading a 1 MiB typed buffer.
Its median includes upload, dispatch, readback and comparison. It is a synthetic
measurement of that workload. Pass `OUTPUT --pressure` to hold 48 separate 4 MiB
buffers across submissions, compare them again and append after retirement.
Compare `RK_SERVICE_DMA program=… peak=…` for the same guest process in both runs.
The owner's aggregate peak can include unrelated work.

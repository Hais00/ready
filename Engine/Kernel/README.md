# In-process kernel

Ready drives external GPUs with stock Linux drivers that run inside its own process. The kernel is
the [Linux Kernel Library](https://github.com/lkl/linux) built as a macOS arm64 static library:

- core: the Darwin LKL fork `HuanchuanTech/lkl@c4d0895` (Linux 6.12), with an MMU and 64 KiB pages;
- graphics stack from Linux 7.3.8: DRM core, GPU scheduler, TTM, amdgpu, dma-buf;
- `ready-lkl.patch`: Darwin and graphics integration (below)
- `drm-hotplug.patch`: the Ready host notification counter in Linux 7.3.8
  `drivers/gpu/drm/drm_client_event.c` (GPL-2.0 or MIT, Noralf Trønnes).
  The pinned source URL and SHA-256 are in `source.json`. The build also
  applies this patch to previously prepared kernel trees. Rebuild the
  kernel before linking the display backend.

- `export-reserve.patch`: a part of RAM whose pages the host may map into another process
  (GPL-2.0). It is off unless the host installs `lkl_export_renew` and the command line has
  `lkl_export=SIZE`. `build.py` applies it to prepared trees, like the hotplug patch.
- `client-mm.patch` (GPL-2.0), on top of the two above, also applied to prepared trees:
  - the address space of one client process (`asm/client_mm.h`, `arch/lkl/mm/client_mm.c`): a
    task leaves the shared mm for an empty one whose user pages the host never maps. A cleared PTE
    keeps its page in custody and calls the host, and `unmap_mapping_pages()` waits, sleeping and
    for at most 250 ms, until the client has dropped its view (`LKL_SYSCALL_CLIENT_*`). Used for
    CUDA's managed memory in a client of the owner (Docs/SHARED_LKL.md);
  - managed allocations from one scope's reserve, whoever asks (`LKL_EXPORT_MANAGED`,
    `lkl_export_enter`, a cap per scope), for `Engine/NVIDIA/patches/0002-nvidia-uvm-client-scope.patch`;
  - user pages that Linux maps read-only are read-only on the host too (`mmap_pages_for_ptes`), so
    a write faults into Linux (copy-on-write, `page_mkwrite`, nvidia-uvm's read duplicates). The
    kernel's own writes to user memory take that fault in Linux first (`asm/uaccess.h`,
    `lkl_user_write_prepare`).

- `host-barriers.patch` (GPL-2.0), one new header, also applied to prepared trees: real `mb()`, `rmb()`,
  `wmb()`, `dma_*()` and `smp_*()` on an arm64 host. Without an `asm/barrier.h` of its own LKL took the compiler
  barriers of `asm-generic`, so nothing kept a doorbell behind the ring entries it announces, in the
  kernel and in the NVIDIA modules built against its headers. Rebuild both.

`source.json` pins both archives. `files-lkl.txt` and `files-linux.txt` say which file comes from
which archive (about 15,600 and 2,300), so the tree holds only what the build needs.

## Build

```sh
python3 Engine/Kernel/build.py --sources DIR --work DIR --output DIR
```

It downloads and verifies the archives, assembles the tree (`tools/prepare.py`), runs an in-tree
Kbuild ELF build for aarch64 (which also yields the `Module.symvers` the NVIDIA modules link
against), exports the object list (`tools/lkl/darwin/export-profile.py`) and recompiles it as
`lkl/liblkl.a` for macOS (`tools/lkl/darwin/build.py`). Needs Xcode, Homebrew `llvm@19`, `lld`
and GNU `make` (`gmake`). `host-include/` provides `elf.h` (from musl, MIT) and `byteswap.h` for
the kernel's host tools on macOS.

## What the patch changes

| Area | Files |
| --- | --- |
| LKL MMU with 64 KiB pages, host mappings, threads and timers | `arch/lkl/*`, `tools/lkl/lib/*`, `tools/lkl/darwin/*` |
| Loadable modules (the NVIDIA modules are loaded as ELF objects) | `arch/lkl/kernel/module.c`, `kernel/module/*`, `scripts/mod/modpost.c` |
| PCI devices from OpenPCI: BAR mapping, resources, VPD | `arch/lkl/drivers/pci.c`, `drivers/pci/*` |
| Linux 7.3.8 graphics stack on the 6.12 core: helpers it expects | `include/linux/*`, `mm/*` (`mm/drm73_backport.c`), `fs/sysfs/*`, `drivers/base/*`, `kernel/ksysfs.c`, `lib/bitmap-str.c` |
| Kernel tracepoints in the Mach-O build | `include/trace/trace_events.h`, `tools/lkl/darwin/boot_glue.S` |
| amdgpu: the device is handed over without a platform reset, as to a guest (one line) | `drivers/gpu/drm/amd/amdgpu/amdgpu_virt.h` |
| GPU diagnostics (`gpudbg.*` parameters; off unless set) | `arch/lkl/kernel/gpudbg.c` |
| Kconfig for the drivers that are left out | `drivers/gpu/drm/{bridge,panel}/Kconfig`, `drivers/video/Kconfig` |

The amdgpu, DRM and dma-buf sources are otherwise unchanged from Linux 7.3.8.

## Updating the patch

Work in an assembled tree, then regenerate the lists and the patch from it:

```sh
python3 Engine/Kernel/tools/export_source.py TREE LKL_ARCHIVE LINUX_ARCHIVE Engine/Kernel
```

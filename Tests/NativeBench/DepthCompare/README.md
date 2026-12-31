<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Depth-array compare regression

Use a Metal2Vulkan CLI built from the same revision and patches as Ready, including the sampler diagnostics and depth-array comparison fix. Pass the CLI executable and the upstream `crates/metal2vulkan-validation/profiles` directory. Requires Xcode with the Metal toolchain, Python 3 and SPIRV-Tools on PATH.

```sh
python3 check.py "$SCRATCH" "$CLI" "$PROFILES"
python3 check.py "$SCRATCH" "$CLI" "$PROFILES" --apple
```

The first command runs offline. The optional Apple check creates one queue on the built-in Apple GPU only. Both commands work in fresh directories under the supplied scratch root. The input consists entirely of the adjacent synthetic MSL sources.

The test changes just the constant integer operand following the sampler in the two calls to `air.sample_compare_depth_2d_array.f32` generated from that source. It assembles the variants with Apple's tools and checks both compute (explicit LOD) and fragment (implicit LOD) translations for AMD 780M RADV, NVIDIA Pascal and RTX 50 profiles. Words 0 and 1 must yield identical SPIR-V, including an arrayed depth image and Dref comparison. Each output must pass Vulkan 1.3 validation. Word 2 must be refused. Non-comparison sampling, non-array depth comparisons, gathers and gradient samples retain the original behavior for both 0 and 2.

On Apple the two comparison variants run against a known depth pattern, three array layers, two mip levels, three depth formats, all eight comparison functions and nearest/linear filters. A second run includes depth references outside [0,1]. For nearest-filtered Depth32Float the CPU checks the reference comparison directly. Every pair of output values must be finite and equal.

On an M4 these two runs tested 1,646,592 pairs, including 270,336 CPU reference checks, with zero differences. This is specific to the tested AIR comparison operation and operand layout. It does not establish a general meaning for this integer or measure performance on AMD or NVIDIA hardware.

# Reflex timing in Ready

For a swapchain managed by Ready, the application calls
[`vkLatencySleepNV`](https://docs.vulkan.org/refpages/latest/refpages/source/vkLatencySleepNV.html)
and waits on the requested timeline semaphore before simulating the next frame.
Ready copies the signal parameters and returns immediately. A serial worker per
swapchain waits for the predicted deadline and signals the semaphore. This lets
a caller such as VKD3D release the lock that it also uses for Present markers.
The worker runs independently of the presentation queue, which reports GPU
completion and can wake the predictor early.

Each swapchain drains its requests on destruction. The device also tracks
pending work so that shutdown of a resident title cannot leave a signal queued
against a retired device.

## Calculation

Ready estimates the GPU time of queued work and the time from the simulation
marker to the first render-submit marker. A GPU completion can change the
estimate while the caller waits. The Darwin wait uses a one-shot timer and
a user event, both armed before releasing the predictor mutex. If the event
queue cannot be set up, the condition variable remains available.

When the application enables Reflex, the default predictor compensates for
the reduction in timer lateness by up to 1 ms (at most 1/16 of a GPU frame).
It spreads half of a predicted overrun beyond the preceding frame estimate,
up to 1/8 of that estimate. Variation in GPU work above 1/24 of the estimated
frame time increases the lead by twice that excess, up to 15% of a frame or
3.5 ms, whichever is smaller. A single extreme sample contributes at most
half the previous estimate to the rolling absolute deviation. These are
heuristics. The application’s minimum interval still applies.

Use the engine environment for comparisons.

- `READY_REFLEX=0` disables the predictive delay. The application can still
  send markers and request a minimum interval.
- `READY_REFLEX_MARGIN_US` sets a fixed margin in microseconds. The default
  base margin is 5,000 µs. An explicit setting bypasses the automatic deadline
  corrections above. Leave the experimental `READY_REFLEX_ADAPTIVE` unset for
  fixed-margin comparisons.
- `READY_LATENCY=5` reports medians and 90th percentiles over five seconds.
  `READY_LATENCY_FRAMES=0:120` adds per-frame markers for two minutes. The
  `sleep0` and `sleep1` fields measure the predictive wait leading to the
  frame's simulation, in host uptime microseconds. Zero means unavailable.
  The subsequent semaphore operation and the application's own wait can add
  time before `sim0`.
- `READY_GPUTIME=1` enables per-submission GPU instrumentation. It adds
  timestamp commands and completion events. A completed result is consumed
  only after the submitting call returned and its event was signaled.
  Keep these captures separate from ordinary performance runs.

## Local check

From the repository root on macOS, compile the standalone deadline and
notification test. No Vulkan device or running application is required.

```sh
dir=Engine/Host/DirectVulkan
xcrun clang -O2 -Wall -Wextra -Werror -std=c11 -I"$dir" \
  "$dir/tests/frame-wait.c" -o "$TMPDIR/ready-frame-wait"
"$TMPDIR/ready-frame-wait"
```

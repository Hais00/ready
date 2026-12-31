# GPU tuning (Impostazioni › Prestazioni)

Ready can tune the external GPU held by its GPU service or the in-process engine.
Profiles control fans (automatic, fixed value or curve), clocks and voltage, power and
temperature limits, and the board's LEDs. Each game uses its own profile or the default one.

Open **Impostazioni → Prestazioni** to create, duplicate,
rename or delete profiles and choose the default. In the game overlay
(Ctrl+Maiusc+Spazio), open **Prestazioni → Dettagli → Performance** to change the running
game's profile. Selecting a profile there also assigns it to that game.

**Rinomina** opens an editor inside the same panel on the Mac and on the
external display. Choose **Conferma** or press Return to save a nonempty name.
Choose **Annulla** or press Escape to discard the draft. Changing profiles or
renaming the same profile elsewhere invalidates an open draft.

Edits reach the active profile when a slider is released. The shared owner
uses the default profile in the library, switches to the game's profile for a
title on that card and returns to the default profile on exit. Normal release
of the card restores the driver defaults and the original LED state.

## What each vendor allows

Only the stock driver's own interfaces are used.

| | NVIDIA (NVML, in the engine process) | AMD (amdgpu sysfs/hwmon) |
|---|---|---|
| Fans | `nvmlDeviceSetFanSpeed_v2` per fan, `SetDefaultFanSpeed_v2` back to automatic | `pwm1_enable=1` + `pwm1`, `pwm1_enable=2` back to automatic |
| Fan curve | run by the engine once a second (3 °C hysteresis on the way down) | same |
| Clocks | core and memory offsets of P0 (`nvmlDeviceSetClockOffsets`, older `Set{Gpc,Mem}ClkVfOffset`), core ceiling (`SetGpuLockedClocks`) | OverDrive table `pp_od_clk_voltage` (`s`/`m` level MHz mV, `c` commit, `r` restore) |
| Freq/volt curve | Linux NVML has no per-point editing: offset moves the whole curve, the ceiling flattens its top (undervolt) | per point: every core and memory DPM level, MHz and mV, within `OD_RANGE` |
| Power limit | `nvmlDeviceSetPowerManagementLimit`, within the VBIOS constraints | `power1_cap`, within `power1_cap_min/max` |
| Temperature limit | acoustic target (`NVML_TEMPERATURE_THRESHOLD_ACOUSTIC_CURR`) where the board has one | not writable on amdgpu: the editor says so |
| LEDs | board's controller on the GPU's I2C bus (see below) | same |

The editor shows only what the card reports: the engine publishes the card's
capabilities and ranges at start; Ready keeps the last ones per card so profiles
can be edited between sessions.

AMD OverDrive: amdgpu exposes the table only when it boots with the OverDrive
feature bit (`amdgpu.ppfeaturemask` bit 0x4000). At boot the service reserves
this feature if the default profile or a profile assigned to a game enables
the curve. Clock points apply only while that profile is active. The first
enable can have no points until amdgpu reports them. Reopen Ready to restart
a shared owner after enabling the feature. A title with its own owner needs
only a game restart. Custom kernel command lines remain authoritative.

### Safety

- During play and with active tuning, from ten degrees under the emergency point
  (NVIDIA slowdown − 3 °C, AMD edge critical − 3 °C, 85 °C when unknown) the fan
  speed ramps up to 100 %. In automatic mode the firmware keeps control until
  that point is reached.
- Values are clamped to the ranges the driver reports.
- The first request of a session clears anything a crashed session left.
- The emergency release (device about to be reset) does not touch the card.

### LEDs

Boards are recognised by PCI ids (vendor, device, subsystem) in a table
(`Engine/Backend/src/ready_gpu_led.c`); each entry names its controller
protocol and I2C address. Nothing is written to a board not in the table, and
the controllers' save-to-flash registers are never written: changes last until
the card loses power, and the state found at start is restored at the end.

| Board | Controller | Bus |
|---|---|---|
| MSI GeForce RTX 2080 Ti Gaming X Trio (10de:1e07 1462:3715) | MSI Mystic Light v1, 0x68 | "NVIDIA i2c adapter 1" |
| Sapphire Radeon RX Vega 56/64 Nitro+ (1002:687f 1da2:e37f) | Sapphire Nitro Glow v1, 0x55 | "AMDGPU DM i2c OEM bus" (present only if the VBIOS declares it) |

The kernel needs `CONFIG_I2C_CHARDEV` (enabled in `Engine/Kernel/kernel.config`).

## The channel

Three text blocks in the GPU owner's telemetry file (`ReadyTelemetry.h`, version 4)
each have a sequence lock.

- `tuning` (Ready → engine): the whole wanted state as `key=value` lines. A key
  left out means the card's default.
- `capabilities` (engine → Ready): what the card allows.
- `status` (engine → Ready): the outcome of the request it answers
  (`key=ok detail` / `key=error detail`; `amd.overdrive=error restart`).

Ready writes the initial request before starting the driver, then sends a
complete request whenever the active profile changes. An answer to an older
sequence cannot become the current profile's status. In a shared library
the service owns a private file for its entire life. A private title owner
uses that title's file. The GPU client never needs to open the service file.

### Request keys

| Key | Value |
|---|---|
| `library.idle` | 1 for an untuned library with firmware fan control. The sampler still checks for a new request. An active game's thermal guard is independent of the HUD. |
| `fan.mode` | `auto` (default), `fixed`, `curve` |
| `fan.percent` | 0–100, with `fixed` |
| `fan.curve` | `temp:percent,...` (°C:%), with `curve` |
| `power.percent` | percent of the default power limit |
| `temperature.limit` | °C (NVIDIA acoustic target) |
| `clock.core_offset`, `clock.memory_offset` | MHz (NVIDIA) |
| `clock.core_max` | MHz, 0 = no ceiling (NVIDIA) |
| `amd.overdrive` | 1 to edit the AMD table |
| `amd.sclk`, `amd.mclk` | `level:MHz:mV;...` |
| `led.mode` | `default` (leave the board), `off`, `static`, `breathing`, `cycle` |
| `led.color` | `RRGGBB` |
| `led.brightness` | 0–100 |
| `led.speed` | 0 slow, 1 medium, 2 fast |
| `latency.mode` | `on` or `ultra`: enables low latency through the presentation layer when the game starts (the launcher sets `READY_LOW_LATENCY`; present layer, `ll_frame`). |

### Capability keys

`vendor`, `fan.count`, `fan.control`, `fan.min`, `fan.max`, `fan.emergency`,
`temperature.slowdown`, `temperature.shutdown`, `temperature.control`,
`temperature.default/min/max`, `power.control`, `power.default/min/max` (W),
`clock.offset`, `clock.core_offset.min/max`, `clock.memory_offset.min/max`,
`clock.core_max.control/min/max`, `curve` (`offset`, `points`, `restart`, `none`),
`amd.overdrive`, `amd.sclk`, `amd.mclk`, `amd.sclk.range`, `amd.mclk.range`,
`amd.voltage.range`, `led`, `led.name`, `led.modes`, `led.brightness`,
`led.speed`, `led.reason`.

## Tests

- `ready --performance-overlay-preview DIR` also exercises the channel both ways
  and renders `tuning-nvidia.png` and `tuning-amd.png`.
- The engine logic (`ready_gpu_tuning.c`, `ready_gpu_led.c`) has a host test
  with fake NVML, sysfs and SMBus (`Engine/Backend/tests/gpu_tuning_test.c`): curve and hysteresis, the safety floor, every
  setter and the restore, the OverDrive commands, the LED registers.

On the RTX 2080 Ti the shared owner reported the stock limits, accepted the
default requests and reported restore at release. The physical effects of
non-default fan, clock, voltage and LED settings still need hardware tests.

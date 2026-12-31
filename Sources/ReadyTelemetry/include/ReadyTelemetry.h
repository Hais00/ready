/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#ifndef READY_TELEMETRY_H
#define READY_TELEMETRY_H

/*
 * Live performance data shared between the engine and Ready. A long-lived
 * GPU service gets a separate mapping for the GPU and tuning blocks. A
 * title with a private driver may keep all the blocks in one file.
 *
 * Ready passes READY_TELEMETRY_FILE at driver boot. The two writers are
 *   - the external-GPU backend (ReadyGPUOwner.dylib or ReadyGPU.dylib) publishes the card's own
 *     sensors, read through the stock driver (NVML on NVIDIA, amdgpu sysfs
 *     and hwmon on AMD), about once a second;
 *   - the presentation layer (ReadyVulkanPresent.dylib) records the time of
 *     every vkQueuePresentKHR the game makes.
 * Ready reads both without locks: the GPU block is a sequence lock (odd while
 * it is written), the frame ring is indexed by a monotonically growing count.
 *
 * Times are CLOCK_UPTIME_RAW nanoseconds, the same clock in every process.
 *
 * Card tuning goes through three text blocks of "key=value" lines, each a
 * sequence lock: Ready writes the settings it wants (the whole state: a key
 * left out means the card's default), the engine answers with what the card
 * and its firmware allow and with the outcome of the last request. Keys are
 * described in Docs/GPU_TUNING.md.
 *
 * The presentation layer also describes how frames reach Ready's window
 * (PyroWave stream, framebuffer copy or the card's monitor) and records, for
 * every frame it shows there, how long encoding, decoding and presenting took
 * (Docs/PERFORMANCE_OVERLAY.md). Ready sets the PyroWave bitrate through
 * stream_requested_mbps, live.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t mbps;
    uint32_t chroma;
} ReadyStreamPreset;

/* Zero rate selects Auto. Choose the closest short-side class and scale
 * the reference rate by actual coded pixels. Valid for either orientation. */
static inline ReadyStreamPreset ready_stream_preset(uint32_t width, uint32_t height,
                                                     uint32_t requested, uint32_t chroma)
{
    if (requested) return (ReadyStreamPreset){requested, chroma == 420 ? 420u : 444u};
    if (!width || !height || width > 16384 || height > 16384)
        return (ReadyStreamPreset){2000, 444};
    const uint32_t side = width < height ? width : height;
    const uint32_t base = side < 900 ? 225 : side < 1260 ? 500 : side < 1800 ? 900 : 2000;
    const uint32_t pixels = side < 900 ? 1280 * 720 : side < 1260 ? 1920 * 1080 :
                            side < 1800 ? 2560 * 1440 : 3840 * 2160;
    const uint32_t rate = (uint32_t)(((uint64_t)width * height * base + pixels / 2) / pixels);
    return (ReadyStreamPreset){rate ? rate : 1, side < 1260 ? 420u : 444u};
}

#define READY_TELEMETRY_ENVIRONMENT "READY_TELEMETRY_FILE"
#define READY_TELEMETRY_MAGIC 0x314d4c54u /* "TLM1" */
#define READY_TELEMETRY_VERSION 4u
#define READY_TELEMETRY_FRAME_SLOTS 8192u
#define READY_TELEMETRY_STREAM_SLOTS 4096u
#define READY_TELEMETRY_GPU_SLOTS 64u
#define READY_TELEMETRY_FANS 4u
#define READY_TELEMETRY_TEXT 4096u

/* GPU sensors. A slot that the card or its driver does not report is NaN. */
typedef enum {
    READY_GPU_CORE_CLOCK_MHZ = 0,
    READY_GPU_CORE_CLOCK_MAX_MHZ = 1,
    READY_GPU_MEMORY_CLOCK_MHZ = 2,
    READY_GPU_MEMORY_CLOCK_MAX_MHZ = 3,
    READY_GPU_SHADER_CLOCK_MHZ = 4,
    READY_GPU_LOAD_PERCENT = 5,
    READY_GPU_MEMORY_CONTROLLER_PERCENT = 6,
    READY_GPU_TEMPERATURE_C = 7,          /* core (NVIDIA) or edge (AMD) */
    READY_GPU_HOTSPOT_C = 8,              /* junction */
    READY_GPU_MEMORY_TEMPERATURE_C = 9,
    READY_GPU_POWER_W = 10,
    READY_GPU_POWER_LIMIT_W = 11,
    READY_GPU_CORE_VOLTAGE_MV = 12,
    READY_GPU_FAN_COUNT = 13,
    READY_GPU_FAN_RPM = 14,               /* 14..17: one per fan */
    READY_GPU_FAN_PERCENT = 18,           /* 18..21: one per fan */
    READY_GPU_VRAM_USED_MIB = 22,
    READY_GPU_VRAM_TOTAL_MIB = 23,
    READY_GPU_VISIBLE_VRAM_USED_MIB = 24,
    READY_GPU_GTT_USED_MIB = 25,
    READY_GPU_BAR1_USED_MIB = 26,
    READY_GPU_BAR1_TOTAL_MIB = 27,
    READY_GPU_PCIE_GENERATION = 28,
    READY_GPU_PCIE_WIDTH = 29,
    READY_GPU_PCIE_RX_MIB_S = 30,         /* host -> GPU */
    READY_GPU_PCIE_TX_MIB_S = 31,         /* GPU -> host */
    READY_GPU_PERFORMANCE_STATE = 32,     /* NVIDIA P-state (0 fastest) */
    READY_GPU_CLOCK_LIMIT_REASONS = 33,   /* NVIDIA clocks-event reason bits */
    READY_GPU_SLOWDOWN_C = 34,            /* temperature where the card slows down */
    READY_GPU_SHUTDOWN_C = 35,
    READY_GPU_SHADER_CLOCK_MAX_MHZ = 36,
    READY_GPU_VIDEO_CLOCK_MHZ = 37,
    READY_GPU_VIDEO_CLOCK_MAX_MHZ = 38,
    READY_GPU_ENCODER_PERCENT = 39,
    READY_GPU_DECODER_PERCENT = 40,
    READY_GPU_PCIE_GENERATION_MAX = 41,
    READY_GPU_PCIE_WIDTH_MAX = 42,
    READY_GPU_GTT_TOTAL_MIB = 43,
    READY_GPU_VISIBLE_VRAM_TOTAL_MIB = 44,
    READY_GPU_ENERGY_J = 45,
    READY_GPU_FAN_TARGET_PERCENT = 46,    /* 46..49 */
    READY_GPU_MEMORY_LIMIT_C = 50,
    READY_GPU_CORE_LIMIT_C = 51,
    READY_GPU_PCIE_REPLAYS = 52,
    READY_GPU_VRAM_RESERVED_MIB = 53,
    READY_GPU_FAN_TARGET_RPM = 54,
    READY_GPU_POWER_INSTANT_W = 55,
    READY_GPU_SENSOR_COUNT = 56
} ReadyGPUSensor;

/* V4 allocated 64 doubles and used the first 36. Keep every public
 * offset, including all three frame rings. The final eight words carry
 * versioned discovery data, independent of the tuning protocol. The
 * request is a separate single-writer atomic, outside the GPU seqlock.
 * Older clients ignore this tail. Older producers leave the tag unset. */
#define READY_GPU_CATALOG_V1 0x5244594750550001ULL
#define READY_GPU_REQUEST_V1 0xa500000000000000ULL
#define READY_GPU_ALL ((UINT64_C(1) << READY_GPU_SENSOR_COUNT) - 1)
typedef struct {
    double values[READY_GPU_SENSOR_COUNT];
    uint64_t schema;
    uint64_t supported;   /* A successful driver result, including zero. */
    uint64_t retry;       /* Failed temporarily. Never interpret as zero. */
    uint64_t valid;       /* Values currently available in this generation. */
    uint64_t queries;     /* Read operations during this title, excluding scan. */
    uint64_t scan_ns;
    uint64_t reserved;
    uint64_t request;     /* Ready -> engine. Tag | exact raw sensor mask. */
} ReadyTelemetryGPUBlock;

#if defined(__cplusplus)
static_assert(sizeof(ReadyTelemetryGPUBlock) == READY_TELEMETRY_GPU_SLOTS * sizeof(double), "GPU ABI");
#else
_Static_assert(sizeof(ReadyTelemetryGPUBlock) == READY_TELEMETRY_GPU_SLOTS * sizeof(double), "GPU ABI");
#endif

/* How the game's frames reach Ready's window. */
typedef enum {
    READY_STREAM_NONE = 0,
    READY_STREAM_PYROWAVE = 1,       /* encoded on the external GPU, decoded on the Mac */
    READY_STREAM_FRAMEBUFFER = 2,    /* raw pixels copied to the Mac */
    READY_STREAM_DISPLAY = 3,        /* the card's own monitor output: nothing streamed */
    READY_STREAM_APPLE = 4           /* native Apple Metal presentation */
} ReadyStreamTransport;

/* The stream's settings, as the presentation layer applies them. */
typedef struct {
    uint32_t transport;              /* ReadyStreamTransport */
    uint32_t chroma;                 /* 444 or 420 (PyroWave), 0 otherwise */
    uint32_t source_width, source_height;   /* the game's images */
    uint32_t output_width, output_height;   /* what is encoded and shown */
    double refresh_hz;               /* the window's screen */
    double target_mbps;              /* PyroWave rate control, 0 otherwise */
    uint64_t budget_bytes;           /* PyroWave bytes per frame */
} ReadyTelemetryStreamInfo;

/* One frame shown in Ready's window. Durations in microseconds, 0 = unknown. */
typedef struct {
    uint64_t shown_ns;               /* Metal presentation time or observed direct flip completion */
    uint32_t latency_us;             /* the game's vkQueuePresentKHR -> shown */
    uint32_t gpu_us;                 /* present submit -> the GPU finished it (game work, then encode or copy) */
    uint32_t encode_us;              /* PyroWave encode on the external GPU (timestamps) */
    uint32_t decode_us;              /* bitstream copy and Metal decode on the Mac */
    uint32_t display_us;             /* blit and present into the window */
    uint32_t bytes;                  /* PyroWave bitstream (0: framebuffer copy) */
} ReadyTelemetryStreamFrame;

/* Elapsed GPU time between consecutive graphics queue markers. Host time
 * labels the frame that issued the newer marker, not its later readback. */
typedef struct {
    uint64_t host_ns, duration_ns;
} ReadyTelemetryGPUFrame;

/* The shared file. Fields are written only by the engine. */
typedef struct ReadyTelemetryShared {
    uint32_t magic, version, size, gpu_slots;
    uint64_t created_ns;
    uint32_t game_pid_hint;
    uint32_t sensor_mode; /* formerly reserved: 0 full, 1 off, 2 staggered basic */

    /* GPU block: sequence lock, odd while written. */
    uint64_t gpu_sequence;
    uint64_t gpu_updated_ns;
    uint32_t gpu_vendor, gpu_device;
    uint32_t gpu_writer_pid, gpu_frame_enabled;
    char gpu_driver[32];
    union {
        double gpu[READY_TELEMETRY_GPU_SLOTS];
        ReadyTelemetryGPUBlock gpu_block;
    };

    /* Frames: frame n was presented at frame_ns[n % READY_TELEMETRY_FRAME_SLOTS]. */
    uint32_t frame_writer_pid, metal_unshown;
    uint64_t frame_count;
    uint64_t frame_ns[READY_TELEMETRY_FRAME_SLOTS];

    /* Tuning: written by Ready (requested), by the engine (capabilities, status). */
    uint64_t tuning_sequence;
    char tuning[READY_TELEMETRY_TEXT];
    uint64_t capability_sequence;
    char capabilities[READY_TELEMETRY_TEXT];
    uint64_t status_sequence;
    uint64_t status_request;           /* tuning_sequence the status answers */
    char status[READY_TELEMETRY_TEXT];

    /* Stream to Ready's window. Ready writes stream_requested_mbps (0: the
     * engine's default) at any time; it applies from the next frame. */
    uint32_t stream_requested_mbps;
    /* Formerly reserved. Zero = legacy bitrate. Otherwise publish a
     * consistent bitrate/chroma selection in one atomic word. */
    uint32_t stream_policy;
    uint64_t stream_sequence;          /* sequence lock of stream_info */
    ReadyTelemetryStreamInfo stream_info;
    uint64_t stream_count;
    ReadyTelemetryStreamFrame stream[READY_TELEMETRY_STREAM_SLOTS];
    uint64_t gpu_frame_count;
    ReadyTelemetryGPUFrame gpu_frames[READY_TELEMETRY_FRAME_SLOTS];
} ReadyTelemetryShared;

/* A consistent copy of the GPU block. */
typedef struct {
    uint64_t updated_ns;
    uint32_t vendor, device;
    char driver[32];
    union {
        double sensor[READY_TELEMETRY_GPU_SLOTS];
        ReadyTelemetryGPUBlock block;
    };
} ReadyTelemetryGPU;

/* --- Writers (engine) ---------------------------------------------------- */

/* The session's shared block, or NULL when Ready did not ask for telemetry.
 * Maps the file on first use; every caller in the process may call it. */
ReadyTelemetryShared *ready_telemetry_shared(void);
ReadyTelemetryShared *ready_telemetry_writer_open(const char *path);
void ready_telemetry_writer_close(ReadyTelemetryShared *mapping);

static inline void ready_telemetry_gpu_begin(ReadyTelemetryShared *t)
{
    __atomic_add_fetch(&t->gpu_sequence, 1, __ATOMIC_ACQ_REL);
}

static inline void ready_telemetry_gpu_end(ReadyTelemetryShared *t, uint64_t now_ns)
{
    t->gpu_updated_ns = now_ns;
    __atomic_add_fetch(&t->gpu_sequence, 1, __ATOMIC_RELEASE);
}

/* Records one vkQueuePresentKHR. The first presenting process owns the
 * ring; another takes over only after the owner stopped presenting. */
void ready_telemetry_record_frame(ReadyTelemetryShared *t, uint64_t now_ns);

/* Copies the requested tuning into OUT when it changed since *SEEN (0 at
 * first) and returns true; *SEEN becomes the request's sequence. */
bool ready_telemetry_take_tuning(ReadyTelemetryShared *t, uint64_t *seen, char *out, size_t size);
/* Publishes what the card allows, and the outcome of request REQUEST. */
void ready_telemetry_publish_capabilities(ReadyTelemetryShared *t, const char *text);
void ready_telemetry_publish_status(ReadyTelemetryShared *t, uint64_t request, const char *text);

/* Stream: the settings in use, one record per frame shown (only from the
 * process that owns the frame ring), and the bitrate Ready asks for. */
void ready_telemetry_publish_stream_info(ReadyTelemetryShared *t, const ReadyTelemetryStreamInfo *info);
void ready_telemetry_record_stream(ReadyTelemetryShared *t, const ReadyTelemetryStreamFrame *frame);
uint32_t ready_telemetry_requested_mbps(ReadyTelemetryShared *t);

/* --- Readers (Ready) ----------------------------------------------------- */

typedef struct ReadyTelemetryReader ReadyTelemetryReader;

/* Creates (or resets) the file at PATH, sized and initialised. */
bool ready_telemetry_create(const char *path);
/* Maps an initialised file for telemetry and control; NULL until the file is valid. */
ReadyTelemetryReader *ready_telemetry_reader_open(const char *path);
/* Private read-only mapping for measurement. Only use read operations and reader_close. */
ReadyTelemetryReader *ready_telemetry_observer_open(const char *path);
uint32_t ready_telemetry_frame_writer(ReadyTelemetryReader *reader);
void ready_telemetry_reader_close(ReadyTelemetryReader *reader);
/* Copies the GPU block; false when no GPU data has been published yet. */
bool ready_telemetry_read_gpu(ReadyTelemetryReader *reader, ReadyTelemetryGPU *gpu);
/* Frames presented so far (total, may exceed the ring). */
uint64_t ready_telemetry_frame_count(ReadyTelemetryReader *reader);
/* Copies the present times of frames from *FIRST on that are still in the
 * ring into OUT, oldest first, and returns how many were copied. *FIRST
 * becomes the next frame to read; frames already overwritten are skipped
 * (the caller sees the gap as *FIRST jumping by more than the count). */
size_t ready_telemetry_read_frames(ReadyTelemetryReader *reader, uint64_t *first, uint64_t *out, size_t capacity);
/* Replaces the requested tuning (the whole state); returns its sequence. */
uint64_t ready_telemetry_set_tuning(ReadyTelemetryReader *reader, const char *text);
/* Copies the capabilities / the last status; 0 when nothing was published yet. */
uint64_t ready_telemetry_read_capabilities(ReadyTelemetryReader *reader, char *out, size_t size);
uint64_t ready_telemetry_read_status(ReadyTelemetryReader *reader, uint64_t *request, char *out, size_t size);
/* Stream settings in use; false before the first stream swapchain. */
bool ready_telemetry_read_stream_info(ReadyTelemetryReader *reader, ReadyTelemetryStreamInfo *info);
/* Frames shown in Ready's window so far (total, may exceed the ring). */
/* metal_unshown stores 1 + the number of zero presentation callbacks.
 * Zero means no Metal callback yet or an unsupported output. */
uint32_t ready_telemetry_metal_status(ReadyTelemetryReader *reader);
void ready_telemetry_metal_result(ReadyTelemetryShared *t, const ReadyTelemetryStreamFrame *frame);
void ready_telemetry_kms_flip(void *context, uint64_t start, uint64_t complete);
uint64_t ready_telemetry_stream_count(ReadyTelemetryReader *reader);
/* Like ready_telemetry_read_frames, for the stream records. */
size_t ready_telemetry_read_stream(ReadyTelemetryReader *reader, uint64_t *first, ReadyTelemetryStreamFrame *out, size_t capacity);
/* The PyroWave bitrate to use (0: the engine's default). */
void ready_telemetry_set_requested_mbps(ReadyTelemetryReader *reader, uint32_t mbps);
void ready_telemetry_record_gpu_frame(ReadyTelemetryShared *t, uint64_t host_ns, uint64_t duration_ns);
void ready_telemetry_enable_gpu_clock(ReadyTelemetryReader *reader, bool enabled);
uint64_t ready_telemetry_gpu_frame_count(ReadyTelemetryReader *reader);
size_t ready_telemetry_read_gpu_frames(ReadyTelemetryReader *reader, uint64_t *first, ReadyTelemetryGPUFrame *out, size_t capacity);
void ready_telemetry_set_sensor_mode(ReadyTelemetryReader *reader, uint32_t mode);
void ready_telemetry_request_sensors(ReadyTelemetryReader *reader, uint64_t mask);
void ready_telemetry_set_stream_policy(ReadyTelemetryReader *reader, uint32_t mbps, uint32_t chroma);

#ifdef __cplusplus
}
#endif

#endif

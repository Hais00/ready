/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_METRICS_H
#define READY_METRICS_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Operating modes for ReadyMetrics */
typedef enum {
    READY_METRICS_MODE_DISABLED    = 0, /* All collection and HUD disabled; zero instrumentation */
    READY_METRICS_MODE_PASSIVE     = 1, /* Lightweight timestamps and counters from existing paths */
    READY_METRICS_MODE_HUD         = 2, /* Passive collection + on-frame HUD display */
    READY_METRICS_MODE_DIAGNOSTICS = 3  /* Passive + in-depth GPU timer queries and diagnostics */
} ReadyMetricsMode;

/* Quality indicator for each individual metric */
typedef enum {
    READY_METRICS_QUALITY_UNAVAILABLE = 0, /* Metric source missing, invalid or unverified */
    READY_METRICS_QUALITY_PARTIAL     = 1, /* Partially observed (e.g. single buffer, commit batch) */
    READY_METRICS_QUALITY_SAMPLED     = 2, /* Sampled at periodic intervals (e.g. process CPU/RSS) */
    READY_METRICS_QUALITY_COMPLETE    = 3  /* Exact, comprehensive observation */
} ReadyMetricsQuality;

/* Event types recorded in the bounded lock-free ring */
typedef enum {
    READY_METRICS_EVENT_NONE             = 0,
    READY_METRICS_EVENT_PRESENTED        = 1, /* On-glass presentation callback (presentedTime) */
    READY_METRICS_EVENT_PRESENT_CALL     = 2, /* Present/swap API call invocation */
    READY_METRICS_EVENT_GPU_WORK         = 3, /* GPU command buffer or commit batch completion */
    READY_METRICS_EVENT_DISCONTINUITY    = 4  /* Focus change, Space switch, pause, occlusion */
} ReadyMetricsEventType;

/* Bounded ring buffer sample structure */
typedef struct {
    uint64_t sequence;
    uint32_t eventType;
    uint32_t flags;             /* Bit 0: complete frame, Bit 1: partial */
    double presentedTimeSeconds;/* Metal presentedTime (seconds) */
    uint64_t hostTimestampNs;   /* CLOCK_MONOTONIC_RAW timestamp */
    uint64_t cpuDurationNs;     /* CPU time spent in present/swap call */
    double gpuStartSeconds;     /* GPU start timestamp (seconds) */
    double gpuEndSeconds;       /* GPU end timestamp (seconds) */
} ReadyMetricsSample;

/* Statistical summary for a metric */
typedef struct {
    double value;               /* Primary scalar value (e.g. FPS or average) */
    double min;
    double max;
    double avg;
    double p50;                 /* Exact 50th percentile (median) in window */
    double p95;                 /* Exact 95th percentile in window */
    double p99;                 /* Exact 99th percentile in window */
    double low1PercentFPS;      /* Exact 1% low FPS = 1000.0 / mean(slowest 1% frametimes) */
    uint32_t samples;           /* Number of samples in statistical window */
    ReadyMetricsQuality quality;
    char origin[48];            /* Data source description */
    char unit[24];              /* Measurement unit ("fps", "ms", "ns", "bytes", "percent") */
    char reason[80];            /* Explanation if quality is unavailable or partial */
} ReadyMetricSummary;

/* Snapshot of all aggregated metrics published at 1-2 Hz */
typedef struct {
    uint64_t snapshotSequence;
    double timestamp;           /* Monotonic timestamp of snapshot */
    ReadyMetricsMode mode;
    double windowSeconds;
    uint64_t samplesLost;       /* Number of dropped samples due to ring saturation */
    uint64_t discontinuities;   /* Number of resets from focus/pause/occlusion */

    /* Core metrics */
    ReadyMetricSummary observedFPS;         /* Actually observed on-glass presentation rate */
    ReadyMetricSummary requestRate;         /* Swap / present API call rate */
    ReadyMetricSummary frameIntervals;      /* Frametimes (intervals between presentations) */
    ReadyMetricSummary interceptedApiCpu;   /* CPU duration of present / swap calls */
    ReadyMetricSummary gpuDuration;         /* GPU time of completed buffers / batches */
    ReadyMetricSummary processCpu;          /* Process CPU utilization percentage */
    ReadyMetricSummary processMemoryRss;    /* Resident set size (bytes) */
    ReadyMetricSummary hudCpuCost;          /* CPU overhead of HUD encoding */

    /* Hardware sensors - clearly distinguished when unavailable */
    ReadyMetricSummary gpuUtilization;      /* Unavailable on Apple Silicon without privileged helper */
    ReadyMetricSummary gpuTemperature;      /* Unavailable */
    ReadyMetricSummary gpuPowerWatts;       /* Unavailable */
    ReadyMetricSummary gpuClockMhz;         /* Unavailable */

    bool hudSupported;
    bool hudVisible;
} ReadyMetricsSnapshot;

/* Public API */
void ReadyMetricsInit(void);
void ReadyMetricsSetMode(ReadyMetricsMode mode);
ReadyMetricsMode ReadyMetricsGetMode(void);

/* Recording functions called on game / worker threads (minimal CPU overhead, zero allocations) */
void ReadyMetricsRecordPresented(double presentedTimeSeconds, uint64_t callCpuDurationNs);
void ReadyMetricsRecordSwap(uint64_t cpuDurationNs);
void ReadyMetricsRecordPresentCall(uint64_t cpuDurationNs);
void ReadyMetricsRecordGpuWork(double startSeconds, double endSeconds, bool isCompleteFrame);
void ReadyMetricsRecordDiscontinuity(const char *reason);
void ReadyMetricsRecordHudCost(uint64_t cpuDurationNs);

/* Snapshot and inspection */
void ReadyMetricsGetSnapshot(ReadyMetricsSnapshot *outSnapshot);
char *ReadyMetricsCopySnapshotJSON(void); /* Free returned pointer with free() */
void ReadyMetricsReset(void);
void ReadyMetricsShutdown(void);

/* Session recording to file (asynchronous / low-overhead periodic structured JSONL) */
bool ReadyMetricsStartRecording(const char *filePath);
void ReadyMetricsStopRecording(void);
bool ReadyMetricsIsRecording(void);

/* HUD rasterized pixel access for direct rendering (OpenGL, Metal, Software) */
const uint8_t *ReadyMetricsGetHudPixels(void);
size_t ReadyMetricsGetHudWidth(void);
size_t ReadyMetricsGetHudHeight(void);

#ifdef __cplusplus
}
#endif

#endif /* READY_METRICS_H */

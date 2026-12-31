/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef READY_METRICS_INC
#define READY_METRICS_INC

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <mach/mach_time.h>
#include <mach/task.h>
#include <mach/task_info.h>
#include <mach/mach_init.h>
#include <libproc.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#import "ReadyMetrics.h"

#define READY_METRICS_RING_CAPACITY 512
#define READY_METRICS_MAX_WINDOW_SAMPLES 512
#define READY_METRICS_MAX_GPU_INTERVALS 64

#define READY_METRICS_HUD_WIDTH  384
#define READY_METRICS_HUD_HEIGHT 64

#define RM_RGBA(r, g, b, a) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | ((uint32_t)(r)))
#define RM_COLOR_TRANSPARENT 0x00000000
#define RM_COLOR_BG          RM_RGBA(13, 17, 24, 230)
#define RM_COLOR_BORDER      RM_RGBA(255, 255, 255, 38)
#define RM_COLOR_WHITE       RM_RGBA(248, 250, 252, 255)
#define RM_COLOR_MUTED       RM_RGBA(148, 163, 184, 255)
#define RM_COLOR_CYAN        RM_RGBA(56, 189, 248, 255)
#define RM_COLOR_GREEN       RM_RGBA(52, 211, 153, 255)
#define RM_COLOR_YELLOW      RM_RGBA(251, 191, 36, 255)
#define RM_COLOR_RED         RM_RGBA(248, 113, 113, 255)
#define RM_COLOR_ORANGE      RM_RGBA(251, 146, 60, 255)
#define RM_COLOR_PURPLE      RM_RGBA(192, 132, 252, 255)

/* Embedded 8x14 ASCII bitmap font for ASCII 32..126 (95 characters).
 * Stored as 14 rows per glyph, 1 byte per row, MSB on the left. */
static const uint8_t rmFont8x14[95][14] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ' ' */
    {0x00,0x00,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0x18,0x18,0x00,0x00}, /* '!' */
    {0x00,0x66,0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* '"' */
    {0x00,0x00,0x24,0x24,0x7E,0x24,0x24,0x7E,0x24,0x24,0x00,0x00,0x00,0x00}, /* '#' */
    {0x00,0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00,0x00,0x00,0x00,0x00,0x00}, /* '$' */
    {0x00,0x00,0x62,0x66,0x0C,0x18,0x30,0x60,0x66,0x46,0x00,0x00,0x00,0x00}, /* '%' */
    {0x00,0x00,0x38,0x6C,0x68,0x74,0x6E,0x66,0x3B,0x00,0x00,0x00,0x00,0x00}, /* '&' */
    {0x00,0x18,0x18,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* ''' */
    {0x00,0x0C,0x18,0x30,0x30,0x30,0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, /* '(' */
    {0x00,0x30,0x18,0x0C,0x0C,0x0C,0x0C,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, /* ')' */
    {0x00,0x00,0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00,0x00,0x00,0x00,0x00}, /* '*' */
    {0x00,0x00,0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00}, /* '+' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x08,0x10,0x00,0x00}, /* ',' */
    {0x00,0x00,0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* '-' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00}, /* '.' */
    {0x00,0x02,0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00,0x00,0x00,0x00,0x00}, /* '/' */
    {0x00,0x3C,0x66,0x6E,0x76,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '0' */
    {0x00,0x18,0x38,0x18,0x18,0x18,0x18,0x18,0x7E,0x00,0x00,0x00,0x00,0x00}, /* '1' */
    {0x00,0x3C,0x66,0x06,0x0C,0x18,0x30,0x60,0x7E,0x00,0x00,0x00,0x00,0x00}, /* '2' */
    {0x00,0x3C,0x66,0x06,0x1C,0x06,0x06,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '3' */
    {0x00,0x0C,0x1C,0x2C,0x4C,0x7E,0x0C,0x0C,0x1E,0x00,0x00,0x00,0x00,0x00}, /* '4' */
    {0x00,0x7E,0x60,0x7C,0x06,0x06,0x06,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '5' */
    {0x00,0x1C,0x30,0x60,0x7C,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '6' */
    {0x00,0x7E,0x06,0x0C,0x18,0x30,0x30,0x30,0x30,0x00,0x00,0x00,0x00,0x00}, /* '7' */
    {0x00,0x3C,0x66,0x66,0x3C,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '8' */
    {0x00,0x3C,0x66,0x66,0x66,0x3E,0x06,0x0C,0x38,0x00,0x00,0x00,0x00,0x00}, /* '9' */
    {0x00,0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00,0x00,0x00,0x00,0x00,0x00}, /* ':' */
    {0x00,0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x08,0x10,0x00,0x00,0x00,0x00}, /* ';' */
    {0x00,0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00,0x00,0x00,0x00,0x00,0x00}, /* '<' */
    {0x00,0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* '=' */
    {0x00,0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00,0x00,0x00,0x00,0x00,0x00}, /* '>' */
    {0x00,0x3C,0x66,0x06,0x0C,0x18,0x18,0x00,0x18,0x00,0x00,0x00,0x00,0x00}, /* '?' */
    {0x00,0x3C,0x66,0x6E,0x7A,0x7A,0x7A,0x60,0x3E,0x00,0x00,0x00,0x00,0x00}, /* '@' */
    {0x00,0x18,0x3C,0x66,0x66,0x7E,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'A' */
    {0x00,0x7C,0x66,0x66,0x7C,0x66,0x66,0x66,0x7C,0x00,0x00,0x00,0x00,0x00}, /* 'B' */
    {0x00,0x3C,0x66,0x60,0x60,0x60,0x60,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'C' */
    {0x00,0x78,0x6C,0x66,0x66,0x66,0x66,0x6C,0x78,0x00,0x00,0x00,0x00,0x00}, /* 'D' */
    {0x00,0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x7E,0x00,0x00,0x00,0x00,0x00}, /* 'E' */
    {0x00,0x7E,0x60,0x60,0x7C,0x60,0x60,0x60,0x60,0x00,0x00,0x00,0x00,0x00}, /* 'F' */
    {0x00,0x3C,0x66,0x60,0x60,0x6E,0x66,0x66,0x3E,0x00,0x00,0x00,0x00,0x00}, /* 'G' */
    {0x00,0x66,0x66,0x66,0x7E,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'H' */
    {0x00,0x3C,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'I' */
    {0x00,0x0E,0x06,0x06,0x06,0x06,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'J' */
    {0x00,0x66,0x6C,0x78,0x70,0x78,0x6C,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'K' */
    {0x00,0x60,0x60,0x60,0x60,0x60,0x60,0x60,0x7E,0x00,0x00,0x00,0x00,0x00}, /* 'L' */
    {0x00,0x63,0x77,0x7F,0x6B,0x63,0x63,0x63,0x63,0x00,0x00,0x00,0x00,0x00}, /* 'M' */
    {0x00,0x66,0x76,0x7E,0x7E,0x6E,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'N' */
    {0x00,0x3C,0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'O' */
    {0x00,0x7C,0x66,0x66,0x7C,0x60,0x60,0x60,0x60,0x00,0x00,0x00,0x00,0x00}, /* 'P' */
    {0x00,0x3C,0x66,0x66,0x66,0x66,0x6E,0x3C,0x0E,0x00,0x00,0x00,0x00,0x00}, /* 'Q' */
    {0x00,0x7C,0x66,0x66,0x7C,0x78,0x6C,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'R' */
    {0x00,0x3C,0x66,0x60,0x3C,0x06,0x06,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'S' */
    {0x00,0x7E,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,0x00}, /* 'T' */
    {0x00,0x66,0x66,0x66,0x66,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'U' */
    {0x00,0x66,0x66,0x66,0x66,0x66,0x3C,0x3C,0x18,0x00,0x00,0x00,0x00,0x00}, /* 'V' */
    {0x00,0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x63,0x00,0x00,0x00,0x00,0x00}, /* 'W' */
    {0x00,0x66,0x66,0x3C,0x18,0x18,0x3C,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'X' */
    {0x00,0x66,0x66,0x66,0x3C,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,0x00}, /* 'Y' */
    {0x00,0x7E,0x06,0x0C,0x18,0x30,0x60,0x60,0x7E,0x00,0x00,0x00,0x00,0x00}, /* 'Z' */
    {0x00,0x3C,0x30,0x30,0x30,0x30,0x30,0x30,0x3C,0x00,0x00,0x00,0x00,0x00}, /* '[' */
    {0x00,0x80,0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00,0x00,0x00,0x00,0x00}, /* '\' */
    {0x00,0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00,0x00,0x00,0x00,0x00}, /* ']' */
    {0x00,0x18,0x3C,0x66,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* '^' */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x7E,0x00}, /* '_' */
    {0x00,0x18,0x18,0x0C,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* '`' */
    {0x00,0x00,0x00,0x3C,0x06,0x3E,0x66,0x66,0x3E,0x00,0x00,0x00,0x00,0x00}, /* 'a' */
    {0x00,0x60,0x60,0x7C,0x66,0x66,0x66,0x66,0x7C,0x00,0x00,0x00,0x00,0x00}, /* 'b' */
    {0x00,0x00,0x00,0x3C,0x66,0x60,0x60,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'c' */
    {0x00,0x06,0x06,0x3E,0x66,0x66,0x66,0x66,0x3E,0x00,0x00,0x00,0x00,0x00}, /* 'd' */
    {0x00,0x00,0x00,0x3C,0x66,0x7E,0x60,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'e' */
    {0x00,0x1C,0x30,0x7C,0x30,0x30,0x30,0x30,0x30,0x00,0x00,0x00,0x00,0x00}, /* 'f' */
    {0x00,0x00,0x00,0x3E,0x66,0x66,0x66,0x3E,0x06,0x3C,0x00,0x00,0x00,0x00}, /* 'g' */
    {0x00,0x60,0x60,0x7C,0x66,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'h' */
    {0x00,0x18,0x00,0x38,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'i' */
    {0x00,0x0C,0x00,0x1C,0x0C,0x0C,0x0C,0x0C,0x6C,0x38,0x00,0x00,0x00,0x00}, /* 'j' */
    {0x00,0x60,0x60,0x66,0x6C,0x78,0x6C,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'k' */
    {0x00,0x38,0x18,0x18,0x18,0x18,0x18,0x18,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'l' */
    {0x00,0x00,0x00,0x76,0x7F,0x6B,0x6B,0x6B,0x6B,0x00,0x00,0x00,0x00,0x00}, /* 'm' */
    {0x00,0x00,0x00,0x7C,0x66,0x66,0x66,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'n' */
    {0x00,0x00,0x00,0x3C,0x66,0x66,0x66,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'o' */
    {0x00,0x00,0x00,0x7C,0x66,0x66,0x66,0x7C,0x60,0x60,0x00,0x00,0x00,0x00}, /* 'p' */
    {0x00,0x00,0x00,0x3E,0x66,0x66,0x66,0x3E,0x06,0x06,0x00,0x00,0x00,0x00}, /* 'q' */
    {0x00,0x00,0x00,0x5C,0x66,0x60,0x60,0x60,0x60,0x00,0x00,0x00,0x00,0x00}, /* 'r' */
    {0x00,0x00,0x00,0x3E,0x60,0x3C,0x06,0x66,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 's' */
    {0x00,0x10,0x30,0x7E,0x30,0x30,0x30,0x30,0x1C,0x00,0x00,0x00,0x00,0x00}, /* 't' */
    {0x00,0x00,0x00,0x66,0x66,0x66,0x66,0x66,0x3E,0x00,0x00,0x00,0x00,0x00}, /* 'u' */
    {0x00,0x00,0x00,0x66,0x66,0x66,0x66,0x3C,0x18,0x00,0x00,0x00,0x00,0x00}, /* 'v' */
    {0x00,0x00,0x00,0x63,0x6B,0x6B,0x7F,0x36,0x36,0x00,0x00,0x00,0x00,0x00}, /* 'w' */
    {0x00,0x00,0x00,0x66,0x3C,0x18,0x3C,0x66,0x66,0x00,0x00,0x00,0x00,0x00}, /* 'x' */
    {0x00,0x00,0x00,0x66,0x66,0x66,0x3E,0x06,0x3C,0x00,0x00,0x00,0x00,0x00}, /* 'y' */
    {0x00,0x00,0x00,0x7E,0x0C,0x18,0x30,0x60,0x7E,0x00,0x00,0x00,0x00,0x00}, /* 'z' */
    {0x00,0x0E,0x18,0x18,0x30,0x18,0x18,0x18,0x0E,0x00,0x00,0x00,0x00,0x00}, /* '{' */
    {0x00,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00,0x00,0x00,0x00,0x00}, /* '|' */
    {0x00,0x70,0x18,0x18,0x0C,0x18,0x18,0x18,0x70,0x00,0x00,0x00,0x00,0x00}, /* '}' */
    {0x00,0x3B,0x6E,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}  /* '~' */
};

/* Lock-free / fair-lock bounded ring state */
typedef struct {
    ReadyMetricsSample entries[READY_METRICS_RING_CAPACITY];
    _Atomic uint64_t head;
    _Atomic uint64_t tail;
    _Atomic uint64_t dropped;
    os_unfair_lock lock;
} ReadyMetricsRing;

/* Global state for the ReadyMetrics engine */
typedef struct {
    _Atomic int mode; /* ReadyMetricsMode */
    bool initialized;
    bool workerRunning;
    pthread_t workerThread;
    ReadyMetricsRing ring;

    /* Discontinuity tracking */
    _Atomic uint64_t discontinuities;
    _Atomic bool pendingReset;

    /* Previous presentation tracking */
    os_unfair_lock presentLock;
    double lastPresentedTime;
    uint64_t lastPresentedHostNs;

    /* Process CPU calculation state */
    uint64_t lastProcCpuNs;
    uint64_t lastProcWallNs;

    /* Output file descriptor / file */
    int outputFD;
    char outputPath[PATH_MAX];

    /* Structured session recording */
    int recordingFD;
    char recordingPath[PATH_MAX];
    _Atomic bool isRecording;
    uint64_t recordingStartNs;
    uint64_t recordedSampleCount;
    uint64_t recordedTotalFrames;
    double recordedFrametimeSumMs;
    double recordedFrametimeMinMs;
    double recordedFrametimeMaxMs;
    os_unfair_lock recordingLock;

    /* Latest published snapshot */
    os_unfair_lock snapshotLock;
    ReadyMetricsSnapshot currentSnapshot;
    char *cachedJSON;

    /* HUD rendering state */
    bool hudSupported;
    _Atomic uint64_t hudCpuDurationNs;
    os_unfair_lock hudTextLock;
    char hudTextBuffer[128];
    uint32_t hudWidth;
    uint32_t hudHeight;
    uint8_t *hudPixels; /* RGBA 32bpp */
    id<MTLDevice> hudDevice;
    id<MTLRenderPipelineState> hudPipeline;
    id<MTLTexture> hudTexture;
    id<MTLBuffer> hudVertexBuffer;
} ReadyMetricsContext;

static ReadyMetricsContext rmCtx;
static pthread_once_t rmOnce = PTHREAD_ONCE_INIT;

/* Monotonic time helper in nanoseconds */
static inline uint64_t rmNowNs(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

static inline const char *rmQualityStr(ReadyMetricsQuality q) {
    switch (q) {
        case READY_METRICS_QUALITY_COMPLETE: return "complete";
        case READY_METRICS_QUALITY_PARTIAL: return "partial";
        case READY_METRICS_QUALITY_SAMPLED: return "sampled";
        default: return "unavailable";
    }
}

static inline double rmNowSeconds(void) {
    return (double)rmNowNs() / 1000000000.0;
}

/* Compare function for qsort of doubles */
static int rmCompareDoubles(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

static void rmDrawChar(char ch, size_t x, size_t y, uint32_t color) {
    if (ch < 32 || ch > 126) ch = '?';
    const uint8_t *glyph = rmFont8x14[(uint8_t)ch - 32];
    size_t w = rmCtx.hudWidth;
    size_t h = rmCtx.hudHeight;
    uint32_t *pixels = (uint32_t *)rmCtx.hudPixels;
    if (!pixels) return;

    for (size_t row = 0; row < 14; row++) {
        uint8_t bits = glyph[row];
        size_t py = y + row;
        if (py >= h) break;
        for (size_t col = 0; col < 8; col++) {
            if (bits & (0x80 >> col)) {
                size_t px = x + col;
                if (px < w) {
                    pixels[py * w + px] = color;
                }
            }
        }
    }
}

static void rmDrawString(const char *str, size_t x, size_t y, uint32_t color) {
    if (!str) return;
    size_t len = strlen(str);
    for (size_t i = 0; i < len; i++) {
        rmDrawChar(str[i], x + i * 8, y, color);
    }
}

static void rmDrawRoundedBackdrop(size_t w, size_t h, uint32_t cornerRadius, uint32_t bgColor, uint32_t borderColor, uint32_t accentColor) {
    uint32_t *pixels = (uint32_t *)rmCtx.hudPixels;
    if (!pixels) return;
    int r = (int)cornerRadius;
    int iw = (int)w;
    int ih = (int)h;

    for (int y = 0; y < ih; y++) {
        for (int x = 0; x < iw; x++) {
            int dx = 0, dy = 0;
            if (x < r) dx = r - x;
            else if (x >= iw - r) dx = x - (iw - r - 1);
            if (y < r) dy = r - y;
            else if (y >= ih - r) dy = y - (ih - r - 1);

            if (dx > 0 && dy > 0 && (dx * dx + dy * dy) > (r * r)) {
                pixels[y * iw + x] = RM_COLOR_TRANSPARENT;
                continue;
            }

            // Left vertical status accent bar
            if (x >= 3 && x <= 6 && y >= 4 && y < ih - 4) {
                pixels[y * iw + x] = accentColor;
                continue;
            }

            // Outer border
            bool isBorder = (x == 0 || x == iw - 1 || y == 0 || y == ih - 1 ||
                            (dx > 0 && dy > 0 && (dx * dx + dy * dy) >= (r - 1) * (r - 1)));
            if (isBorder) {
                pixels[y * iw + x] = borderColor;
            } else {
                pixels[y * iw + x] = bgColor;
            }
        }
    }
}

/* Rasterize HUD text into the offscreen RGBA buffer */
static void rmUpdateHudPixels(const ReadyMetricsSnapshot *snap) {
    if (!rmCtx.hudPixels || !rmCtx.hudWidth || !rmCtx.hudHeight) return;
    size_t w = rmCtx.hudWidth;
    size_t h = rmCtx.hudHeight;

    double fps = (snap && snap->observedFPS.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->observedFPS.value : 0.0;
    uint32_t accent = (fps >= 50.0) ? RM_COLOR_GREEN : ((fps >= 30.0) ? RM_COLOR_YELLOW : RM_COLOR_RED);
    if (fps <= 0.0) accent = RM_COLOR_CYAN;

    rmDrawRoundedBackdrop(w, h, 6, RM_COLOR_BG, RM_COLOR_BORDER, accent);

    if (!snap) {
        rmDrawString("READY", 14, 8, RM_COLOR_CYAN);
        rmDrawString("METRICS", 58, 8, RM_COLOR_MUTED);
        rmDrawString("Inizializzazione HUD...", 14, 28, RM_COLOR_WHITE);
        return;
    }

    // Row 0: Brand, FPS, Frametime, 1% Low
    rmDrawString("READY", 14, 7, RM_COLOR_CYAN);
    rmDrawString("METRICS", 58, 7, RM_COLOR_MUTED);

    char buf[64];
    if (snap->observedFPS.quality != READY_METRICS_QUALITY_UNAVAILABLE) {
        snprintf(buf, sizeof(buf), "%.1f FPS", snap->observedFPS.value);
        rmDrawString(buf, 126, 7, accent);

        double ft = (snap->frameIntervals.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->frameIntervals.value : 0.0;
        snprintf(buf, sizeof(buf), "(%.1fms)", ft);
        rmDrawString(buf, 202, 7, RM_COLOR_WHITE);

        double low1 = (snap->frameIntervals.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->frameIntervals.low1PercentFPS : 0.0;
        snprintf(buf, sizeof(buf), "1%%:%.1f", low1);
        rmDrawString(buf, 276, 7, RM_COLOR_ORANGE);
    } else if (snap->requestRate.quality != READY_METRICS_QUALITY_UNAVAILABLE) {
        snprintf(buf, sizeof(buf), "%.1f Swp/s", snap->requestRate.value);
        rmDrawString(buf, 126, 7, RM_COLOR_WHITE);
    } else {
        rmDrawString("In attesa...", 126, 7, RM_COLOR_MUTED);
    }

    // Row 1: CPU Duration, GPU Duration, Swaps
    double cpuDur = (snap->interceptedApiCpu.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->interceptedApiCpu.value : 0.0;
    snprintf(buf, sizeof(buf), "CPU: %.2fms", cpuDur);
    rmDrawString(buf, 14, 25, RM_COLOR_WHITE);

    if (snap->gpuDuration.quality != READY_METRICS_QUALITY_UNAVAILABLE && snap->gpuDuration.value > 0.0) {
        snprintf(buf, sizeof(buf), "GPU: %.2fms", snap->gpuDuration.value);
        rmDrawString(buf, 140, 25, RM_COLOR_PURPLE);
    } else {
        rmDrawString("GPU: --", 140, 25, RM_COLOR_MUTED);
    }

    double swpRate = (snap->requestRate.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->requestRate.value : 0.0;
    snprintf(buf, sizeof(buf), "Swp: %.1f/s", swpRate);
    rmDrawString(buf, 255, 25, RM_COLOR_WHITE);

    // Row 2: RAM, Process CPU, HUD Overhead, Recording Status
    double ramGB = (snap->processMemoryRss.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? (snap->processMemoryRss.value / (1024.0 * 1024.0 * 1024.0)) : 0.0;
    snprintf(buf, sizeof(buf), "RAM: %.2fGB", ramGB);
    rmDrawString(buf, 14, 43, RM_COLOR_CYAN);

    double procCpu = (snap->processCpu.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->processCpu.value : 0.0;
    snprintf(buf, sizeof(buf), "Host: %.1f%%", procCpu);
    rmDrawString(buf, 125, 43, RM_COLOR_YELLOW);

    double hudCost = (snap->hudCpuCost.quality != READY_METRICS_QUALITY_UNAVAILABLE) ? snap->hudCpuCost.value : 0.0;
    snprintf(buf, sizeof(buf), "HUD: %.2fms", hudCost);
    rmDrawString(buf, 225, 43, RM_COLOR_MUTED);

    if (atomic_load(&rmCtx.isRecording)) {
        rmDrawString("[REC]", 325, 43, RM_COLOR_RED);
    } else {
        rmDrawString("[HUD]", 325, 43, RM_COLOR_MUTED);
    }
}

/* Background worker thread: aggregates metrics at ~1 Hz */
static void *rmWorkerLoop(void *arg) {
    (void)arg;
    pthread_setname_np("ReadyMetricsWorker");

    while (rmCtx.workerRunning) {
        usleep(1000000); /* 1.0 second sampling window */
        if (!rmCtx.workerRunning) break;

        ReadyMetricsMode mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_acquire);
        if (mode == READY_METRICS_MODE_DISABLED) {
            continue;
        }

        /* Check for pending reset */
        bool resetExpected = true;
        if (atomic_compare_exchange_strong(&rmCtx.pendingReset, &resetExpected, false)) {
            os_unfair_lock_lock(&rmCtx.presentLock);
            rmCtx.lastPresentedTime = 0.0;
            rmCtx.lastPresentedHostNs = 0;
            os_unfair_lock_unlock(&rmCtx.presentLock);
        }

        /* Drain new samples from the bounded ring */
        ReadyMetricsSample windowSamples[READY_METRICS_MAX_WINDOW_SAMPLES];
        uint32_t sampleCount = 0;

        os_unfair_lock_lock(&rmCtx.ring.lock);
        uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
        uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

        while (tail < head && sampleCount < READY_METRICS_MAX_WINDOW_SAMPLES) {
            windowSamples[sampleCount++] = rmCtx.ring.entries[tail % READY_METRICS_RING_CAPACITY];
            tail++;
        }
        atomic_store_explicit(&rmCtx.ring.tail, tail, memory_order_relaxed);
        uint64_t dropped = atomic_load_explicit(&rmCtx.ring.dropped, memory_order_relaxed);
        os_unfair_lock_unlock(&rmCtx.ring.lock);

        /* Segregate samples by category */
        double presentedTimes[READY_METRICS_MAX_WINDOW_SAMPLES];
        uint32_t presentedCount = 0;

        uint64_t presentCallNs[READY_METRICS_MAX_WINDOW_SAMPLES];
        uint32_t presentCallCount = 0;

        double frametimesMs[READY_METRICS_MAX_WINDOW_SAMPLES];
        uint32_t frametimeCount = 0;

        double apiCpuMs[READY_METRICS_MAX_WINDOW_SAMPLES];
        uint32_t apiCpuCount = 0;

        struct { double start; double end; bool complete; } gpuBatches[READY_METRICS_MAX_GPU_INTERVALS];
        uint32_t gpuBatchCount = 0;

        for (uint32_t i = 0; i < sampleCount; i++) {
            ReadyMetricsSample *s = &windowSamples[i];
            if (s->eventType == READY_METRICS_EVENT_DISCONTINUITY) {
                /* Discontinuity occurred in the window; reset presentation intervals */
                presentedCount = 0;
                frametimeCount = 0;
                continue;
            }
            if (s->eventType == READY_METRICS_EVENT_PRESENTED) {
                if (s->presentedTimeSeconds > 0.0) {
                    presentedTimes[presentedCount++] = s->presentedTimeSeconds;
                    if (presentedCount >= 2) {
                        double dt = (presentedTimes[presentedCount - 1] - presentedTimes[presentedCount - 2]) * 1000.0;
                        if (dt > 0.0 && dt < 1000.0) {
                            frametimesMs[frametimeCount++] = dt;
                        }
                    }
                }
                if (s->cpuDurationNs > 0) {
                    apiCpuMs[apiCpuCount++] = (double)s->cpuDurationNs / 1000000.0;
                }
            } else if (s->eventType == READY_METRICS_EVENT_PRESENT_CALL) {
                presentCallNs[presentCallCount++] = s->hostTimestampNs;
                if (s->cpuDurationNs > 0) {
                    apiCpuMs[apiCpuCount++] = (double)s->cpuDurationNs / 1000000.0;
                }
            } else if (s->eventType == READY_METRICS_EVENT_GPU_WORK) {
                if (gpuBatchCount < READY_METRICS_MAX_GPU_INTERVALS && s->gpuEndSeconds > s->gpuStartSeconds) {
                    gpuBatches[gpuBatchCount].start = s->gpuStartSeconds;
                    gpuBatches[gpuBatchCount].end = s->gpuEndSeconds;
                    gpuBatches[gpuBatchCount].complete = (s->flags & 1) != 0;
                    gpuBatchCount++;
                }
            }
        }

        /* Build snapshot structure */
        ReadyMetricsSnapshot snap;
        memset(&snap, 0, sizeof(snap));
        snap.mode = mode;
        snap.windowSeconds = 1.0;
        snap.samplesLost = dropped;
        snap.discontinuities = atomic_load_explicit(&rmCtx.discontinuities, memory_order_relaxed);
        snap.timestamp = rmNowSeconds();

        /* 1. Actually observed presentation FPS: count / time span */
        if (presentedCount >= 2) {
            double span = presentedTimes[presentedCount - 1] - presentedTimes[0];
            if (span > 0.001) {
                snap.observedFPS.value = (double)(presentedCount - 1) / span;
                snap.observedFPS.samples = presentedCount;
                snap.observedFPS.quality = READY_METRICS_QUALITY_COMPLETE;
                snprintf(snap.observedFPS.origin, sizeof(snap.observedFPS.origin), "metal_on_glass_presented");
                snprintf(snap.observedFPS.unit, sizeof(snap.observedFPS.unit), "fps");
            }
        } else if (presentedCount == 1) {
            snap.observedFPS.value = 1.0;
            snap.observedFPS.samples = 1;
            snap.observedFPS.quality = READY_METRICS_QUALITY_PARTIAL;
            snprintf(snap.observedFPS.origin, sizeof(snap.observedFPS.origin), "metal_on_glass_presented");
            snprintf(snap.observedFPS.unit, sizeof(snap.observedFPS.unit), "fps");
            snprintf(snap.observedFPS.reason, sizeof(snap.observedFPS.reason), "single sample observed in window");
        } else {
            snap.observedFPS.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.observedFPS.origin, sizeof(snap.observedFPS.origin), "presentation_callback");
            snprintf(snap.observedFPS.unit, sizeof(snap.observedFPS.unit), "fps");
            snprintf(snap.observedFPS.reason, sizeof(snap.observedFPS.reason), "no on-glass presentation callbacks observed");
        }

        /* 2. Presentation request rate: API calls count / time span */
        if (presentCallCount >= 2) {
            double spanNs = (double)(presentCallNs[presentCallCount - 1] - presentCallNs[0]);
            double spanSec = spanNs / 1000000000.0;
            if (spanSec > 0.001) {
                snap.requestRate.value = (double)(presentCallCount - 1) / spanSec;
                snap.requestRate.samples = presentCallCount;
                snap.requestRate.quality = READY_METRICS_QUALITY_COMPLETE;
                snprintf(snap.requestRate.origin, sizeof(snap.requestRate.origin), "present_swap_api_entry");
                snprintf(snap.requestRate.unit, sizeof(snap.requestRate.unit), "calls_per_second");
            }
        } else {
            snap.requestRate.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.requestRate.origin, sizeof(snap.requestRate.origin), "present_swap_api_entry");
            snprintf(snap.requestRate.unit, sizeof(snap.requestRate.unit), "calls_per_second");
            snprintf(snap.requestRate.reason, sizeof(snap.requestRate.reason), "insufficient present calls in window");
        }

        /* 3. Frametime intervals & exact percentiles */
        if (frametimeCount > 0) {
            double sortedFT[READY_METRICS_MAX_WINDOW_SAMPLES];
            memcpy(sortedFT, frametimesMs, frametimeCount * sizeof(double));
            qsort(sortedFT, frametimeCount, sizeof(double), rmCompareDoubles);

            double sum = 0.0;
            for (uint32_t i = 0; i < frametimeCount; i++) sum += sortedFT[i];

            snap.frameIntervals.min = sortedFT[0];
            snap.frameIntervals.max = sortedFT[frametimeCount - 1];
            snap.frameIntervals.avg = sum / (double)frametimeCount;
            snap.frameIntervals.value = snap.frameIntervals.avg;
            snap.frameIntervals.p50 = sortedFT[(size_t)((double)(frametimeCount - 1) * 0.50)];
            snap.frameIntervals.p95 = sortedFT[(size_t)((double)(frametimeCount - 1) * 0.95)];
            snap.frameIntervals.p99 = sortedFT[(size_t)((double)(frametimeCount - 1) * 0.99)];

            /* Exact 1% low FPS = 1000.0 / mean(slowest 1% frametimes) */
            uint32_t lowCount = (frametimeCount * 1) / 100;
            if (lowCount == 0) lowCount = 1;
            double slowSum = 0.0;
            for (uint32_t i = frametimeCount - lowCount; i < frametimeCount; i++) {
                slowSum += sortedFT[i];
            }
            double meanSlow = slowSum / (double)lowCount;
            snap.frameIntervals.low1PercentFPS = (meanSlow > 0.0) ? (1000.0 / meanSlow) : 0.0;

            snap.frameIntervals.samples = frametimeCount;
            snap.frameIntervals.quality = READY_METRICS_QUALITY_COMPLETE;
            snprintf(snap.frameIntervals.origin, sizeof(snap.frameIntervals.origin), "on_glass_presentation_intervals");
            snprintf(snap.frameIntervals.unit, sizeof(snap.frameIntervals.unit), "ms");
        } else {
            snap.frameIntervals.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.frameIntervals.origin, sizeof(snap.frameIntervals.origin), "on_glass_presentation_intervals");
            snprintf(snap.frameIntervals.unit, sizeof(snap.frameIntervals.unit), "ms");
            snprintf(snap.frameIntervals.reason, sizeof(snap.frameIntervals.reason), "no frame intervals available");
        }

        /* 4. Intercepted API CPU duration */
        if (apiCpuCount > 0) {
            double sortedCPU[READY_METRICS_MAX_WINDOW_SAMPLES];
            memcpy(sortedCPU, apiCpuMs, apiCpuCount * sizeof(double));
            qsort(sortedCPU, apiCpuCount, sizeof(double), rmCompareDoubles);

            double sum = 0.0;
            for (uint32_t i = 0; i < apiCpuCount; i++) sum += sortedCPU[i];

            snap.interceptedApiCpu.min = sortedCPU[0];
            snap.interceptedApiCpu.max = sortedCPU[apiCpuCount - 1];
            snap.interceptedApiCpu.avg = sum / (double)apiCpuCount;
            snap.interceptedApiCpu.value = snap.interceptedApiCpu.avg;
            snap.interceptedApiCpu.p50 = sortedCPU[(size_t)((double)(apiCpuCount - 1) * 0.50)];
            snap.interceptedApiCpu.p95 = sortedCPU[(size_t)((double)(apiCpuCount - 1) * 0.95)];
            snap.interceptedApiCpu.samples = apiCpuCount;
            snap.interceptedApiCpu.quality = READY_METRICS_QUALITY_COMPLETE;
            snprintf(snap.interceptedApiCpu.origin, sizeof(snap.interceptedApiCpu.origin), "present_swap_api_cpu_time");
            snprintf(snap.interceptedApiCpu.unit, sizeof(snap.interceptedApiCpu.unit), "ms");
        } else {
            snap.interceptedApiCpu.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.interceptedApiCpu.origin, sizeof(snap.interceptedApiCpu.origin), "present_swap_api_cpu_time");
            snprintf(snap.interceptedApiCpu.unit, sizeof(snap.interceptedApiCpu.unit), "ms");
            snprintf(snap.interceptedApiCpu.reason, sizeof(snap.interceptedApiCpu.reason), "no intercepted API calls observed");
        }

        /* 5. GPU duration (handling multiple command buffers & overlapping intervals) */
        if (gpuBatchCount > 0) {
            /* Sort intervals by start time */
            for (uint32_t i = 0; i < gpuBatchCount - 1; i++) {
                for (uint32_t j = i + 1; j < gpuBatchCount; j++) {
                    if (gpuBatches[j].start < gpuBatches[i].start) {
                        typeof(gpuBatches[0]) tmp = gpuBatches[i];
                        gpuBatches[i] = gpuBatches[j];
                        gpuBatches[j] = tmp;
                    }
                }
            }

            /* Merge non-overlapping busy intervals */
            double busyTotalSec = 0.0;
            double curStart = gpuBatches[0].start;
            double curEnd = gpuBatches[0].end;
            double minStart = curStart;
            double maxEnd = curEnd;
            bool allComplete = gpuBatches[0].complete;

            for (uint32_t i = 1; i < gpuBatchCount; i++) {
                if (gpuBatches[i].end > maxEnd) maxEnd = gpuBatches[i].end;
                if (!gpuBatches[i].complete) allComplete = false;

                if (gpuBatches[i].start <= curEnd) {
                    /* Overlapping */
                    if (gpuBatches[i].end > curEnd) curEnd = gpuBatches[i].end;
                } else {
                    busyTotalSec += (curEnd - curStart);
                    curStart = gpuBatches[i].start;
                    curEnd = gpuBatches[i].end;
                }
            }
            busyTotalSec += (curEnd - curStart);
            double intervalSec = maxEnd - minStart;

            snap.gpuDuration.value = busyTotalSec * 1000.0; /* Busy GPU time in ms */
            snap.gpuDuration.avg = intervalSec * 1000.0;   /* Span interval in ms */
            snap.gpuDuration.samples = gpuBatchCount;
            snap.gpuDuration.quality = allComplete ? READY_METRICS_QUALITY_COMPLETE : READY_METRICS_QUALITY_PARTIAL;
            snprintf(snap.gpuDuration.origin, sizeof(snap.gpuDuration.origin), allComplete ? "metal_command_buffer_gpu_time" : "metal_command_buffer_partial_batch");
            snprintf(snap.gpuDuration.unit, sizeof(snap.gpuDuration.unit), "ms");
            if (!allComplete) {
                snprintf(snap.gpuDuration.reason, sizeof(snap.gpuDuration.reason), "partial frame coverage; batch execution observed");
            }
        } else {
            snap.gpuDuration.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.gpuDuration.origin, sizeof(snap.gpuDuration.origin), "gpu_timer_completion");
            snprintf(snap.gpuDuration.unit, sizeof(snap.gpuDuration.unit), "ms");
            snprintf(snap.gpuDuration.reason, sizeof(snap.gpuDuration.reason), "no verified GPU completion timestamps available");
        }

        /* 6. Process CPU & Memory RSS */
        struct proc_taskinfo pti;
        int ptiResult = proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &pti, sizeof(pti));
        if (ptiResult == (int)sizeof(pti)) {
            uint64_t currentCpuNs = pti.pti_total_user + pti.pti_total_system;
            uint64_t currentWallNs = rmNowNs();

            if (rmCtx.lastProcWallNs > 0 && currentWallNs > rmCtx.lastProcWallNs) {
                uint64_t cpuDelta = currentCpuNs - rmCtx.lastProcCpuNs;
                uint64_t wallDelta = currentWallNs - rmCtx.lastProcWallNs;
                snap.processCpu.value = ((double)cpuDelta / (double)wallDelta) * 100.0;
                snap.processCpu.samples = 1;
                snap.processCpu.quality = READY_METRICS_QUALITY_SAMPLED;
                snprintf(snap.processCpu.origin, sizeof(snap.processCpu.origin), "proc_pidinfo_taskinfo");
                snprintf(snap.processCpu.unit, sizeof(snap.processCpu.unit), "percent");
            }
            rmCtx.lastProcCpuNs = currentCpuNs;
            rmCtx.lastProcWallNs = currentWallNs;

            snap.processMemoryRss.value = (double)pti.pti_resident_size;
            snap.processMemoryRss.samples = 1;
            snap.processMemoryRss.quality = READY_METRICS_QUALITY_SAMPLED;
            snprintf(snap.processMemoryRss.origin, sizeof(snap.processMemoryRss.origin), "proc_pidinfo_rss");
            snprintf(snap.processMemoryRss.unit, sizeof(snap.processMemoryRss.unit), "bytes");
        }

        /* 7. Unverified hardware sensors - explicitly declare unavailable */
        snap.gpuUtilization.quality = READY_METRICS_QUALITY_UNAVAILABLE;
        snprintf(snap.gpuUtilization.reason, sizeof(snap.gpuUtilization.reason), "hardware sensor omitted; unverified without privileged helper");
        snap.gpuTemperature.quality = READY_METRICS_QUALITY_UNAVAILABLE;
        snprintf(snap.gpuTemperature.reason, sizeof(snap.gpuTemperature.reason), "hardware sensor omitted; unverified without privileged helper");
        snap.gpuPowerWatts.quality = READY_METRICS_QUALITY_UNAVAILABLE;
        snprintf(snap.gpuPowerWatts.reason, sizeof(snap.gpuPowerWatts.reason), "hardware sensor omitted; unverified without privileged helper");
        snap.gpuClockMhz.quality = READY_METRICS_QUALITY_UNAVAILABLE;
        snprintf(snap.gpuClockMhz.reason, sizeof(snap.gpuClockMhz.reason), "hardware sensor omitted; unverified without privileged helper");

        /* 8. HUD status & CPU cost */
        snap.hudSupported = (rmCtx.hudSupported || rmCtx.hudPixels != NULL);
        snap.hudVisible = (mode == READY_METRICS_MODE_HUD);
        uint64_t hudCostNs = atomic_load_explicit(&rmCtx.hudCpuDurationNs, memory_order_relaxed);
        if (snap.hudVisible && hudCostNs > 0) {
            snap.hudCpuCost.value = (double)hudCostNs / 1000000.0;
            snap.hudCpuCost.samples = 1;
            snap.hudCpuCost.quality = READY_METRICS_QUALITY_COMPLETE;
            snprintf(snap.hudCpuCost.origin, sizeof(snap.hudCpuCost.origin), "hud_render_encoding_cpu_duration");
            snprintf(snap.hudCpuCost.unit, sizeof(snap.hudCpuCost.unit), "ms");
        } else {
            snap.hudCpuCost.quality = READY_METRICS_QUALITY_UNAVAILABLE;
            snprintf(snap.hudCpuCost.reason, sizeof(snap.hudCpuCost.reason), snap.hudVisible ? "hud cost not yet measured" : "hud disabled");
        }

        /* Update snapshot */
        os_unfair_lock_lock(&rmCtx.snapshotLock);
        rmCtx.currentSnapshot = snap;
        if (rmCtx.cachedJSON) {
            free(rmCtx.cachedJSON);
            rmCtx.cachedJSON = NULL;
        }
        os_unfair_lock_unlock(&rmCtx.snapshotLock);

        /* Update HUD text and offscreen bitmap if in HUD mode */
        if ((mode == READY_METRICS_MODE_HUD || mode == READY_METRICS_MODE_DIAGNOSTICS) && rmCtx.hudPixels != NULL) {
            os_unfair_lock_lock(&rmCtx.hudTextLock);
            rmUpdateHudPixels(&snap);
            if (rmCtx.hudTexture && rmCtx.hudPixels) {
                [rmCtx.hudTexture replaceRegion:MTLRegionMake2D(0, 0, rmCtx.hudWidth, rmCtx.hudHeight)
                                    mipmapLevel:0
                                      withBytes:rmCtx.hudPixels
                                    bytesPerRow:rmCtx.hudWidth * 4];
            }
            os_unfair_lock_unlock(&rmCtx.hudTextLock);
        }

        /* Periodic session recording write */
        if (atomic_load(&rmCtx.isRecording)) {
            os_unfair_lock_lock(&rmCtx.recordingLock);
            if (rmCtx.recordingFD >= 0) {
                rmCtx.recordedSampleCount++;
                rmCtx.recordedTotalFrames += (uint64_t)snap.observedFPS.samples;
                if (snap.frameIntervals.quality != READY_METRICS_QUALITY_UNAVAILABLE) {
                    rmCtx.recordedFrametimeSumMs += snap.frameIntervals.avg * (double)snap.observedFPS.samples;
                    if (snap.frameIntervals.min < rmCtx.recordedFrametimeMinMs) rmCtx.recordedFrametimeMinMs = snap.frameIntervals.min;
                    if (snap.frameIntervals.max > rmCtx.recordedFrametimeMaxMs) rmCtx.recordedFrametimeMaxMs = snap.frameIntervals.max;
                }
                char line[512];
                snprintf(line, sizeof(line),
                         "{\"type\":\"ready-metrics-sample\",\"schema\":1,\"timestamp\":%.4f,\"windowSeconds\":%.2f,\"fps\":%.2f,\"fpsQuality\":\"%s\",\"frametimeAvg\":%.2f,\"frametimeP50\":%.2f,\"frametimeP95\":%.2f,\"frametimeP99\":%.2f,\"frametime1pctLow\":%.2f,\"swapRate\":%.2f,\"cpuDurationMs\":%.3f,\"gpuBusyMs\":%.3f,\"gpuSpanMs\":%.3f,\"rssBytes\":%.0f,\"processCpu\":%.2f,\"hudCpuMs\":%.3f,\"samplesLost\":%llu,\"discontinuities\":%llu}\n",
                         snap.timestamp, snap.windowSeconds,
                         snap.observedFPS.value,
                         rmQualityStr(snap.observedFPS.quality),
                         snap.frameIntervals.avg, snap.frameIntervals.p50, snap.frameIntervals.p95, snap.frameIntervals.p99, snap.frameIntervals.low1PercentFPS,
                         snap.requestRate.value,
                         snap.interceptedApiCpu.value,
                         snap.gpuDuration.value, snap.gpuDuration.avg,
                         snap.processMemoryRss.value, snap.processCpu.value,
                         snap.hudCpuCost.value,
                         (unsigned long long)snap.samplesLost, (unsigned long long)snap.discontinuities);
                write(rmCtx.recordingFD, line, strlen(line));
            }
            os_unfair_lock_unlock(&rmCtx.recordingLock);
        }

        /* Periodic output file / descriptor write */
        if (rmCtx.outputFD >= 0 || rmCtx.outputPath[0] != '\0') {
            char *json = ReadyMetricsCopySnapshotJSON();
            if (json) {
                size_t len = strlen(json);
                if (rmCtx.outputFD >= 0) {
                    write(rmCtx.outputFD, json, len);
                    write(rmCtx.outputFD, "\n", 1);
                }
                if (rmCtx.outputPath[0] != '\0') {
                    int fd = open(rmCtx.outputPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                    if (fd >= 0) {
                        write(fd, json, len);
                        write(fd, "\n", 1);
                        close(fd);
                    }
                }
                free(json);
            }
        }
    }
    return NULL;
}

/* Format a metric summary as JSON object */
static void rmFormatSummaryJSON(NSMutableString *buf, const char *key, const ReadyMetricSummary *s) {
    [buf appendFormat:@"\"%s\":{", key];
    if (s->quality == READY_METRICS_QUALITY_UNAVAILABLE) {
        [buf appendString:@"\"value\":null,\"quality\":\"unavailable\""];
        if (s->reason[0]) [buf appendFormat:@",\"reason\":\"%s\"", s->reason];
    } else {
        const char *qStr = (s->quality == READY_METRICS_QUALITY_COMPLETE) ? "complete" :
                           ((s->quality == READY_METRICS_QUALITY_PARTIAL) ? "partial" : "sampled");
        [buf appendFormat:@"\"value\":%.4f,\"quality\":\"%s\"", s->value, qStr];
        if (s->min > 0 || s->max > 0) [buf appendFormat:@",\"min\":%.4f,\"max\":%.4f,\"avg\":%.4f", s->min, s->max, s->avg];
        if (s->p50 > 0) [buf appendFormat:@",\"p50\":%.4f", s->p50];
        if (s->p95 > 0) [buf appendFormat:@",\"p95\":%.4f", s->p95];
        if (s->p99 > 0) [buf appendFormat:@",\"p99\":%.4f", s->p99];
        if (s->low1PercentFPS > 0) [buf appendFormat:@",\"low1PercentFPS\":%.4f", s->low1PercentFPS];
        [buf appendFormat:@",\"samples\":%u", s->samples];
        if (s->origin[0]) [buf appendFormat:@",\"origin\":\"%s\"", s->origin];
        if (s->unit[0]) [buf appendFormat:@",\"unit\":\"%s\"", s->unit];
        if (s->reason[0]) [buf appendFormat:@",\"reason\":\"%s\"", s->reason];
    }
    [buf appendString:@"}"];
}

char *ReadyMetricsCopySnapshotJSON(void) {
    ReadyMetricsSnapshot snap;
    ReadyMetricsGetSnapshot(&snap);

    NSMutableString *str = [NSMutableString stringWithCapacity:2048];
    const char *modeStr = (snap.mode == READY_METRICS_MODE_DISABLED) ? "disabled" :
                          ((snap.mode == READY_METRICS_MODE_PASSIVE) ? "passive" :
                          ((snap.mode == READY_METRICS_MODE_HUD) ? "hud" : "diagnostics"));

    [str appendFormat:@"{\"schema\":1,\"readyMetricsVersion\":\"1.0\",\"mode\":\"%s\",\"windowSeconds\":%.2f,\"timestamp\":%.4f,\"samplesLost\":%llu,\"discontinuities\":%llu,",
        modeStr, snap.windowSeconds, snap.timestamp, (unsigned long long)snap.samplesLost, (unsigned long long)snap.discontinuities];

    rmFormatSummaryJSON(str, "observedPresentationFPS", &snap.observedFPS);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "presentationRequestRate", &snap.requestRate);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "frameIntervals", &snap.frameIntervals);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "interceptedApiCpu", &snap.interceptedApiCpu);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "gpuDuration", &snap.gpuDuration);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "processCpu", &snap.processCpu);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "processMemoryRss", &snap.processMemoryRss);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "hudCpuCost", &snap.hudCpuCost);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "gpuUtilization", &snap.gpuUtilization);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "gpuTemperature", &snap.gpuTemperature);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "gpuPowerWatts", &snap.gpuPowerWatts);
    [str appendString:@","];
    rmFormatSummaryJSON(str, "gpuClockMhz", &snap.gpuClockMhz);

    [str appendFormat:@",\"hudSupported\":%s,\"hudVisible\":%s}",
        snap.hudSupported ? "true" : "false", snap.hudVisible ? "true" : "false"];

    const char *utf8 = [str UTF8String];
    return utf8 ? strdup(utf8) : NULL;
}

void ReadyMetricsGetSnapshot(ReadyMetricsSnapshot *outSnapshot) {
    if (!outSnapshot) return;
    os_unfair_lock_lock(&rmCtx.snapshotLock);
    *outSnapshot = rmCtx.currentSnapshot;
    os_unfair_lock_unlock(&rmCtx.snapshotLock);
    outSnapshot->discontinuities = atomic_load_explicit(&rmCtx.discontinuities, memory_order_relaxed);
    outSnapshot->samplesLost = atomic_load_explicit(&rmCtx.ring.dropped, memory_order_relaxed);
    outSnapshot->mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_acquire);
}

void ReadyMetricsRecordPresented(double presentedTimeSeconds, uint64_t callCpuDurationNs) {
    ReadyMetricsMode mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_relaxed);
    if (mode == READY_METRICS_MODE_DISABLED && !atomic_load(&rmCtx.isRecording)) return;

    /* Validate presented timestamp: must be positive and finite */
    if (!isfinite(presentedTimeSeconds) || presentedTimeSeconds <= 0.0) return;

    os_unfair_lock_lock(&rmCtx.presentLock);
    double last = rmCtx.lastPresentedTime;
    if (presentedTimeSeconds <= last) {
        /* Discard non-increasing or duplicate presentation callback */
        os_unfair_lock_unlock(&rmCtx.presentLock);
        return;
    }

    /* Check for large pause/gap (> 1.0s) indicating background/pause/space switch */
    bool discontinuity = (last > 0.0 && (presentedTimeSeconds - last) > 1.0);
    rmCtx.lastPresentedTime = presentedTimeSeconds;
    rmCtx.lastPresentedHostNs = rmNowNs();
    os_unfair_lock_unlock(&rmCtx.presentLock);

    if (discontinuity) {
        ReadyMetricsRecordDiscontinuity("presentation_time_gap");
    }

    /* Push sample to bounded ring */
    os_unfair_lock_lock(&rmCtx.ring.lock);
    uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

    if (head - tail >= READY_METRICS_RING_CAPACITY) {
        atomic_fetch_add_explicit(&rmCtx.ring.dropped, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&rmCtx.ring.lock);
        return;
    }

    uint64_t idx = head % READY_METRICS_RING_CAPACITY;
    ReadyMetricsSample *s = &rmCtx.ring.entries[idx];
    s->sequence = head;
    s->eventType = READY_METRICS_EVENT_PRESENTED;
    s->flags = 1; /* Complete on-glass presentation */
    s->presentedTimeSeconds = presentedTimeSeconds;
    s->hostTimestampNs = rmNowNs();
    s->cpuDurationNs = callCpuDurationNs;
    s->gpuStartSeconds = 0.0;
    s->gpuEndSeconds = 0.0;

    atomic_store_explicit(&rmCtx.ring.head, head + 1, memory_order_release);
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsRecordPresentCall(uint64_t cpuDurationNs) {
    ReadyMetricsMode mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_relaxed);
    if (mode == READY_METRICS_MODE_DISABLED && !atomic_load(&rmCtx.isRecording)) return;

    os_unfair_lock_lock(&rmCtx.ring.lock);
    uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

    if (head - tail >= READY_METRICS_RING_CAPACITY) {
        atomic_fetch_add_explicit(&rmCtx.ring.dropped, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&rmCtx.ring.lock);
        return;
    }

    uint64_t idx = head % READY_METRICS_RING_CAPACITY;
    ReadyMetricsSample *s = &rmCtx.ring.entries[idx];
    s->sequence = head;
    s->eventType = READY_METRICS_EVENT_PRESENT_CALL;
    s->flags = 0;
    s->presentedTimeSeconds = 0.0;
    s->hostTimestampNs = rmNowNs();
    s->cpuDurationNs = cpuDurationNs;
    s->gpuStartSeconds = 0.0;
    s->gpuEndSeconds = 0.0;

    atomic_store_explicit(&rmCtx.ring.head, head + 1, memory_order_release);
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsRecordSwap(uint64_t cpuDurationNs) {
    ReadyMetricsMode mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_relaxed);
    if (mode == READY_METRICS_MODE_DISABLED && !atomic_load(&rmCtx.isRecording)) return;

    /* A swap (e.g. CGLFlushDrawable) acts as both an API call and an observed swap boundary */
    ReadyMetricsRecordPresentCall(cpuDurationNs);

    os_unfair_lock_lock(&rmCtx.ring.lock);
    uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

    if (head - tail >= READY_METRICS_RING_CAPACITY) {
        atomic_fetch_add_explicit(&rmCtx.ring.dropped, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&rmCtx.ring.lock);
        return;
    }

    uint64_t idx = head % READY_METRICS_RING_CAPACITY;
    ReadyMetricsSample *s = &rmCtx.ring.entries[idx];
    s->sequence = head;
    s->eventType = READY_METRICS_EVENT_PRESENTED;
    s->flags = 0; /* Observed swap, not on-glass display confirmation */
    s->presentedTimeSeconds = rmNowSeconds();
    s->hostTimestampNs = rmNowNs();
    s->cpuDurationNs = cpuDurationNs;
    s->gpuStartSeconds = 0.0;
    s->gpuEndSeconds = 0.0;

    atomic_store_explicit(&rmCtx.ring.head, head + 1, memory_order_release);
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsRecordGpuWork(double startSeconds, double endSeconds, bool isCompleteFrame) {
    ReadyMetricsMode mode = (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_relaxed);
    if (mode == READY_METRICS_MODE_DISABLED) return;

    if (!isfinite(startSeconds) || !isfinite(endSeconds) || startSeconds <= 0.0 || endSeconds <= startSeconds) {
        return;
    }

    os_unfair_lock_lock(&rmCtx.ring.lock);
    uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

    if (head - tail >= READY_METRICS_RING_CAPACITY) {
        atomic_fetch_add_explicit(&rmCtx.ring.dropped, 1, memory_order_relaxed);
        os_unfair_lock_unlock(&rmCtx.ring.lock);
        return;
    }

    uint64_t idx = head % READY_METRICS_RING_CAPACITY;
    ReadyMetricsSample *s = &rmCtx.ring.entries[idx];
    s->sequence = head;
    s->eventType = READY_METRICS_EVENT_GPU_WORK;
    s->flags = isCompleteFrame ? 1 : 0;
    s->presentedTimeSeconds = 0.0;
    s->hostTimestampNs = rmNowNs();
    s->cpuDurationNs = 0;
    s->gpuStartSeconds = startSeconds;
    s->gpuEndSeconds = endSeconds;

    atomic_store_explicit(&rmCtx.ring.head, head + 1, memory_order_release);
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsRecordDiscontinuity(const char *reason) {
    (void)reason;
    atomic_fetch_add_explicit(&rmCtx.discontinuities, 1, memory_order_relaxed);
    atomic_store_explicit(&rmCtx.pendingReset, true, memory_order_release);

    os_unfair_lock_lock(&rmCtx.ring.lock);
    uint64_t head = atomic_load_explicit(&rmCtx.ring.head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&rmCtx.ring.tail, memory_order_relaxed);

    if (head - tail < READY_METRICS_RING_CAPACITY) {
        uint64_t idx = head % READY_METRICS_RING_CAPACITY;
        ReadyMetricsSample *s = &rmCtx.ring.entries[idx];
        s->sequence = head;
        s->eventType = READY_METRICS_EVENT_DISCONTINUITY;
        s->flags = 0;
        s->presentedTimeSeconds = 0.0;
        s->hostTimestampNs = rmNowNs();
        s->cpuDurationNs = 0;
        s->gpuStartSeconds = 0.0;
        s->gpuEndSeconds = 0.0;
        atomic_store_explicit(&rmCtx.ring.head, head + 1, memory_order_release);
    }
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsRecordHudCost(uint64_t cpuDurationNs) {
    atomic_store_explicit(&rmCtx.hudCpuDurationNs, cpuDurationNs, memory_order_relaxed);
}

void ReadyMetricsReset(void) {
    atomic_store_explicit(&rmCtx.pendingReset, true, memory_order_release);
    os_unfair_lock_lock(&rmCtx.ring.lock);
    atomic_store_explicit(&rmCtx.ring.head, 0, memory_order_relaxed);
    atomic_store_explicit(&rmCtx.ring.tail, 0, memory_order_relaxed);
    atomic_store_explicit(&rmCtx.ring.dropped, 0, memory_order_relaxed);
    os_unfair_lock_unlock(&rmCtx.ring.lock);
}

void ReadyMetricsSetMode(ReadyMetricsMode mode) {
    atomic_store_explicit(&rmCtx.mode, (int)mode, memory_order_release);
    if (mode == READY_METRICS_MODE_DISABLED) {
        ReadyMetricsReset();
    }
}

ReadyMetricsMode ReadyMetricsGetMode(void) {
    return (ReadyMetricsMode)atomic_load_explicit(&rmCtx.mode, memory_order_acquire);
}

static bool rmStartRecordingInternal(const char *filePath) {
    if (!filePath || filePath[0] == '\0') return false;
    os_unfair_lock_lock(&rmCtx.recordingLock);
    if (rmCtx.recordingFD >= 0) {
        close(rmCtx.recordingFD);
        rmCtx.recordingFD = -1;
    }
    int fd = open(filePath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        os_unfair_lock_unlock(&rmCtx.recordingLock);
        return false;
    }
    rmCtx.recordingFD = fd;
    strncpy(rmCtx.recordingPath, filePath, sizeof(rmCtx.recordingPath) - 1);
    rmCtx.recordingStartNs = rmNowNs();
    rmCtx.recordedSampleCount = 0;
    rmCtx.recordedTotalFrames = 0;
    rmCtx.recordedFrametimeSumMs = 0.0;
    rmCtx.recordedFrametimeMinMs = 1e9;
    rmCtx.recordedFrametimeMaxMs = 0.0;
    atomic_store(&rmCtx.isRecording, true);

    char header[512];
    snprintf(header, sizeof(header),
             "{\"type\":\"ready-metrics-recording-start\",\"schema\":1,\"version\":\"1.0\",\"timestampNs\":%llu,\"path\":\"%s\"}\n",
             (unsigned long long)rmCtx.recordingStartNs, filePath);
    write(fd, header, strlen(header));
    os_unfair_lock_unlock(&rmCtx.recordingLock);
    return true;
}

bool ReadyMetricsStartRecording(const char *filePath) {
    ReadyMetricsInit();
    return rmStartRecordingInternal(filePath);
}

void ReadyMetricsStopRecording(void) {
    os_unfair_lock_lock(&rmCtx.recordingLock);
    if (rmCtx.recordingFD >= 0) {
        uint64_t durationNs = rmNowNs() - rmCtx.recordingStartNs;
        double durationSec = (double)durationNs / 1000000000.0;
        double avgFps = (durationSec > 0.0) ? ((double)rmCtx.recordedTotalFrames / durationSec) : 0.0;
        double avgFrametimeMs = (rmCtx.recordedTotalFrames > 0) ? (rmCtx.recordedFrametimeSumMs / (double)rmCtx.recordedTotalFrames) : 0.0;
        double minFrametimeMs = (rmCtx.recordedSampleCount > 0 && rmCtx.recordedFrametimeMinMs < 1e8) ? rmCtx.recordedFrametimeMinMs : 0.0;
        double maxFrametimeMs = rmCtx.recordedFrametimeMaxMs;

        char summary[512];
        snprintf(summary, sizeof(summary),
                 "{\"type\":\"ready-metrics-recording-summary\",\"schema\":1,\"durationSeconds\":%.3f,\"totalFrames\":%llu,\"intervalsRecorded\":%llu,\"avgFPS\":%.2f,\"avgFrametimeMs\":%.2f,\"minFrametimeMs\":%.2f,\"maxFrametimeMs\":%.2f}\n",
                 durationSec, (unsigned long long)rmCtx.recordedTotalFrames, (unsigned long long)rmCtx.recordedSampleCount,
                 avgFps, avgFrametimeMs, minFrametimeMs, maxFrametimeMs);
        write(rmCtx.recordingFD, summary, strlen(summary));
        close(rmCtx.recordingFD);
        rmCtx.recordingFD = -1;
    }
    atomic_store(&rmCtx.isRecording, false);
    os_unfair_lock_unlock(&rmCtx.recordingLock);
}

bool ReadyMetricsIsRecording(void) {
    return atomic_load(&rmCtx.isRecording);
}

const uint8_t *ReadyMetricsGetHudPixels(void) {
    return rmCtx.hudPixels;
}

size_t ReadyMetricsGetHudWidth(void) {
    return rmCtx.hudWidth ? rmCtx.hudWidth : 480;
}

size_t ReadyMetricsGetHudHeight(void) {
    return rmCtx.hudHeight ? rmCtx.hudHeight : 24;
}

/* Setup HUD Metal resources */
static void rmSetupHudMetal(id<MTLDevice> device) {
    if (!device || rmCtx.hudPipeline) return;

    rmCtx.hudDevice = device;
    if (!rmCtx.hudWidth) rmCtx.hudWidth = READY_METRICS_HUD_WIDTH;
    if (!rmCtx.hudHeight) rmCtx.hudHeight = READY_METRICS_HUD_HEIGHT;
    if (!rmCtx.hudPixels) rmCtx.hudPixels = (uint8_t *)calloc(rmCtx.hudWidth * rmCtx.hudHeight, 4);
    if (!rmCtx.hudPixels) return;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:rmCtx.hudWidth
                                                                                height:rmCtx.hudHeight
                                                                             mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    rmCtx.hudTexture = [device newTextureWithDescriptor:td];

    /* Metal shader code for drawing a 2D textured quad */
    NSString *source = @""
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct VertexIn {\n"
    "    float4 position [[attribute(0)]];\n"
    "    float2 uv [[attribute(1)]];\n"
    "};\n"
    "struct VertexOut {\n"
    "    float4 position [[position]];\n"
    "    float2 uv;\n"
    "};\n"
    "vertex VertexOut rmVertex(VertexIn in [[stage_in]]) {\n"
    "    VertexOut out;\n"
    "    out.position = in.position;\n"
    "    out.uv = in.uv;\n"
    "    return out;\n"
    "}\n"
    "fragment float4 rmFragment(VertexOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
    "    constexpr sampler s(coord::normalized, filter::nearest);\n"
    "    return tex.sample(s, in.uv);\n"
    "}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib) {
        return;
    }

    MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat2;
    vd.attributes[1].offset = sizeof(float) * 4;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(float) * 6;
    vd.layouts[0].stepRate = 1;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"rmVertex"];
    pd.fragmentFunction = [lib newFunctionWithName:@"rmFragment"];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    pd.colorAttachments[0].blendingEnabled = YES;
    pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;

    rmCtx.hudPipeline = [device newRenderPipelineStateWithDescriptor:pd error:&err];

    /* Screen quad vertices (top-left aligned, 384x64 on screen) */
    float quadData[] = {
        /* X, Y, Z, W, U, V */
        -0.98f,  0.98f, 0.0f, 1.0f,  0.0f, 0.0f,
        -0.98f,  0.82f, 0.0f, 1.0f,  0.0f, 1.0f,
        -0.58f,  0.98f, 0.0f, 1.0f,  1.0f, 0.0f,

        -0.98f,  0.82f, 0.0f, 1.0f,  0.0f, 1.0f,
        -0.58f,  0.82f, 0.0f, 1.0f,  1.0f, 1.0f,
        -0.58f,  0.98f, 0.0f, 1.0f,  1.0f, 0.0f,
    };
    rmCtx.hudVertexBuffer = [device newBufferWithBytes:quadData length:sizeof(quadData) options:MTLResourceStorageModeShared];
    rmCtx.hudSupported = (rmCtx.hudPipeline != nil && rmCtx.hudTexture != nil && rmCtx.hudVertexBuffer != nil);
}

/* Encode HUD onto an active command buffer and target texture */
static BOOL rmEncodeHudOnTarget(id<MTLCommandBuffer> commandBuffer, id<MTLTexture> targetTexture) {
    if (!commandBuffer || !targetTexture || !rmCtx.hudSupported || !rmCtx.hudPipeline || !rmCtx.hudTexture) {
        return NO;
    }

    uint64_t beginNs = rmNowNs();

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = targetTexture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLRenderCommandEncoder> enc = [commandBuffer renderCommandEncoderWithDescriptor:rpd];
    if (!enc) return NO;

    [enc setRenderPipelineState:rmCtx.hudPipeline];
    [enc setVertexBuffer:rmCtx.hudVertexBuffer offset:0 atIndex:0];
    [enc setFragmentTexture:rmCtx.hudTexture atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    uint64_t endNs = rmNowNs();
    ReadyMetricsRecordHudCost(endNs >= beginNs ? (endNs - beginNs) : 0);
    return YES;
}

static void rmInitInternal(void) {
    memset((void*)&rmCtx, 0, sizeof(rmCtx));
    rmCtx.outputFD = -1;

    /* Read mode from environment: READY_METRICS_MODE = 0 (disabled), 1 (passive), 2 (hud), 3 (diagnostics) */
    const char *modeEnv = getenv("READY_METRICS_MODE");
    int initialMode = READY_METRICS_MODE_PASSIVE;
    if (modeEnv) {
        if (!strcmp(modeEnv, "0") || !strcasecmp(modeEnv, "disabled")) initialMode = READY_METRICS_MODE_DISABLED;
        else if (!strcmp(modeEnv, "1") || !strcasecmp(modeEnv, "passive")) initialMode = READY_METRICS_MODE_PASSIVE;
        else if (!strcmp(modeEnv, "2") || !strcasecmp(modeEnv, "hud")) initialMode = READY_METRICS_MODE_HUD;
        else if (!strcmp(modeEnv, "3") || !strcasecmp(modeEnv, "diagnostics")) initialMode = READY_METRICS_MODE_DIAGNOSTICS;
    }
    atomic_store(&rmCtx.mode, initialMode);

    /* Output configuration */
    rmCtx.recordingFD = -1;
    const char *fdEnv = getenv("READY_METRICS_OUTPUT_FD");
    if (fdEnv) {
        int fd = atoi(fdEnv);
        if (fd >= 0 && fcntl(fd, F_GETFD) != -1) {
            rmCtx.outputFD = fd;
        }
    }
    const char *pathEnv = getenv("READY_METRICS_OUTPUT");
    if (pathEnv && pathEnv[0] != '\0') {
        if (!strcmp(pathEnv, "-")) {
            rmCtx.outputFD = STDERR_FILENO;
        } else {
            strncpy(rmCtx.outputPath, pathEnv, sizeof(rmCtx.outputPath) - 1);
        }
    }
    const char *recCandidate = getenv("READY_METRICS_RECORDING_PATH");
    if (recCandidate && recCandidate[0] != '\0') {
        strncpy(rmCtx.recordingPath, recCandidate, sizeof(rmCtx.recordingPath) - 1);
    }
    const char *recPath = getenv("READY_METRICS_RECORDING");
    if (recPath && recPath[0] != '\0' && strcmp(recPath, "0") != 0 && strcmp(recPath, "none") != 0) {
        if (strcmp(recPath, "1") != 0) {
            strncpy(rmCtx.recordingPath, recPath, sizeof(rmCtx.recordingPath) - 1);
        }
        if (rmCtx.recordingPath[0] != '\0') {
            rmStartRecordingInternal(rmCtx.recordingPath);
        }
    }

    /* Preallocate HUD pixel buffer so both OpenGL and Metal in-frame HUDs have pixels ready */
    rmCtx.hudWidth = READY_METRICS_HUD_WIDTH;
    rmCtx.hudHeight = READY_METRICS_HUD_HEIGHT;
    rmCtx.hudPixels = (uint8_t *)calloc(rmCtx.hudWidth * rmCtx.hudHeight, 4);
    if (rmCtx.hudPixels) {
        rmCtx.hudSupported = true;
        rmUpdateHudPixels(NULL);
    }

    /* Start background worker thread */
    rmCtx.workerRunning = true;
    pthread_create(&rmCtx.workerThread, NULL, rmWorkerLoop, NULL);
    rmCtx.initialized = true;

    /* Register distributed notifications for real-time mode toggles from Ready preferences */
    if (NSClassFromString(@"NSDistributedNotificationCenter")) {
        [[NSDistributedNotificationCenter defaultCenter] addObserverForName:@"app.ready.metrics.mode-changed"
                                                                     object:nil
                                                                      queue:nil
                                                                 usingBlock:^(NSNotification *n) {
            NSDictionary *ui = n.userInfo;
            if (ui && [ui objectForKey:@"mode"]) {
                int newMode = [[ui objectForKey:@"mode"] intValue];
                ReadyMetricsSetMode((ReadyMetricsMode)newMode);
            }
            if (ui && [ui objectForKey:@"recording"]) {
                BOOL rec = [[ui objectForKey:@"recording"] boolValue];
                if (rec && !atomic_load(&rmCtx.isRecording)) {
                    if (rmCtx.recordingPath[0] != '\0') {
                        rmStartRecordingInternal(rmCtx.recordingPath);
                    }
                } else if (!rec && atomic_load(&rmCtx.isRecording)) {
                    ReadyMetricsStopRecording();
                }
            }
        }];
    }

    /* Register notifications for discontinuity handling */
    if (NSClassFromString(@"NSApplication")) {
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserverForName:NSApplicationDidResignActiveNotification object:nil queue:nil usingBlock:^(NSNotification *n){
            (void)n;
            ReadyMetricsRecordDiscontinuity("app_resigned_active");
        }];
        [nc addObserverForName:NSApplicationDidBecomeActiveNotification object:nil queue:nil usingBlock:^(NSNotification *n){
            (void)n;
            ReadyMetricsRecordDiscontinuity("app_became_active");
        }];
        [nc addObserverForName:NSApplicationWillHideNotification object:nil queue:nil usingBlock:^(NSNotification *n){
            (void)n;
            ReadyMetricsRecordDiscontinuity("app_hidden");
        }];
        [nc addObserverForName:NSApplicationDidUnhideNotification object:nil queue:nil usingBlock:^(NSNotification *n){
            (void)n;
            ReadyMetricsRecordDiscontinuity("app_unhidden");
        }];
    }
}

void ReadyMetricsInit(void) {
    pthread_once(&rmOnce, rmInitInternal);
}

void ReadyMetricsShutdown(void) {
    if (!rmCtx.initialized) return;
    ReadyMetricsStopRecording();
    rmCtx.workerRunning = false;
    pthread_join(rmCtx.workerThread, NULL);
    if (rmCtx.hudPixels) {
        free(rmCtx.hudPixels);
        rmCtx.hudPixels = NULL;
    }
    if (rmCtx.cachedJSON) {
        free(rmCtx.cachedJSON);
        rmCtx.cachedJSON = NULL;
    }
    rmCtx.initialized = false;
}

#endif /* READY_METRICS_INC */

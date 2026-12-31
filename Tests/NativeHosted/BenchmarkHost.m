// SPDX-License-Identifier: GPL-3.0-only
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import "ReadyHostedView.h"
#include <sys/socket.h>
#include "Benchmark.h"

static RHGHostRef owner;
static uint64_t presented[BenchTotal];
static int endpoint, height;
static unsigned channelCount, maxError, checked;
static uint64_t totalError, checksum = 14695981039346656037ULL;

void beginBenchmark(RHGHostRef host, int socket, int rows) {
  owner = host;
  endpoint = socket;
  height = rows;
}

bool checkBenchmarkSurface(IOSurfaceRef surface, bool compressed, unsigned frame) {
  const size_t width = height * 16 / 9;
  if (!owner || frame >= BenchTotal || !surface || IOSurfaceGetWidth(surface) != width ||
      IOSurfaceGetHeight(surface) != height || IOSurfaceGetPlaneCount(surface) ||
      IOSurfaceGetBytesPerElement(surface) != 4 || IOSurfaceGetBytesPerRow(surface) < width * 4 ||
      IOSurfaceGetBytesPerRow(surface) > IOSurfaceGetAllocSize(surface) / height ||
      IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;
  const uint8_t *base = IOSurfaceGetBaseAddress(surface);
  const float phase = (float)((frame * 13) % 32) / 32.f;
  unsigned worst = 0, sum = 0;
  const unsigned columns = 7, rows = 5, count = rows * columns * 3;
  BOOL alpha = YES;
  if (base) for (unsigned row = 0; row < rows; ++row) {
    for (unsigned col = 0; col < columns; ++col) {
      unsigned x = width * (2 * col + 1) / (columns * 2);
      unsigned y = height * (2 * row + 1) / (rows * 2);
      const uint8_t *pixel = base + y * IOSurfaceGetBytesPerRow(surface) + 4 * x;
      float c = benchChecker(x + .5f, y + .5f, frame);
      int target[] = {benchBlue(x + .5f, y + .5f, c), benchGreen(y + .5f, c, phase),
                      benchRed(x + .5f, c, phase)};
      alpha &= pixel[3] == 255;
      for (int i = 0; i < 3; ++i) {
        unsigned delta = (unsigned)abs(pixel[i] - target[i]);
        sum += delta;
        worst = MAX(worst, delta);
        checksum = (checksum ^ pixel[i]) * 1099511628211ULL;
      }
    }
  }
  if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess || !base) return false;
  if (!alpha || worst > (compressed ? 12 : 0) || sum > (compressed ? count * 4 : 0)) {
    fprintf(stderr, "bad pattern frame=%u maxDelta=%u meanDelta=%.3f alphaValid=%d\n",
            frame, worst, (double)sum/count, alpha);
    return false;
  }
  maxError = MAX(maxError, worst);
  totalError += sum;
  channelCount += count;
  ++checked;
  // This callback runs immediately before the host's present. The next
  // main-queue block can observe only an accepted present or a failure.
  dispatch_async(dispatch_get_main_queue(), ^{
    if (!owner || RHGHostSurfacePresentCount(owner) < frame + 1) return;
    presented[frame] = benchNow();
    if (frame + 1 == BenchTotal) {
      const uint8_t ack = 1;
      send(endpoint, &ack, 1, 0);
    }
  });
  return true;
}

static int order(const void *a, const void *b) {
  uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
  return (x > y) - (x < y);
}
static void stats(const char *label, uint64_t *samples) {
  qsort(samples, BenchCount, sizeof(uint64_t), order);
  double median = (samples[BenchCount/2 - 1] + samples[BenchCount/2]) / 2.e6;
  printf(" %sMedianMs=%.3f %sP95Ms=%.3f", label, median, label, samples[(95 * BenchCount + 99)/100 - 1] / 1.e6);
}

bool reportBenchmark(const char *path) {
  owner = NULL;
  BenchTimes times[BenchTotal];
  if (checked != BenchTotal || recv(endpoint, times, sizeof times, MSG_WAITALL) != sizeof times) return false;
  uint64_t frame[BenchCount], draw[BenchCount], interval[BenchCount];
  for (unsigned i = BenchWarmup; i < BenchTotal; ++i) {
    if (!presented[i - 1] || !times[i].request || times[i].draw < times[i].request ||
        presented[i] < times[i].draw || presented[i] < presented[i - 1]) return false;
    frame[i - BenchWarmup] = presented[i] - times[i].request;
    draw[i - BenchWarmup] = presented[i] - times[i].draw;
    interval[i - BenchWarmup] = presented[i] - presented[i - 1];
  }
  double seconds = (presented[BenchTotal-1] - presented[BenchWarmup-1]) / 1.e9;
  if (seconds <= 0) return false;
  printf("RHG_BENCH route=%s size=%dx%d warmup=%d measured=%d seconds=%.6f hostPresentsPerSecond=%.2f",
         path, height * 16/9, height, BenchWarmup, BenchCount, seconds, BenchCount/seconds);
  stats("frameToPresent", frame);
  stats("drawToPresent", draw);
  stats("presentInterval", interval);
  printf(" checkedPixels=%u maxDelta=%u meanDelta=%.3f checksum=%016llx\n",
         channelCount / 3, maxError, (double)totalError / channelCount, checksum);
  return true;
}

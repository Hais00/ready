// SPDX-License-Identifier: GPL-3.0-only
// The encoded picture of a recording, from the process that encodes on an
// external card to Ready, which adds sound and writes the file. One stream
// socket per recording. Every packet is this header and `bytes` of payload,
// in host byte order. Both ends live on the same Mac.
//
// What Ready relies on, so that one file goes on through every change:
//  1. Pictures are scaled to the size in START, whatever mode the monitor has or gets. Another
//     size or codec in FORMAT begins a second file. An encoder that cannot take the size of
//     START says a smaller one in FORMAT.
//  2. FORMAT comes before the first picture and again whenever the parameter sets change. The
//     picture after it is a key picture.
//  3. No picture refers to a later one, and pts_ns never goes back.
//  4. A picture that stays on the monitor is repeated at least once a second.
//  5. END follows STOP within two seconds. Ready does not wait longer.
//  6. In AV1 every OBU has its size field, and FORMAT holds the sequence header.
#ifndef READY_RECORDING_STREAM_H
#define READY_RECORDING_STREAM_H

#include <stdint.h>

#define READY_RECORDING_MAGIC 0x52594452u /* "RDYR" */
#define READY_RECORDING_VERSION 1u
#define READY_RECORDING_MAX_PACKET (32u << 20)

enum {
    /* Ready to encoder. */
    READY_RECORDING_START = 1, /* width, height: the size of the file; codec: preferred, 0 for any;
                                  duration_ns: the shortest time between two pictures;
                                  payload: uint32_t bits per second, 0 for automatic */
    READY_RECORDING_STOP = 2,  /* finish what was captured, then END */
    /* Encoder to Ready. */
    READY_RECORDING_FORMAT = 16, /* codec, width, height; payload: Annex B parameter sets (OBUs for AV1) */
    READY_RECORDING_PICTURE = 17, /* one access unit in decode order, Annex B (OBUs for AV1) */
    READY_RECORDING_END = 18,    /* clean end after STOP */
    READY_RECORDING_ERROR = 19,  /* payload: UTF-8 reason for the log; the stream is over */
};
enum { READY_RECORDING_H264 = 1, READY_RECORDING_HEVC = 2, READY_RECORDING_AV1 = 3 };
enum {
    READY_RECORDING_KEY = 1u << 0,     /* a decoder can start here */
    READY_RECORDING_DROPPED = 1u << 1, /* pictures were skipped before this one: the encoder was busy */
};

typedef struct ReadyRecordingPacket {
    uint32_t magic;
    uint16_t version, kind;
    uint32_t flags, codec;
    uint32_t width, height;
    uint32_t bytes, reserved;
    uint64_t pts_ns; /* CLOCK_UPTIME_RAW when the picture reached the screen */
    uint64_t duration_ns;
} ReadyRecordingPacket;
_Static_assert(sizeof(ReadyRecordingPacket) == 48, "Ready recording protocol");

#endif

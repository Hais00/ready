// SPDX-License-Identifier: GPL-3.0-only
/* Opening conversation with a Switch pad, on the control thread. The order is that
 * of Linux hid-nintendo: over USB the pad is silent until the handshake, over
 * Bluetooth it sends short reports until it is told otherwise. */
#include "ready_service_private.h"

#include <mach/mach_time.h>

static uint64_t ticks(uint64_t ms) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return ms * 1000000ull * base.denom / base.numer;
}

void ready_switch_reply(ready_device *device, const uint8_t *report, size_t size) {
    ready_replies *replies = &device->replies;
    if (!atomic_load_explicit(&replies->waiting, memory_order_relaxed)) return;
    uint32_t head = atomic_load_explicit(&replies->head, memory_order_relaxed);
    if (size > 64) size = 64;
    replies->ring[head % READY_REPLIES].size = (uint8_t)size;
    memcpy(replies->ring[head % READY_REPLIES].data, report, size);
    atomic_store_explicit(&replies->head, head + 1, memory_order_release);
    ready_wake(&replies->head);
}

/* Sends and waits for the answer that starts with `match` at `offset`. The pads lose
 * a command now and then: one more try, as every driver does. */
static bool ask(ready_device *device, const uint8_t *command, size_t size, size_t offset, const uint8_t *match, size_t match_size,
                int tries, uint8_t answer[64]) {
    ready_replies *replies = &device->replies;
    while (tries--) {
        uint32_t next = atomic_load(&replies->head);
        atomic_store(&replies->waiting, 1);
        uint8_t packet[64] = {0};
        pthread_mutex_lock(&device->io);
        memcpy(packet, command, size);
        if (packet[0] == 0x01) packet[1] = device->output_state.sequence++ & 15;
        IOReturn sent = ready_device_output(device, packet, device->decoder.transport == READY_TRANSPORT_BLUETOOTH ? 49 : 64);
        pthread_mutex_unlock(&device->io);
        uint64_t now = mach_absolute_time(), end = now + ticks(150);
        while (!sent && now < end) {
            uint32_t head = atomic_load_explicit(&replies->head, memory_order_acquire);
            if (next == head) {
                ready_wait(&replies->head, head, 5000000, false);
                now = mach_absolute_time();
                continue;
            }
            uint8_t data[64];
            uint8_t length = replies->ring[next % READY_REPLIES].size;
            memcpy(data, replies->ring[next % READY_REPLIES].data, 64);
            next++;
            if (length < offset + match_size || memcmp(data + offset, match, match_size)) continue;
            memset(data + length, 0, 64u - length);
            memcpy(answer, data, 64);
            atomic_store(&replies->waiting, 0);
            return true;
        }
        atomic_store(&replies->waiting, 0);
        if (sent) return false;
    }
    return false;
}

static bool usb(ready_device *device, uint8_t command, int tries) {
    uint8_t answer[64];
    return ask(device, (const uint8_t[]){ 0x80, command }, 2, 0, (const uint8_t[]){ 0x81, command }, 2, tries, answer);
}

/* Subcommand, with the rumble at rest that every such report carries. */
static bool tell(ready_device *device, uint8_t command, const uint8_t *data, size_t size, uint8_t answer[64]) {
    uint8_t packet[32] = { 0x01, 0, 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, command };
    memcpy(packet + 11, data, size);
    /* Answer: 0x21, state, then acknowledge at 13, command at 14, data from 15. */
    uint8_t match[6] = { command };
    size_t match_size = 1;
    if (command == 0x10) { memcpy(match + 1, data, 5); match_size = 6; } /* memory: the same address and length */
    return ask(device, packet, 11 + size, 14, match, match_size, 2, answer) && answer[0] == 0x21 && answer[13] & 0x80;
}

static bool memory(ready_device *device, uint16_t address, uint8_t size, uint8_t *out) {
    uint8_t answer[64];
    if (!tell(device, 0x10, (const uint8_t[]){ (uint8_t)address, (uint8_t)(address >> 8), 0, 0, size }, 5, answer)) return false;
    memcpy(out, answer + 20, size);
    return true;
}

static void calibrate(ready_device *device, ready_decoder *decoder) {
    uint8_t user[22], factory[24];
    bool marked[2] = {0};
    if (memory(device, 0x8010, 22, user)) {          /* what the owner calibrated on the console */
        for (int stick = 0; stick < 2; stick++) {
            const uint8_t *p = user + 11 * stick;
            marked[stick] = p[0] == 0xb2 && p[1] == 0xa1 && ready_switch_stick_calibration(decoder, stick, p + 2);
        }
    }
    if ((!marked[0] || !marked[1]) && memory(device, 0x603d, 18, factory))
        for (int stick = 0; stick < 2; stick++) if (!marked[stick]) ready_switch_stick_calibration(decoder, stick, factory + 9 * stick);
    uint8_t motion[26];
    if (memory(device, 0x8026, 26, motion) && motion[0] == 0xb2 && motion[1] == 0xa1 && ready_switch_motion_calibration(decoder, motion + 2)) return;
    if (memory(device, 0x6020, 24, factory)) ready_switch_motion_calibration(decoder, factory);
}

ready_switch_result ready_switch_handshake(ready_device *device, ready_decoder *decoder) {
    ready_switch_result result = {0};
    uint8_t answer[64];
    ready_switch_default(decoder);
    if (device->decoder.transport != READY_TRANSPORT_BLUETOOTH && usb(device, 0x02, 2)) {
        result.answered = true;
        usb(device, 0x03, 1);                        /* faster link to the radio chip; some pads ignore it */
        usb(device, 0x02, 2);
        pthread_mutex_lock(&device->io);             /* stay on USB: this one has no answer */
        ready_device_output(device, (const uint8_t[64]){ 0x80, 0x04 }, 64);
        pthread_mutex_unlock(&device->io);
    }
    bool licensed = false;
    if (tell(device, 0x02, NULL, 0, answer)) {
        result.answered = true;
        licensed = answer[17] == 0x06;
        memcpy(result.address, answer + 19, 6);
        for (int i = 0; i < 6; i++) if (result.address[i] && result.address[i] != 0xff) result.has_address = true;
    } else if (!result.answered) return result;      /* nobody there: do not wait for every command */
    /* Licensed pads may keep other things at these addresses. */
    if (!licensed) calibrate(device, decoder);
    tell(device, 0x40, (const uint8_t[]){ 0x01 }, 1, answer); /* motion */
    tell(device, 0x48, (const uint8_t[]){ 0x01 }, 1, answer); /* rumble */
    tell(device, 0x03, (const uint8_t[]){ 0x30 }, 1, answer); /* full reports */
    return result;
}

/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The exclusive USB path of the Sony pads (READY_PATH_USB in ready_link.c).
 *
 * With exclusive access a DualSense, DualSense Edge or DualShock 4 on USB is held
 * whole by Ready's root helper: macOS's driver lets go of it (no pad audio while it
 * is held), the helper polls it at 1000 Hz and passes every report through the
 * rings of ready_pad_ring.h. The helper is reached over XPC, which lives in the
 * launcher; the launcher gives the service these callbacks at start
 * (ready_input_service_start_with). Every other pad, and a Sony pad on Bluetooth,
 * is seized through HID as before.
 *
 * The callbacks are called on the service's control thread, except `release`,
 * which may come from any thread. `context` must outlive the service.
 */
#ifndef READY_INPUT_USB_H
#define READY_INPUT_USB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *context;
    /* Asks the helper to hold the USB device of the pad at `location` (its
     * kIOHIDLocationIDKey). true: three descriptors that now belong to the service:
     * the shared memory (struct ready_pad_shared), the pipe the helper writes to wake
     * Ready, the pipe Ready writes to wake the helper. false: a short reason for the
     * user in `reason`. May block; should give up after a few seconds. */
    bool (*capture)(void *context, uint32_t location, int *memory, int *wake_read, int *wake_write,
                    char *reason, size_t reason_size);
    /* Gives the device back to macOS. Must not block. */
    void (*release)(void *context, uint32_t location);
    /* A control transfer on endpoint 0 of the held device: `setup` is the 8-byte
     * setup packet (little-endian), `data`/`size` what goes out (SET_REPORT), `in`
     * receives up to `in_size` bytes (GET_REPORT). Returns the bytes received, -1 on
     * failure. Only class requests for Feature reports are expected. May block. */
    long (*control)(void *context, uint32_t location, const uint8_t setup[8], const uint8_t *data, size_t size,
                    uint8_t *in, size_t in_size);
} ready_usb_provider;

#ifdef __cplusplus
}
#endif
#endif

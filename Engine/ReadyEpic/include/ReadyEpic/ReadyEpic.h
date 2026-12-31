// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_EPIC_H
#define READY_EPIC_H

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__)
#define READY_EPIC_API __attribute__((visibility("default")))
#else
#define READY_EPIC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define READY_EPIC_ABI_VERSION 1u

READY_EPIC_API uint32_t ready_epic_abi_version(void);

// Inputs are borrowed only during this blocking call. credentials and options
// are UTF-8 JSON objects; a null, zero length credentials value means absent.
// On return 0, output is a private UTF-8 JSON result or error; release it with
// ready_epic_free. Neither the output nor credentials may be logged. A nonzero
// return indicates that no response could be provided. Calls are independent
// and may run concurrently.
READY_EPIC_API int ready_epic_execute(
    const char* operation, const uint8_t* credentials, size_t credentials_size,
    const uint8_t* options, size_t options_size, uint8_t** output, size_t* output_size);

typedef int (*ready_epic_cancel_callback)(void* context);
typedef void (*ready_epic_progress_callback)(
    void* context, uint64_t written, uint64_t total, uint64_t network);

// network == READY_EPIC_PROGRESS_VERIFYING: installed files are being verified before an
// update; written and total count verified bytes, nothing has been transferred yet.
#define READY_EPIC_PROGRESS_VERIFYING UINT64_MAX
// network == READY_EPIC_PROGRESS_PLANNED_TRANSFER: sent once before writing; total is the
// number of bytes the install will really take from the network.
#define READY_EPIC_PROGRESS_PLANNED_TRANSFER (UINT64_MAX - 1)

// Optional OAuth configuration is a private JSON object. The context and
// callbacks are borrowed for the synchronous request. A nonzero cancellation
// callback result interrupts the request where safe.
READY_EPIC_API int ready_epic_execute_controlled(
    const char* operation, const uint8_t* credentials, size_t credentials_size,
    const uint8_t* options, size_t options_size,
    const uint8_t* oauth_configuration, size_t oauth_configuration_size,
    ready_epic_cancel_callback cancelled, ready_epic_progress_callback progress, void* context,
    uint8_t** output, size_t* output_size);

READY_EPIC_API void ready_epic_free(uint8_t* output, size_t output_size);

#ifdef __cplusplus
}
#endif

#endif

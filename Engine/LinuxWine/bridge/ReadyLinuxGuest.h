// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Diagnostic ABI. One invocation per host process. Keep the module and
// callbacks alive until process exit. Never expose native pointers to Wine.
typedef int32_t (*ReadyLinuxVersionQuery)(uint32_t *version);
typedef int (*ReadyLinuxRun)(int argc, char **argv, ReadyLinuxVersionQuery query);
int ready_linux_guest_v1(int argc, char **argv, ReadyLinuxVersionQuery query);

struct ReadyLinuxVersionResult {
    int32_t status;
    uint32_t version;
};

#ifdef __cplusplus
}
#endif

/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#pragma once
#include "Channel.h"
#include <mach/mach.h>

/* Process-local API for the client. Never link the kernel into the client. */
typedef struct {
    RKJoin join;
    pid_t pid;
    int socket;
    unsigned char *stage;
    uint64_t sequence, sent, received;
    bool closed;
    mach_port_t grants; /* control sessions only */
} RKClient;

#ifdef __cplusplus
extern "C" {
#endif
int rk_join(RKClient *client);
void rk_leave(RKClient *client);
int rk_call(RKClient *client, unsigned op, uint64_t id, uint64_t offset,
            uint64_t size, uint64_t *result);
int rk_bad_request(RKClient *client, unsigned check);
#ifdef __cplusplus
}
#endif

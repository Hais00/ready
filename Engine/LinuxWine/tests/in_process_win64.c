// SPDX-License-Identifier: GPL-3.0-only
#include "ReadyLinuxGuest.h"
#include "ReadyThunk.h"
#include <stdio.h>

// FEX takes the argument from RDI. Its thunk dispatcher performs the return.
__attribute__((sysv_abi)) void query_version(struct ReadyLinuxVersionResult *result);
asm(".text\n.globl query_version\nquery_version:\n.byte 0x0f,0x3f\n"
    ".byte " READY_VERSION_ASM "\n");

int main(void) {
    struct ReadyLinuxVersionResult result = {-1, 0};
    query_version(&result);
    if (result.status || !result.version) return 39;
    printf("READY_WIN64_VERSION=%u\n", result.version);
    return 37;
}

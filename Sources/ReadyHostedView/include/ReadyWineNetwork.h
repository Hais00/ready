// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ReadyWineNetworkPage ReadyWineNetworkPage;

// PATH is in a new private directory. Readers map this file read-only.
// Do not replace or truncate it while a Wine process holds the mapping.
ReadyWineNetworkPage *ReadyWineNetworkCreate(const char *path);
void ReadyWineNetworkSetInterface(ReadyWineNetworkPage *page, uint32_t index);
void ReadyWineNetworkClose(ReadyWineNetworkPage *page);

#ifdef __cplusplus
}
#endif

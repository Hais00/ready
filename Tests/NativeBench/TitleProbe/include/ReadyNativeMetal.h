// SPDX-License-Identifier: GPL-3.0-only
// Stand-in for the header of the same name, only for the programs of TitleProbe. They have nothing of
// Ready in them: a scene that asks for Ready's device gets none and uses the system's.
#pragma once
#import <Metal/Metal.h>
static inline id<MTLDevice> RNMHostedDevice(void) { return nil; }
static inline uint64_t RNMTwinBytes(void) { return 0; }

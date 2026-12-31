// SPDX-License-Identifier: GPL-3.0-only
// Only linked into the lab shim. A receipt proves this build was actually loaded.
#define RNP_COMPONENT "lab"
#include "ReadyNativeProfile.h"
#include <stdbool.h>
#include <dlfcn.h>

__attribute__((constructor)) static void labLoaded(void) {
    const uint64_t stamp = RNPNow();
    if (!stamp) return;

    bool (*preserved)(void) = (bool (*)(void))dlsym(RTLD_DEFAULT, "os_custom_x18_abi_enabled");
    // Stamp v2: 0 unknown, 1 regular, 2 preserved. Observe; never switch modes.
    const uint64_t abi = preserved ? (preserved() ? 2 : 1) : 0;
    RNPRecord(50, stamp, stamp, 3, abi, pthread_main_np() != 0, (uint64_t)getpagesize());
    // The launcher cross-checks this process ID with the keeper's timed guest.
    RNPRecord(92, stamp, stamp, (uint64_t)getpid(), sizeof(void *), 0, 0);
    // Nothing follows that would write this row out, and a title can end without the exit that does.
    fflush(rnpStream);
}

/* SPDX-License-Identifier: GPL-3.0-only */
#include "ReadyWindowsHost.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, const char **argv)
{
    const int status = argc > 1 ? ready_prepare_windows_host(argv[0], argv) : 0;
    printf("LAYOUT requested=%d status=%d page=%d\n", argc > 1, status, getpagesize());
    if (status) return 2;
    const uint64_t user = UINT64_C(0x7000000000), kernel = UINT64_C(0x7080000000);
    for (unsigned extra = 4; extra <= 64; extra *= 16) {
        ReadyLKLAddressSpace report = {0};
        const uint64_t bytes = (UINT64_C(256) << 20) + ((uint64_t)extra << 30);
        assert(!ready_probe_lkl_address_space(user, kernel, kernel + bytes, &report));
        assert(!report.overlaps_windows);
        if (!report.reserve_status) assert(!report.release_status);
        printf("LAYOUT_VA extra_gib=%u reserve_kr=%d release_kr=%d collision=%d\n",
               extra, report.reserve_status, report.release_status, report.overlapping_mapping_start != 0);
    }
    return 0;
}

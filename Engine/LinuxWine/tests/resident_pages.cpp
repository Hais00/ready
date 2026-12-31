// SPDX-License-Identifier: GPL-3.0-only
// Check the private 4 KiB variant against the actual staged FEX sources.
#include "CodeValidation.h"
#include <FEXCore/Utils/TypeDefines.h>
#include <cstdio>

int main()
{
    using namespace CodeValidation;
    constexpr uint64_t page = FEXCore::Utils::FEX_HOST_PAGE_SIZE;
    static_assert(page == 4096 && FEXCore::Utils::FEX_HOST_PAGE_SHIFT == 12);
    constexpr uint64_t start = 16 * page;
    for (unsigned i = 0; i < 4; ++i) {
        Reset();
        const auto address = start + i * page;
        if (Validated(start, 4 * page)) return 1;
        unsigned writes = 0;
        while (!NoteWriteFault(address)) if (++writes > 65536) return 2;
        for (unsigned j = 0; j < 4; ++j) {
            if (Validated(start + j * page, page) != (i == j)) return 3;
        }
        if (!Validated(address - 1, 2) || !Validated(address + page - 1, 2) ||
            Validated(address, 0) || Validated(address + page, 1)) return 4;
    }
    Reset();
    if (Validated(start, 4 * page)) return 5;
    std::puts("READY_LINUX_PAGES adjacent=4 crossing=1 reset=1");
}

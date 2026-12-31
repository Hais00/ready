// SPDX-License-Identifier: GPL-3.0-only
// clang -I <Vulkan headers> display-mode.c && ./a.out
#include "../ReadyDisplayMode.h"
#include <stdlib.h>
#define MODE(w, h, rate) {.parameters = {.visibleRegion = {w, h}, .refreshRate = rate}}
#define CHECK(pinned, index) do { const uint32_t got = ready_display_mode_pick(pinned, modes, 6); \
    if (got != (index)) { fprintf(stderr, "%s: %u\n", pinned ? pinned : "none", got); abort(); } } while (0)
int main(void)
{
    const VkDisplayModePropertiesKHR modes[] = {MODE(3840, 2160, 60000), MODE(3840, 2160, 119880), MODE(1920, 1080, 59940),
                                                MODE(3840, 2160, 143982), MODE(1920, 1080, 119880), MODE(1920, 1080, 120000)};
    CHECK(NULL, 3);
    CHECK("", 3);
    CHECK("3840x2160@119.880", 1);
    CHECK("3840x2160@120", 1);
    CHECK("3840x2160@60", 0);
    CHECK("1920x1080", 5);
    CHECK("1920x1080@59.940", 2);
    CHECK("1920x1080@120.000", 5);
    CHECK("3840x2160@165", 3);
    CHECK("1920x1080@144", 5); /* not offered: the highest rate of that size */
    CHECK("2560x1440@144", 3); /* no such size: the default */
    puts("ok display mode");
}

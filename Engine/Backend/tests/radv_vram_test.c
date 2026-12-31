/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only
 * Offline check of what a client's RADV is told to keep in video memory. No card.
 *
 *   clang -std=gnu11 -Wall -Wextra -Werror -IEngine/Backend/src \
 *         Engine/Backend/tests/radv_vram_test.c -o radv_vram_test && ./radv_vram_test */
#include "ready_radv_vram.h"

static int failures;

static void check(int line, const char *shaders, const char *signals, const char *cache, const char *perftest, unsigned device, bool game, const char *expected)
{
    if (shaders) setenv("READY_AMD_SHADER_VRAM", shaders, 1); else unsetenv("READY_AMD_SHADER_VRAM");
    if (signals) setenv("READY_AMD_SIGNAL_VRAM", signals, 1); else unsetenv("READY_AMD_SIGNAL_VRAM");
    if (cache) setenv("READY_AMD_NC_L2", cache, 1); else unsetenv("READY_AMD_NC_L2");
    if (perftest) setenv("RADV_PERFTEST", perftest, 1); else unsetenv("RADV_PERFTEST");
    ready_radv_vram_defaults(device, game);
    const char *got = getenv("RADV_PERFTEST");
    if (expected ? !got || strcmp(got, expected) : got != NULL) {
        ++failures;
        printf("FAIL line %d: %s, expected %s\n", line, got ? got : "(unset)", expected ? expected : "(unset)");
    }
}
#define CHECK(...) check(__LINE__, __VA_ARGS__)

int main(void)
{
    /* By itself only for a game, and only on the listed card. */
    CHECK(NULL, NULL, NULL, NULL, 0x687f, true, "dmashaders,eopvram,ncl2");
    CHECK("", "", "", NULL, 0x687f, true, "dmashaders,eopvram,ncl2");
    CHECK(NULL, NULL, NULL, NULL, 0x687f, false, NULL);
    CHECK(NULL, NULL, NULL, NULL, 0x67df, true, NULL);
    CHECK(NULL, NULL, NULL, NULL, 0x73bf, true, NULL);
    CHECK(NULL, NULL, NULL, NULL, 0, true, NULL);
    /* The user's word comes first, both ways, for each on its own. */
    CHECK("0", NULL, NULL, NULL, 0x687f, true, "eopvram,ncl2");
    CHECK(NULL, "0", NULL, NULL, 0x687f, true, "dmashaders,ncl2");
    CHECK(NULL, NULL, "0", NULL, 0x687f, true, "dmashaders,eopvram");
    CHECK("0", "0", "0", NULL, 0x687f, true, NULL);
    CHECK("1", NULL, NULL, NULL, 0x67df, true, "dmashaders");
    CHECK(NULL, "1", NULL, NULL, 0x67df, true, "eopvram");
    CHECK(NULL, NULL, "1", NULL, 0x67df, true, "ncl2");
    CHECK("1", "1", "1", NULL, 0x73bf, false, "dmashaders,eopvram,ncl2");
    /* What is in RADV_PERFTEST stays, once; a word inside another is not that word. */
    CHECK(NULL, NULL, NULL, "nggc,sam", 0x687f, true, "nggc,sam,dmashaders,eopvram,ncl2");
    CHECK(NULL, NULL, NULL, "dmashaders", 0x687f, true, "dmashaders,eopvram,ncl2");
    CHECK(NULL, NULL, NULL, "eopvram,nggc", 0x687f, true, "eopvram,nggc,dmashaders,ncl2");
    CHECK(NULL, NULL, NULL, "nodmashaders,eopvram2", 0x687f, true, "nodmashaders,eopvram2,dmashaders,eopvram,ncl2");
    CHECK("0", "0", "0", "nggc", 0x687f, true, "nggc");
    CHECK(NULL, NULL, NULL, "", 0x687f, true, "dmashaders,eopvram,ncl2");
    CHECK(NULL, NULL, NULL, "sam,", 0x687f, true, "sam,,dmashaders,eopvram,ncl2");
    /* A value that would not fit is not cut. */
    char large[260], full[256], joined[256];
    memset(large, 'a', sizeof(large) - 1); large[sizeof(large) - 1] = 0;
    CHECK(NULL, NULL, NULL, large, 0x687f, true, large);
    memset(full, 'b', 231); full[231] = 0; /* 231 + ',' + 10 + ',' + 7 + ',' + 4 + the zero = 256 */
    (void)snprintf(joined, sizeof(joined), "%s,dmashaders,eopvram,ncl2", full);
    CHECK(NULL, NULL, NULL, full, 0x687f, true, joined);
    memset(full, 'b', 232); full[232] = 0;
    (void)snprintf(joined, sizeof(joined), "%s,dmashaders,eopvram", full);
    CHECK(NULL, NULL, NULL, full, 0x687f, true, joined);
    printf("RADV_VRAM failures=%d\n", failures);
    return failures != 0;
}

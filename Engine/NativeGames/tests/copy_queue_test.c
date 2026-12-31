/* SPDX-License-Identifier: GPL-3.0-only
 * Offline check of when a native game's RADV is asked for the card's copy engine. No card.
 *
 *   clang -std=gnu11 -Wall -Wextra -Werror -IEngine/NativeGames \
 *         Engine/NativeGames/tests/copy_queue_test.c -o copy_queue_test && ./copy_queue_test */
#include "ReadyNativeCopyQueue.h"

static int failures;

static void check(int line, const char *card, const char *choice, const char *experimental, const char *expected)
{
    if (choice) setenv("READY_AMD_COPY_QUEUE", choice, 1); else unsetenv("READY_AMD_COPY_QUEUE");
    if (experimental) setenv("RADV_EXPERIMENTAL", experimental, 1); else unsetenv("RADV_EXPERIMENTAL");
    const bool asked = ready_native_copy_queue(card);
    const char *got = getenv("RADV_EXPERIMENTAL");
    if ((expected ? !got || strcmp(got, expected) : got != NULL) || asked != (expected && !experimental)) {
        ++failures;
        printf("FAIL line %d: %s, expected %s\n", line, got ? got : "(unset)", expected ? expected : "(unset)");
    }
}
#define CHECK(...) check(__LINE__, __VA_ARGS__)
#define ALL "video_decode,video_encode,transfer_queue"

int main(void)
{
    /* By itself on a listed card only. */
    CHECK("1002:687f", NULL, NULL, ALL);
    CHECK("1002:687f", "", NULL, ALL);
    CHECK("1002:67df", NULL, NULL, NULL);
    CHECK("10de:1e07", NULL, NULL, NULL);
    /* The choice counts for any AMD card, both ways. */
    CHECK("1002:67df", "1", NULL, ALL);
    CHECK("1002:687f", "0", NULL, NULL);
    CHECK("10de:1e07", "1", NULL, NULL);
    /* The user's own value of the driver's option stays. */
    CHECK("1002:687f", NULL, "video_decode", "video_decode");
    CHECK("1002:687f", "1", "", "");
    /* No card, or no card's name. */
    CHECK(NULL, "1", NULL, NULL);
    CHECK("", "1", NULL, NULL);
    CHECK("1002", "1", NULL, NULL);
    printf("NATIVE_COPY_QUEUE failures=%d\n", failures);
    return failures != 0;
}

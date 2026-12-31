// SPDX-License-Identifier: GPL-3.0-only
#ifndef READY_HELD_CODE_H
#define READY_HELD_CODE_H
#include <stddef.h>

/* Keeps in memory the code that answers the player, and the one that runs a Linux game. See Docs/BUSY_DISK.md.
 *
 * When a game needs memory, macOS drops the pages of an app's files first: it can read them again.
 * The next command then waits for the disk Ready runs from, 16 KB at a time and hundreds of times.
 * The pages belong to the file, so one mapping that holds them serves every process that runs it:
 * Ready, the library on the monitor, the owner of the card and a game.
 *
 * macOS refuses to hold a file that any process has loaded as code, even when none of it is in memory
 * (macOS 27, 2026-12-26). So this must run before Ready loads its interface or starts anything. */

typedef struct ReadyHeldCode {
    unsigned files;   /* Programs and libraries found. */
    unsigned refused; /* Of these, the ones that macOS may still take out of memory, in part or whole. */
    size_t bytes;     /* What stays. */
    size_t wanted;    /* What should. */
} ReadyHeldCode;

/* The programs that a command goes through and the app's own libraries that they link. `contents` is the
 * app's Contents folder, without links in it. Returns their number. */
unsigned ready_code_files(const char *contents, void (*found)(void *context, const char *path), void *context);

/* Holds them for the life of this process. Reads them all, with several requests at once. */
ReadyHeldCode ready_hold_code(const char *contents);
#endif

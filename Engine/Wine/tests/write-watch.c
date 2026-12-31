/* SPDX-License-Identifier: GPL-3.0-only */
/* x86_64-w64-mingw32-clang -O2 write-watch.c -o write-watch.exe */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "WRITE_WATCH failed at %d: %s (last error %lu)\n", __LINE__, #expr, GetLastError()); \
    exit(1); } } while (0)

enum { PAGE = 4096, PAGES = 8192, BYTES = PAGE * PAGES };
static uint8_t *base, dirty[PAGES];
static void *addresses[PAGES];
static size_t unit;

static size_t query(unsigned flags, size_t offset, size_t length, size_t capacity)
{
    ULONG_PTR count = capacity;
    ULONG granule = 0;
    CHECK(!GetWriteWatch(flags, base + offset, length, addresses, &count, &granule));
    CHECK(granule == PAGE && count <= capacity);
    return count;
}

static void mark(size_t page, uint8_t value)
{
    /* A store of the current value must still appear in the report. */
    *(volatile uint8_t *)(base + page * PAGE) = value;
    memset(dirty + (page / unit) * unit, 1, unit);
}

static size_t check_window(unsigned flags, size_t offset, size_t length, size_t capacity)
{
    size_t found = query(flags, offset, length, capacity);
    size_t expected = 0, end = (offset + length + PAGE - 1) / PAGE;
    for (size_t i = offset / PAGE; i < end && expected < capacity; ++i) {
        if (!dirty[i]) continue;
        CHECK(expected < found && addresses[expected] == base + i * PAGE);
        ++expected;
        if (flags & WRITE_WATCH_FLAG_RESET) dirty[i] = 0;
    }
    CHECK(expected == found);
    return found;
}

int main(void)
{
    const unsigned reset = WRITE_WATCH_FLAG_RESET;
    const size_t caps[] = {1, 511, 512, 513};
    DWORD old;
    MEMORY_BASIC_INFORMATION info;
    base = VirtualAlloc(NULL, BYTES, MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    CHECK(base != NULL);
    CHECK(!query(0, 0, BYTES, PAGES));
    *(volatile uint8_t *)base = 1;
    unit = query(reset, 0, BYTES, PAGES);
    CHECK(unit == 1 || unit == 4); /* one Windows page or a full 16 KiB host page */
    CHECK(!query(reset, 0, BYTES, PAGES));

    for (size_t i = 0; i < sizeof(caps) / sizeof(*caps); ++i) {
        for (size_t j = 0; j < 5000; j += 7) mark(j, 33);
        mark(PAGES - 1, 12);
        check_window(0, 7, 5001 * PAGE - 13, PAGES);
        CHECK(check_window(reset, 0, BYTES, caps[i]) == caps[i]);
        check_window(0, 0, BYTES, PAGES);
        check_window(reset, 0, BYTES, PAGES);
        CHECK(!query(0, 0, BYTES, PAGES));
    }

    mark(7, 33);
    mark(1023, 99);
    mark(1024, 23);
    check_window(reset, 7 * PAGE + 3, 1, PAGES);
    check_window(0, 0, BYTES, PAGES);
    check_window(reset, 1000 * PAGE + 17, 42 * PAGE - 21, 1);
    check_window(reset, 0, BYTES, PAGES);
    CHECK(!query(0, 0, BYTES, PAGES));

    CHECK(VirtualFree(base + 256 * PAGE, 256 * PAGE, MEM_DECOMMIT));
    mark(5, 2);
    mark(128, 7);
    mark(519, 77);
    check_window(reset, 0, BYTES, PAGES);
    CHECK(VirtualAlloc(base + 256 * PAGE, 256 * PAGE, MEM_COMMIT, PAGE_READWRITE) == base + 256 * PAGE);
    CHECK(!ResetWriteWatch(base, BYTES));
    CHECK(!query(0, 0, BYTES, PAGES));
    mark(431, 5);
    CHECK(check_window(reset, 0, BYTES, PAGES) == unit);
    CHECK(VirtualProtect(base + 256 * PAGE, 256 * PAGE, PAGE_READONLY, &old));
    mark(17, 2);
    mark(514, 3);
    check_window(reset, 0, BYTES, PAGES);
    CHECK(VirtualQuery(base + 256 * PAGE, &info, sizeof(info)) == sizeof(info));
    CHECK(info.Protect == PAGE_READONLY);
    CHECK(VirtualFree(base, 0, MEM_RELEASE));
    printf("WRITE_WATCH passed (%zu Windows pages per fault)\n", unit);
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Validate the launcher's optional DOS letter under the title home lock.
// It can name only the existing read-only /game mount, never a host path.
static inline bool ready_linux_drive_matches(int home, const char *prefix, char letter)
{
    if (letter < 'D' || letter > 'Y') return false;
    const int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int directory = openat(home, prefix, flags);
    if (directory < 0) return false;
    struct stat info;
    int devices = -1;
    if (!fstat(directory, &info) && info.st_uid == geteuid() && !(info.st_mode & 0022))
        devices = openat(directory, "dosdevices", flags);
    close(directory);
    if (devices < 0) return false;
    char name[] = "r::";
    name[0] = (char)(letter + 'a' - 'A');
    bool ok = !fstat(devices, &info) && info.st_uid == geteuid() && !(info.st_mode & 0022) &&
              fstatat(devices, name, &info, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT;
    name[0] = letter;
    ok = ok && fstatat(devices, name, &info, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT;
    name[2] = 0;
    for (int i = 0; ok && i < 2; ++i) {
        if (i == 0) name[0] = (char)(letter + 'a' - 'A');
        else {
            name[0] = letter;
            if (fstatat(devices, name, &info, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT) break;
        }
        char destination[sizeof("/game")];
        ssize_t bytes = readlinkat(devices, name, destination, sizeof(destination));
        ok = bytes == (ssize_t)sizeof("/game") - 1 && !memcmp(destination, "/game", sizeof("/game") - 1);
    }
    close(devices);
    return ok;
}

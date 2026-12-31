// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. No application, Wine server or GPU is started.
#include "../../ReadyLinuxGameDrive.h"
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <initializer_list>

int main()
{
    char path[] = "/private/tmp/ready-drive-XXXXXX";
    assert(mkdtemp(path));
    const int flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
    const int home = open(path, flags);
    assert(home >= 0);
    assert(!mkdirat(home, "prefix", 0700));
    const int prefix = openat(home, "prefix", flags);
    assert(prefix >= 0);
    assert(!mkdirat(prefix, "dosdevices", 0700));
    const int devices = openat(prefix, "dosdevices", flags);
    assert(devices >= 0);
    const auto valid = [&](char letter) { return ready_linux_drive_matches(home, "prefix", letter); };
    assert(!valid('C') && !valid('Z') && !valid('r') && !valid('/') && !valid('R'));
    assert(!symlinkat("/game", devices, "r:"));
    assert(valid('R') && !valid('S'));
    assert(!symlinkat("/dev/other", devices, "r::"));
    assert(!valid('R'));
    assert(!unlinkat(devices, "r::", 0));
    assert(!unlinkat(devices, "r:", 0));
    for (const char *target : {"/game2", "/game/", "/mnt/ready-game", "/", "../other"}) {
        assert(!symlinkat(target, devices, "r:"));
        assert(!valid('R'));
        assert(!unlinkat(devices, "r:", 0));
    }
    assert(!symlinkat("/game", devices, "s:"));
    assert(valid('S'));
    assert(!renameat(prefix, "dosdevices", prefix, "moved"));
    assert(!symlinkat("moved", prefix, "dosdevices"));
    assert(!valid('S'));
    assert(!unlinkat(prefix, "dosdevices", 0));
    assert(!unlinkat(devices, "s:", 0));
    close(devices);
    assert(!unlinkat(prefix, "moved", AT_REMOVEDIR));
    close(prefix);
    assert(!unlinkat(home, "prefix", AT_REMOVEDIR));
    close(home);
    assert(!rmdir(path));
}

// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "ReadyLinuxSession.h"

// Synchronous on the launcher's guest worker. AppKit continues handling
// input, WSD and the overlay. No Qt event loop or OpenPCI device is created.
static int runResidentLinuxApple(
    const char *generation, const void *bytes, size_t count, const void *steamData, size_t length,
    int health, int lifetime, int closeFD, void (*willLaunch)(void *), void *launchContext)
{
    struct stat control{};
    Dl_info image{};
    if (!generation || std::strlen(generation) != 36 || !bytes || !count || count > 1024 * 1024 ||
        bool(steamData) != bool(length) || length > 65536 || closeFD < 0 ||
        fstat(closeFD, &control) || !S_ISFIFO(control.st_mode) || (fcntl(closeFD, F_GETFL) & O_ACCMODE) != O_RDONLY ||
        !dladdr(reinterpret_cast<const void *>(&runResidentLinuxApple), &image) || !image.dli_fname)
        return -EINVAL;
    try {
        const QDir bundle(QFileInfo(QFile::decodeName(image.dli_fname)).canonicalPath() + "/..");
        const QDir contents(bundle.canonicalPath());
        const auto runtime = contents.filePath("Resources/ReadySupport/LinuxWine");
        const auto transport = contents.filePath("Frameworks/libReadyLinuxApple.dylib");
        QFile receipt(runtime + "/runtime.json");
        QFile library(transport);
        QCryptographicHash sha(QCryptographicHash::Sha256);
        if (!receipt.open(QIODevice::ReadOnly) || QFileInfo(transport).canonicalFilePath() != transport ||
            !library.open(QIODevice::ReadOnly) || !sha.addData(&library)) return -ENOENT;
        const auto module = QJsonDocument::fromJson(receipt.readAll()).object()["residentApple"].toObject();
        if (module["apple"].toObject()["abi"].toInt() != 1 ||
            module["signedSHA256"].toString().toLatin1() != sha.result().toHex()) return -EPROTO;
        ReadyLinuxTitle::SteamLink steam;
        if (steamData) {
            steam.payload = QByteArray::fromRawData(static_cast<const char *>(steamData), qsizetype(length));
            steam.health = health;
            steam.lifetime = lifetime;
        }
        ReadyLinuxTitle title(generation, QByteArray::fromRawData(static_cast<const char *>(bytes), qsizetype(count)),
                              contents, steamData ? &steam : nullptr, closeFD);
        auto host = ReadyLinuxSession::load(contents);
        auto enter = reinterpret_cast<ReadyLinuxResidentRun>(dlsym(host, "ready_linux_guest_v2"));
        auto release = reinterpret_cast<ReadyLinuxResidentReserve>(dlsym(host, "ready_linux_guest_release_v2"));
        static void *apple = dlopen(QFile::encodeName(transport).constData(), RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!enter || !release || !apple) return -ENOTSUP;
        using Start = void *(*)(const char *, const char *);
        using Stop = int (*)(void *);
        auto start = reinterpret_cast<Start>(dlsym(apple, "ready_neptune_start_v1"));
        auto stop = reinterpret_cast<Stop>(dlsym(apple, "ready_neptune_stop_v1"));
        if (!start || !stop) return -ENOTSUP;
        const auto dxmt = QFile::encodeName(runtime + "/graphics/dxmt-native.framework/Versions/A/dxmt-native");
        const auto root = QFile::encodeName(runtime + "/rootfs");
        const auto wine = QFile::encodeName(runtime + "/wine");
        ReadyLinuxLaunch call{};
        call.size = sizeof(call);
        call.root = root.constData();
        call.wine = wine.constData();
        call.context = &title;
        call.dispatch = [](void *, ReadyLinuxMessage *) -> int32_t { return -ENOTSUP; };
        auto *server = start(title.socketPath().constData(), dxmt.constData());
        if (!server) return -EIO;
        // DXMT otherwise opens a log in the launcher's working directory.
        // Keep an explicit developer choice intact and restore the default
        // before any other Wine route can start.
        const bool quiet = !std::getenv("DXMT_LOG_PATH") && !setenv("DXMT_LOG_PATH", "none", 0);
        const auto cancelled = [](void *context) -> int { return static_cast<ReadyLinuxTitle *>(context)->cancelled(); };
        int status = -EIO;
        try { status = title.run(enter, call, cancelled, nullptr, willLaunch, launchContext); }
        catch (...) { status = -EIO; }
        const int connections = stop(server);
        const auto *log = std::getenv("DXMT_LOG_PATH");
        if (quiet && log && !std::strcmp(log, "none")) unsetenv("DXMT_LOG_PATH");
        const int released = release();
        if (!status && connections <= 0) status = -EIO;
        std::fprintf(stderr, "READY_LINUX_APPLE pid=%d status=%d release=%d\n", getpid(), status, released);
        return released ? released : status;
    } catch (const std::invalid_argument &) {
        return -EINVAL;
    } catch (...) {
        return -EIO;
    }
}

extern "C" __attribute__((visibility("default"))) int ready_resident_linux_apple_v1(
    const char *generation, const void *bytes, size_t count, const void *steamData, size_t length,
    int health, int lifetime, int closeFD)
{
    return runResidentLinuxApple(generation, bytes, count, steamData, length, health, lifetime, closeFD, nullptr, nullptr);
}

extern "C" __attribute__((visibility("default"))) int ready_resident_linux_apple_v2(
    const char *generation, const void *bytes, size_t count, const void *steamData, size_t length,
    int health, int lifetime, int closeFD, void (*willLaunch)(void *), void *launchContext)
{
    return runResidentLinuxApple(generation, bytes, count, steamData, length, health, lifetime, closeFD,
                                 willLaunch, launchContext);
}

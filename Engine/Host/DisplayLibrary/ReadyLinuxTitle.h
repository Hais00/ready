// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "../../LinuxWine/bridge/ReadyLinuxResident.h"
#include "ReadyLinuxRenderTarget.hpp"
#include "ReadyLinuxGraphics.hpp"
#include "../DirectVulkan/ReadyPresentationPolicy.h"
#include "../ReadyLinuxFiles.h"
#include "../ReadyLinuxGameDrive.h"
#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QSaveFile>
#include <QtCore/QUuid>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// A title is constructed by the owner from a private in-memory request.
// No store argument appears in a Darwin command line, log or shell command.
class ReadyLinuxTitle {
public:
    struct SteamLink {
        QByteArray payload;
        int health = -1;
        int lifetime = -1;
    };
private:
    struct Steam {
        int health = -1;
        int lifetime = -1;
        QByteArray directory, client, dotnet, worker, sdk, digest;
        std::vector<QByteArray> environment;
        ~Steam() {
            if (health >= 0) close(health);
            if (lifetime >= 0) close(lifetime);
        }
        bool alive() const {
            if (health < 0 || lifetime < 0) return false;
            pollfd check[] = {{health, POLLIN, 0}, {lifetime, 0, 0}};
            int rc;
            do { rc = poll(check, 2, 0); } while (rc < 0 && errno == EINTR);
            return rc == 0;
        }
    } steam;
    using Open = int (*)(const char *, const char *, const char *, const char *, void **);
    using Release = void (*)(void *);
    Open openLease = nullptr;
    Release releaseLease = nullptr;
    void *lease = nullptr;
    int homeLock = -1;
    QByteArray installation, lockRoot, image, digest, home, sockets, graphics, executable, cwd;
    QString hostWorkingDirectory;
    QJsonObject childReceipt;
    QByteArray residentChild;
    bool prefixGraphics = false;
    char gameDrive = 0;
    std::vector<QByteArray> arguments;
    QString contents;
    const int closeFD;
    const bool apple;
    std::atomic<bool> stopRequested{false};

    QByteArray prefixPath() const { return home + (apple ? "/prefix" : "/prefix-vulkan"); }

    static QString field(const QJsonObject &request, const char *key)
    {
        const auto value = request[key].toString();
        if (value.isEmpty() || value.contains(QChar(0))) throw std::invalid_argument("invalid Linux request");
        return value;
    }

    static QByteArray directory(const QString &path, bool userPrivate)
    {
        const QFileInfo file(path);
        const auto encoded = QFile::encodeName(path);
        struct stat st{};
        if (!file.isAbsolute() || path == "/" || file.canonicalFilePath() != path ||
            lstat(encoded.constData(), &st) || !S_ISDIR(st.st_mode) ||
            (userPrivate && (st.st_uid != geteuid() || (st.st_mode & 077))))
            throw std::invalid_argument("invalid Linux directory");
        return encoded;
    }

    static QByteArray hash(const QString &path)
    {
        return ready_linux_graphics::digest(path);
    }

    void attachSteam(const SteamLink &link, const QString &appID)
    {
        const auto channel = [](int fd, int access) {
            struct stat st{};
            if (fd < 0 || fstat(fd, &st) || !S_ISFIFO(st.st_mode) || st.st_uid != geteuid() ||
                (fcntl(fd, F_GETFL) & O_ACCMODE) != access) return -1;
            return fcntl(fd, F_DUPFD_CLOEXEC, 10);
        };
        steam.health = channel(link.health, O_RDONLY);
        steam.lifetime = channel(link.lifetime, O_WRONLY);
        if (!steam.alive()) throw std::invalid_argument("missing Steam lifetime");
        const auto data = QJsonDocument::fromJson(link.payload).object();
        const auto sdk = field(data, "sdk");
        const auto account = field(data, "STEAMID");
        const auto ipc = field(data, "steam_master_ipc_name_override");
        if (!appID.toUInt() || QString::number(appID.toUInt()) != appID ||
            field(data, "SteamAppId") != appID || field(data, "SteamGameId") != appID ||
            field(data, "SteamClientLaunch") != "1" || !account.toULongLong() ||
            QString::number(account.toULongLong()) != account || !ipc.startsWith("ReadyNative-") ||
            ipc.size() != 44 || QByteArray::fromHex(ipc.mid(12).toLatin1()).toHex() != ipc.mid(12).toLatin1() ||
            QFile::encodeName(field(data, "prefix")) != prefixPath() ||
            QFile::encodeName(field(data, "sockets")) != sockets ||
            QFile::encodeName(field(data, "image")) != image || field(data, "imageSHA256").toLatin1() != digest ||
            !sdk.startsWith(QFile::decodeName(installation) + "/") ||
            QFileInfo(sdk).fileName().compare("steam_api64.dll", Qt::CaseInsensitive) ||
            QFileInfo(sdk).canonicalFilePath() != sdk || !QFileInfo(sdk).isFile())
            throw std::invalid_argument("Steam session does not match the title");
        steam.sdk = QFile::encodeName(sdk);
        steam.digest = field(data, "sdkSHA256").toLatin1();
        steam.directory = directory(field(data, "family"), true);
        steam.client = directory(field(data, "client"), false);
        steam.dotnet = directory(field(data, "dotnet"), false);
        steam.worker = directory(field(data, "worker"), false);
        for (const char *key : {"SteamAppId", "SteamGameId", "SteamClientLaunch", "STEAMID",
                                "steam_master_ipc_name_override"})
            steam.environment.push_back(QByteArray(key) + '=' + field(data, key).toUtf8());
    }

    // Called on the title worker under the verified installation lease.
    // A selector reserves the Linux slot for an actual Wine CreateProcess
    // request. Never replace the authorized store entry with the renderer.
    int selectRenderer(bool childChannel)
    {
        if (apple || !childChannel) return 0;
        const auto choice = qgetenv("READY_DISPLAY_LIBRARY_LINUX_RESIDENT_CHILD");
        const bool automatic = choice.isEmpty() || choice == "auto";
        // ReadyLinuxRun accepts at most 4096 strings. The helper adds
        // the selector and, for joined families, one more argument.
        if (choice == "0" || arguments.size() > (steam.health >= 0 ? 4092u : 4093u)) return 0;
        const auto launcher = QFile::decodeName(image);
        if (automatic) {
            residentChild = ready_linux_target::discover(QFile::decodeName(installation), launcher,
                hostWorkingDirectory);
        } else {
            if (!ready_linux_target::validName(choice)) return -EINVAL;
            const auto sibling = QFileInfo(launcher).dir().filePath(QString::fromLatin1(choice));
            if (sibling.compare(launcher, Qt::CaseInsensitive) && ready_linux_target::win64(sibling))
                residentChild = choice;
        }
        if (residentChild.isEmpty()) return 0; // The original image already runs in the owner.
        const auto version = childReceipt["version"].toInt();
        if (childReceipt.isEmpty() || (version == 1 && steam.health >= 0)) {
            residentChild.clear();
            std::fprintf(stderr, "READY_LINUX_ROUTE child=unavailable fallback=launcher\n");
            return 0;
        }
        if (version != 1 && version != 2) return -EPROTO;
        const auto tools = childReceipt["files"].toObject();
        for (const auto *name : {"ready-child", "ready-filter.exe"}) {
            const auto helper = QFile::decodeName(graphics) + "/" + name;
            const auto expected = tools[name].toString().toLatin1();
            if (expected.size() != 64 || QFileInfo(helper).isSymLink() || hash(helper) != expected)
                return -EPROTO;
        }
        std::fprintf(stderr, "READY_LINUX_ROUTE child=%s family=%s helper=%d\n",
                     automatic ? "auto" : "explicit", steam.health >= 0 ? "joined" : "private", version);
        return 0;
    }

    bool installGraphics(const QString &runtime) const
    {
        return ready_linux_graphics::install(QFile::decodeName(prefixPath()), contents + "/Resources/Engine/windows",
                                             runtime, apple);
    }

    // Ready's XInput (Engine/LinuxWine/xinput) reads the pads from the page beside the input socket,
    // without Wine's chain of processes. The Linux Wine package carries it in place of Wine's own;
    // load order "b" keeps it ahead of a copy of Microsoft's in the game's folder. READY_LINUX_XINPUT=wine
    // leaves the order alone (a game's own copy then goes through Wine's winexinput.sys, as before).
    bool readyInput(const QString &runtime) const
    {
        const char *choice = std::getenv("READY_LINUX_XINPUT");
        if (apple || (choice && !std::strcmp(choice, "wine"))) return false;
        static const char marker[] = "R\0E\0A\0D\0Y\0_\0X\0I\0N\0P\0U\0T\0_\0P\0A\0G\0E\0";
        for (const auto *name : {"xinput1_1.dll", "xinput1_2.dll", "xinput1_3.dll", "xinput1_4.dll", "xinput9_1_0.dll"}) {
            QFile library(runtime + "/wine/lib/wine/x86_64-windows/" + name);
            if (!library.open(QIODevice::ReadOnly) || !library.readAll().contains(QByteArray::fromRawData(marker, sizeof(marker) - 1)))
                return false;
        }
        return true;
    }

public:
    const QByteArray generation;
    bool requestImmediate = false, directDisplay = false, perProcess = false;
    explicit ReadyLinuxTitle(const QByteArray &id, const QByteArray &input, const QDir &bundle,
                             const SteamLink *link = nullptr, int appleCloseFD = -1)
        : closeFD(appleCloseFD), apple(appleCloseFD >= 0), generation(id)
    {
        if (id.size() != 36 || QUuid::fromString(QString::fromLatin1(id)).isNull() || input.size() > 1024 * 1024)
            throw std::invalid_argument("invalid Linux generation or request size");
        const auto request = QJsonDocument::fromJson(input).object();
        if (request["version"].toInt() != 1 || field(request, "generation").toUtf8() != id ||
            !request["arguments"].isArray()) throw std::invalid_argument("invalid Linux generation");
        requestImmediate = !apple && !request["vsync"].toBool(true);
        const auto root = field(request, "installation");
        const auto file = field(request, "image");
        const auto working = field(request, "workingDirectory");
        installation = directory(root, false);
        lockRoot = directory(field(request, "lockRoot"), true);
        home = directory(field(request, "home"), true);
        sockets = directory(field(request, "sockets"), true);
        directory(working, false);
        hostWorkingDirectory = working;
        if (!file.startsWith(root + "/") || !file.endsWith(".exe", Qt::CaseInsensitive) ||
            QFileInfo(file).canonicalFilePath() != file || !QFileInfo(file).isFile() ||
            (working != root && !working.startsWith(root + "/")))
            throw std::invalid_argument("invalid Linux launch image");
        image = QFile::encodeName(file);
        digest = field(request, "imageSHA256").toLatin1();
        if (digest.size() != 64) throw std::invalid_argument("invalid launch image digest");
        const auto store = field(request, "store");
        if (store == "steam" && link) attachSteam(*link, field(request, "appID"));
        else if (store != "epic" || link) throw std::invalid_argument("invalid store authority");
        const auto relative = file.mid(root.size());
        if (relative.contains('\\') || relative.contains(':')) throw std::invalid_argument("invalid Win64 path");
        if (request.contains("gameDrive")) {
            const auto letter = field(request, "gameDrive").toUtf8();
            if (letter.size() != 1 || letter[0] < 'D' || letter[0] > 'Y')
                throw std::invalid_argument("invalid Linux game drive");
            gameDrive = letter[0];
        }
        // Give the Linux loader the absolute path on its read-only mount.
        // Wine resolves it through the checked DOS mapping for Win32 callers.
        executable = "/game" + relative.toUtf8();
        cwd = "/game" + working.mid(root.size()).toUtf8();
        const auto values = request["arguments"].toArray();
        if (values.size() > 4094) throw std::invalid_argument("too many launch arguments");
        for (const auto &arg : values) {
            if (!arg.isString() || arg.toString().contains(QChar(0))) throw std::invalid_argument("invalid launch argument");
            arguments.push_back(arg.toString().toUtf8());
        }
        contents = bundle.canonicalPath();
        const auto runtime = contents + "/Resources/ReadySupport/LinuxWine";
        QFile manifest(runtime + "/runtime.json");
        if (!manifest.open(QIODevice::ReadOnly)) throw std::runtime_error("missing runtime manifest");
        const auto receipt = QJsonDocument::fromJson(manifest.readAll()).object();
        if (receipt.isEmpty()) throw std::runtime_error("invalid runtime manifest");
        if (receipt.contains("prefixGraphics")) {
            const auto tool = receipt["prefixGraphics"].toObject();
            const auto expected = tool["sha256"].toString().toLatin1();
            const auto helper = runtime + "/" READY_LINUX_PREFIX_GRAPHICS;
            if (tool["version"].toInt() != 1 || expected.size() != 64 ||
                QFileInfo(helper).canonicalFilePath() != helper || hash(helper) != expected)
                throw std::runtime_error("invalid Linux prefix tool");
            prefixGraphics = true;
        }
        if (apple) {
            graphics = directory(runtime + "/windows", false);
        } else {
            auto driver = receipt["residentVulkan"].toObject();
            childReceipt = receipt["residentChild"].toObject();
            if (driver["abi"].toInt() != 2 || driver["target"].toString() != "x86_64-linux" ||
                driver["sha256"].toString().size() != 64 ||
                hash(runtime + "/vulkan/libvulkan.so.1") != driver["sha256"].toString().toLatin1())
                throw std::runtime_error("invalid guest Vulkan library");
            graphics = directory(runtime + "/vulkan", false);
        }
        openLease = reinterpret_cast<Open>(dlsym(RTLD_DEFAULT, "ready_linux_installation_open_v1"));
        releaseLease = reinterpret_cast<Release>(dlsym(RTLD_DEFAULT, "ready_linux_installation_release_v1"));
        if (!openLease || !releaseLease) throw std::runtime_error("Linux installation leases unavailable");
    }
    ~ReadyLinuxTitle()
    {
        for (auto &arg : arguments) arg.fill(0);
        if (homeLock != -1) close(homeLock);
        if (lease) releaseLease(lease);
    }
    void cancel() { stopRequested.store(true); }
    bool cancelled() const {
        if (stopRequested.load() || (steam.health >= 0 && !steam.alive())) return true;
        if (!apple) return false;
        pollfd pipe{closeFD, POLLIN, 0};
        const int result = poll(&pipe, 1, 0);
        return result > 0 || (result < 0 && errno != EINTR);
    }
    const QByteArray &socketPath() const { return sockets; }

    int run(ReadyLinuxResidentRun enter, ReadyLinuxLaunch call, int (*isCancelled)(void *),
            ReadyLinuxChildDispatch child = nullptr, void (*willLaunch)(void *) = nullptr,
            void *launchContext = nullptr)
    {
        const auto check = [&] {
            const int code = openLease(installation.constData(), lockRoot.constData(), image.constData(), digest.constData(), &lease);
            if (code || steam.health < 0) return code;
            if (!steam.alive()) return -ECANCELED;
            return openLease(installation.constData(), lockRoot.constData(), steam.sdk.constData(), steam.digest.constData(), &lease);
        };
        if (int status = check()) return status;
        if (cancelled()) return -ECANCELED;
        // A second Ready owner must not initialize or update the same prefix.
        // The lock is on the home itself so a guest cannot unlink a lock file.
        homeLock = open(home.constData(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (homeLock < 0 || flock(homeLock, LOCK_EX | LOCK_NB)) return -errno;
        const auto driveMatches = [&] {
            return !gameDrive || ready_linux_drive_matches(homeLock, apple ? "prefix" : "prefix-vulkan", gameDrive);
        };
        if (!driveMatches()) return -EACCES;
        // Establish the owner's file budget before the first Wine setup or fork.
        // Leave the inherited limit in effect if the OS cannot increase it.
        (void)ready_prepare_linux_files();
        if (const int code = selectRenderer(child != nullptr)) return code;
        const auto prefix = QFile::decodeName(prefixPath());
        const QFileInfo existing(prefix);
        if (existing.isSymLink() || (existing.exists() && (!existing.isDir() || existing.canonicalFilePath() != prefix)))
            return -EINVAL;
        ReadyLinuxSessionPaths paths{sizeof(paths), 0, sockets.constData(), graphics.constData(), "/", isCancelled};
        call.home = home.constData();
        call.title = installation.constData();
        call.session = &paths;
        const char *wineDebug = "WINEDEBUG=-all";
        if (qgetenv("READY_LINUX_WINE_LOADER_ERRORS") == "1")
            wineDebug = "WINEDEBUG=-all,err+module,trace+loaddll";
        if (qgetenv("READY_LINUX_WINE_MAPPING_DIAGNOSTICS") == "1")
            wineDebug = "WINEDEBUG=-all,err+module,warn+module,trace+module,trace+virtual";
        std::vector<const char *> env = {"HOME=/home", "PATH=/opt/wine/bin:/usr/bin:/bin",
            apple ? "WINEPREFIX=/home/prefix" : "WINEPREFIX=/home/prefix-vulkan",
            "WINE_HOST_PAGE_SIZE=4096", wineDebug, "WINE_OBELISK_SOCKET=/run/obelisk/wsd.sock",
            "USER=user", "LOGNAME=user", READY_LINUX_WINE_CTYPE, READY_LINUX_WINE_ARCH};
        if (qgetenv("READY_LINUX_DYNAMIC_LINKER_DIAGNOSTICS") == "1")
            env.push_back("LD_DEBUG=libs,files");
        const auto share = contents + "/Resources/ReadySupport/LinuxWine/wine/share/wine";
        const bool mono = QFileInfo(share + "/mono/wine-mono-10.4.1/bin/libmono-2.0-x86_64.dll").isReadable() ||
                          QFileInfo(share + "/mono/wine-mono-11.3.0/bin/libmono-2.0-x86_64.dll").isReadable();
        const bool gecko = QFileInfo(share + "/gecko/wine-gecko-2.47.4-x86_64/xul.dll").isReadable();
        QByteArray addons = mono ? "mscoree=b" : "mscoree=d";
        addons += gecko ? ";mshtml=b" : ";mshtml=d";
        addons += ";winemenubuilder.exe=d";
        const QByteArray setupOverrides = "WINEDLLOVERRIDES=" + addons;
        const size_t overrides = env.size();
        env.push_back(setupOverrides.constData());
        QByteArray dxvk, vkd3d;
        if (apple) {
            env.insert(env.end(), {"VTEST_SOCKET_NAME=/run/obelisk/vtest.sock", "NPT_DEBUG=force_vtest"});
        } else {
            const auto policy = directDisplay ? ready_linux_kms_policy() : ready_presentation_policy();
            dxvk = "DXVK_CONFIG=dxgi.hideNvidiaGpu = False; dxgi.hideNvkGpu = False; dxgi.hideAmdGpu = False; dxgi.hideIntelGpu = False";
            // Automatic leaves the sync interval to the game: Ready follows the mode DXVK picks from it.
            if (requestImmediate || policy.mode == READY_MODE_IMMEDIATE) dxvk += "; dxgi.syncInterval = 0; dxvk.tearFree = False";
            else if (policy.mode == READY_MODE_MAILBOX) dxvk += "; dxgi.syncInterval = 0; dxvk.tearFree = True";
            else if (policy.mode == READY_MODE_FIFO) dxvk += "; dxgi.syncInterval = 1";
            if (policy.queue) {
                const auto frames = QByteArray::number(policy.queue);
                dxvk += "; dxgi.maxFrameLatency = " + frames + "; d3d9.maxFrameLatency = " + frames;
                vkd3d = "VKD3D_SWAPCHAIN_LATENCY_FRAMES=" + frames;
                env.push_back(vkd3d.constData());
            }
            env.insert(env.end(), {"LD_LIBRARY_PATH=/opt/ready-vulkan", dxvk.constData(),
                "DXVK_LOG_LEVEL=none", "VKD3D_DEBUG=none", "VKD3D_SHADER_CACHE_PATH=Z:\\home"});
            std::fprintf(stderr, "READY_VIDEO linux mode=%s images=%u queue=%u flight=%u async=%u\n",
                         ready_policy_mode_name(policy.mode), policy.images, policy.queue, policy.flight, policy.async_mode);
        }
        const char *setup[] = {"/opt/wine/bin/wine", "reg", "add", "HKCU\\Software\\Wine\\Drivers",
                               "/v", "Graphics", "/t", "REG_SZ", "/d", "obelisk", "/f"};
        const char *profile[] = {"/opt/wine/bin/wine", READY_LINUX_PREFIX_COMMAND, apple ? "apple" : "vulkan"};
        ReadyLinuxSteamLibraries libraries{steam.client.constData(), steam.dotnet.constData(), steam.worker.constData()};
        if (steam.health >= 0) {
            paths.family = steam.directory.constData();
            paths.familyMode = READY_LINUX_FAMILY_JOIN;
            paths.steam = &libraries;
            for (const auto &value : steam.environment) env.push_back(value.constData());
        } else {
            call.envp = env.data();
            call.envc = uint32_t(env.size());
            call.argv = prefixGraphics ? profile : setup;
            call.argc = prefixGraphics ? std::size(profile) : std::size(setup);
            if (int status = enter(&call)) return status;
        }
        if (cancelled()) return -ECANCELED;
        if (!installGraphics(contents + "/Resources/ReadySupport/LinuxWine")) return -EIO;
        const bool directPads = readyInput(contents + "/Resources/ReadySupport/LinuxWine");
        std::fprintf(stderr, "READY_LINUX_XINPUT %s\n", directPads ? "ready" : "wine");
        std::vector<const char *> command;
        if (!residentChild.isEmpty()) {
            if (!child || apple) return -ENOTSUP;
            command.push_back("/opt/ready-vulkan/ready-child");
            if (steam.health >= 0) command.push_back("--shared");
            command.push_back(residentChild.constData());
        } else {
            command = {"/opt/wine/bin/wine"};
        }
        command.push_back(executable.constData());
        for (const auto &arg : arguments) command.push_back(arg.constData());
        // Keep a real Linux parent alive while Wine launchers start other
        // processes. Wine may return before its game child; the shell remains
        // in the LKD family until wineserver has reaped that child. This also
        // preserves the original store launcher and all of its arguments.
        // The first guest process runs inside Ready, and only that one draws
        // without a round trip for each Vulkan call. ready-child supervises
        // from there and then becomes the game, so a shell in front of it
        // would take the game's place.
        if (steam.health < 0 && residentChild.isEmpty()) {
            if (command.size() > 4092) return -E2BIG;
            static constexpr const char *waitForWine =
                "/opt/wine/bin/wineserver -p0 || exit $?; "
                "\"$@\"; ready_status=$?; "
                "/opt/wine/bin/wineserver -w || exit $?; exit \"$ready_status\"";
            std::vector<const char *> supervised = {
                "/bin/sh", "-c", waitForWine, "ready-wine-session"};
            supervised.insert(supervised.end(), command.begin(), command.end());
            command.swap(supervised);
            std::fprintf(stderr, "READY_LINUX_PROCESS supervisor=sh family=private\n");
        }
        QByteArray librariesOverride("WINEDLLOVERRIDES=dxgi,d3d11");
        if (!apple) librariesOverride.append(",d3d10core,d3d9,d3d8,d3d12,d3d12core");
        // Prefer Ready's matching PE architecture. Keep the builtin fallback for
        // helpers and the Apple backend, and Steam native-only.
        librariesOverride.append("=n,b");
        if (directPads) librariesOverride.append(";xinput1_1,xinput1_2,xinput1_3,xinput1_4,xinput9_1_0=b");
        if (steam.health >= 0) librariesOverride.append(";steamclient,steamclient64=n");
        librariesOverride.append(';').append(addons);
        env[overrides] = librariesOverride.constData();
        call.envp = env.data();
        call.envc = uint32_t(env.size());
        paths.cwd = cwd.constData();
        // Only the original application launch can authorize Vulkan
        // descendants. Wine setup, store workers and Apple have no endpoint.
        paths.childVulkan = child;
        paths.perProcess = perProcess;
        call.argv = command.data();
        call.argc = uint32_t(command.size());
        if (int status = check()) return status;
        if (!driveMatches()) return -EACCES;
        if (gameDrive) std::fprintf(stderr, "READY_LINUX_VOLUME drive=%c mount=game\n", gameDrive);
        if (cancelled()) return -ECANCELED;
        if (willLaunch) willLaunch(launchContext);
        return enter(&call);
    }
};

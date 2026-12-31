// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QStringList>
#include <QtCore/QtEndian>
#include <algorithm>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// This is only a selector for Wine's ordinary CreateProcess handoff.
// The original verified store image, arguments and working directory stay
// authoritative. In particular a settings file can never launch anything.
namespace ready_linux_target {
inline bool validName(const QByteArray &name)
{
    return name.size() > 4 && name.size() <= 128 && name.toLower().endsWith(".exe") &&
        name.front() != '.' && name.front() != ' ' &&
        std::all_of(name.begin(), name.end(), [](unsigned char ch) {
            return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                   (ch >= '0' && ch <= '9') || ch == ' ' || ch == '_' || ch == '-' || ch == '.';
        });
}

inline bool regular(QFile &file, const QString &path)
{
    const QFileInfo entry(path);
    if (!entry.isFile() || entry.isSymLink() || entry.canonicalFilePath() != path) return false;
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat s{};
    if (!fstat(fd, &s) && S_ISREG(s.st_mode) &&
        file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) return true;
    ::close(fd);
    return false;
}

inline bool win64(const QString &path)
{
    QFile file;
    if (!regular(file, path)) return false;
    const auto dos = file.read(64);
    if (dos.size() != 64 || !dos.startsWith("MZ")) return false;
    const auto at = qFromLittleEndian<quint32>(dos.constData() + 60);
    if (at < 64 || at > 1024 * 1024 || !file.seek(at)) return false;
    const auto header = file.read(26);
    if (header.size() != 26 || !header.startsWith(QByteArrayView("PE\0\0", 4))) return false;
    const auto word = [&](int offset) { return qFromLittleEndian<quint16>(header.constData() + offset); };
    return word(4) == 0x8664 && (word(22) & 0x2002) == 2 && word(24) == 0x20b;
}

// Read only publisher metadata associated with this entry. No directory
// tree walk, guessing by file size, sibling wildcard or per-title table.
inline QByteArray discover(const QString &root, const QString &image, const QString &working)
{
    QStringList bases{QFileInfo(image).absolutePath(), working, root};
    bases.removeDuplicates();
    QString found;
    for (const auto &base : bases) {
        if (base != root && !base.startsWith(root + '/')) continue;
        for (const auto *directory : {"EasyAntiCheat", "EasyAntiCheat_EOS"}) {
            const auto path = base + '/' + directory + "/Settings.json";
            QFile file;
            if (!regular(file, path)) continue;
            constexpr qsizetype limit = 64 * 1024;
            const auto data = file.read(limit + 1);
            if (data.isEmpty() || data.size() > limit) return {};
            const auto config = QJsonDocument::fromJson(data);
            if (!config.isObject()) return {};
            auto relative = config.object().value("executable").toString();
            relative.replace('\\', '/');
            if (relative.isEmpty() || relative.size() > 1024 || relative.contains(':') ||
                relative.contains(QChar(0)) || relative.startsWith('/') ||
                relative.split('/').contains("..")) return {};
            const auto target = QDir::cleanPath(base + '/' + relative);
            if (!target.startsWith(root + '/') || target.compare(image, Qt::CaseInsensitive) == 0 ||
                QFileInfo(target).fileName().compare(QFileInfo(image).fileName(), Qt::CaseInsensitive) == 0 ||
                !validName(QFileInfo(target).fileName().toUtf8()) || !win64(target)) return {};
            if (!found.isEmpty() && found != target) return {};
            found = target;
        }
    }
    return found.isEmpty() ? QByteArray() : QFileInfo(found).fileName().toUtf8();
}
} // namespace ready_linux_target

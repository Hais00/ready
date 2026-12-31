// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QSaveFile>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ready_linux_graphics {

inline QByteArray digest(const QString &path)
{
    QFile file(path);
    QCryptographicHash sha(QCryptographicHash::Sha256);
    const QFileInfo metadata(path);
    if (!metadata.isFile() || metadata.isSymLink() || !file.open(QIODevice::ReadOnly) || !sha.addData(&file)) return {};
    return sha.result().toHex();
}

inline bool install(const QString &prefix, const QString &windows, const QString &runtime, bool apple)
{
    const auto wine = runtime + "/wine/lib/wine/";
    const auto ledgerPath = prefix + "/.ready-graphics";
    if (QFileInfo(ledgerPath).isSymLink()) return false;
    QHash<QString, QByteArray> ledger;
    QFile ledgerFile(ledgerPath);
    const bool recorded = ledgerFile.exists();
    if (recorded) {
        if (!QFileInfo(ledgerPath).isFile() || !ledgerFile.open(QIODevice::ReadOnly)) return false;
        for (const auto &line : ledgerFile.readAll().split('\n')) {
            const auto fields = line.split(' ');
            if (fields.size() == 2 && fields[1].size() == 64) ledger.insert(QString::fromLatin1(fields[0]), fields[1]);
        }
    }

    struct Library { QString source, target, key; QByteArray wanted; };
    std::vector<Library> pending;
    bool changed = false;
    for (bool wow : {false, true}) {
        if (wow && (apple || !QFileInfo::exists(wine + "i386-windows/ntdll.dll"))) continue;
        const auto system = prefix + (wow ? "/drive_c/windows/syswow64" : "/drive_c/windows/system32");
        if (!QFileInfo(system).isDir() || QFileInfo(system).canonicalFilePath() != system) return false;
        const auto builtin = wine + (wow ? "i386-windows/" : "x86_64-windows/");
        for (const auto *name : {"dxgi.dll", "d3d11.dll", "d3d10core.dll", "d3d9.dll", "d3d8.dll", "d3d12.dll", "d3d12core.dll"}) {
            if (apple && std::strcmp(name, "dxgi.dll") && std::strcmp(name, "d3d11.dll")) continue;
            const auto directory = windows + (!std::strncmp(name, "d3d12", 5) ? "/vkd3d-proton/" : "/dxvk/");
            const auto source = apple ? runtime + "/windows/" + name : directory + (wow ? "x32/" : "x64/") + name;
            const auto target = system + "/" + name;
            const auto key = wow ? QStringLiteral("x32/") + name : QString::fromLatin1(name);
            const auto wanted = digest(source);
            if (wanted.isEmpty() || QFileInfo(target).isSymLink()) return false;
            if (QFileInfo::exists(target)) {
                const auto existing = digest(target);
                if (existing.isEmpty()) return false;
                if (existing == wanted) {
                    changed |= ledger.value(key) != wanted;
                    ledger.insert(key, wanted);
                    continue;
                }
                bool ours = ledger.value(key) == existing;
                // Older builds without a ledger only installed x64 D3D9 and up.
                if (!recorded && !apple && !wow && std::strcmp(name, "d3d8.dll")) {
                    QFile file(target);
                    if (!file.open(QIODevice::ReadOnly)) return false;
                    const auto data = file.readAll();
                    ours = data.contains("DXVK") || data.contains("vkd3d-proton");
                }
                if (!ours && existing != digest(builtin + name)) {
                    std::fprintf(stderr, "READY_LINUX_GRAPHICS kept=%s reason=not-ready-s\n", qPrintable(key));
                    return false;
                }
            }
            pending.push_back({source, target, key, wanted});
        }
    }
    // A custom library in either architecture must not cause a half-updated prefix.
    for (const auto &lib : pending) {
        QFile library(lib.source);
        QSaveFile file(lib.target);
        if (!library.open(QIODevice::ReadOnly) || !file.open(QIODevice::WriteOnly)) return false;
        const auto data = library.readAll();
        if (QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex() != lib.wanted ||
            file.write(data) != data.size() || !file.commit()) return false;
        ledger.insert(lib.key, lib.wanted);
        changed = true;
        std::fprintf(stderr, "READY_LINUX_GRAPHICS installed=%s\n", qPrintable(lib.key));
    }
    if (changed || !recorded) {
        QByteArray text;
        for (auto entry = ledger.cbegin(); entry != ledger.cend(); ++entry)
            text += entry.key().toLatin1() + ' ' + entry.value() + '\n';
        QSaveFile file(ledgerPath);
        if (!file.open(QIODevice::WriteOnly) || file.write(text) != text.size() || !file.commit()) return false;
    }
    return true;
}
} // namespace ready_linux_graphics

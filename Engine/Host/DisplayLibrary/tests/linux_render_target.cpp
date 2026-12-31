// SPDX-License-Identifier: GPL-3.0-only
// Compile with QtCore. No GPU, account, Wine prefix or store is used.
#include "../ReadyLinuxRenderTarget.hpp"
#include <QtCore/QTemporaryDir>
#include <cassert>
#include <cstdio>

int main()
{
    using ready_linux_target::discover;
    QTemporaryDir tmp;
    assert(tmp.isValid());
    const QString root = QDir(tmp.path()).canonicalPath();
    const QString bin = root + "/Bin";
    const QString launcher = bin + "/Store Entry.exe";
    const QString renderer = bin + "/Scene-64.exe";
    const QString config = bin + "/EasyAntiCheat/Settings.json";
    const QString other = root + "/EasyAntiCheat_EOS/Settings.json";
    assert(QDir().mkpath(QFileInfo(config).absolutePath()));
    assert(QDir().mkpath(QFileInfo(other).absolutePath()));
    auto write = [](const QString &path, const QByteArray &data) {
        QFile file(path);
        assert(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        assert(file.write(data) == data.size());
    };
    auto manifest = [&](const QString &path, const QString &name) {
        write(path, QJsonDocument(QJsonObject{{"executable", name}}).toJson());
    };
    QByteArray pe(512, 0);
    pe[0] = 'M'; pe[1] = 'Z'; pe[60] = 100;
    pe[100] = 'P'; pe[101] = 'E';
    qToLittleEndian<quint16>(0x8664, pe.data() + 104);
    qToLittleEndian<quint16>(2, pe.data() + 122);
    qToLittleEndian<quint16>(0x20b, pe.data() + 124);
    write(launcher, pe);
    write(renderer, pe);
    const auto select = [&]{ return discover(root, launcher, root); };
    assert(select().isEmpty()); // A sibling by itself is not a trusted selector.
    manifest(config, "Scene-64.exe");
    assert(select() == "Scene-64.exe");
    assert(discover(root, renderer, root).isEmpty()); // Already the original image.
    manifest(other, "Bin\\Scene-64.exe");
    assert(select() == "Scene-64.exe");
    write(root + "/Other.exe", pe);
    manifest(other, "Other.exe");
    assert(select().isEmpty());
    assert(QFile::remove(other));
    assert(QFile::link(renderer, bin + "/Alias.exe"));
    for (auto relative : {"../Other.exe", "..\\Other.exe", "C:\\game.exe", "/bin/test.exe",
                          "", "Alias.exe", "Store Entry.exe", "missing.exe", "x:stream.exe"}) {
        manifest(config, relative);
        assert(select().isEmpty());
    }
    write(config, "{");
    assert(select().isEmpty());
    write(config, QByteArray(65537, ' '));
    assert(select().isEmpty());
    manifest(config, "Scene-64.exe");
    write(renderer, pe.left(20));
    assert(select().isEmpty());
    auto wrong = pe;
    qToLittleEndian<quint16>(0x14c, wrong.data() + 104);
    write(renderer, wrong);
    assert(select().isEmpty());
    wrong = pe;
    qToLittleEndian<quint16>(0x2002, wrong.data() + 122);
    write(renderer, wrong);
    assert(select().isEmpty());
    write(renderer, pe);
    assert(QFile::rename(config, config + ".other"));
    assert(QFile::link(config + ".other", config));
    assert(select().isEmpty());
    assert(!ready_linux_target::validName(QByteArray(126, 'a') + ".exe"));
    assert(!ready_linux_target::validName(QByteArray("abc\0.exe", 8)));
    std::puts("Automatic Win64 selector passed: metadata, paths, PE type, ambiguity, links and fallback");
}

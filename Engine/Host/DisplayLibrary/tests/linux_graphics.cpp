// SPDX-License-Identifier: GPL-3.0-only
#include "../ReadyLinuxGraphics.hpp"
#include <QtCore/QDir>
#include <QtCore/QTemporaryDir>
#include <cassert>

int main()
{
    using namespace ready_linux_graphics;
    QTemporaryDir tmp;
    assert(tmp.isValid());
    const QString root = QDir(tmp.path()).canonicalPath();
    const QString prefix = root + "/prefix", windows = root + "/windows", runtime = root + "/runtime";
    const QString pe = runtime + "/wine/lib/wine/", system = prefix + "/drive_c/windows/system32/";
    const QString wow = prefix + "/drive_c/windows/syswow64/";
    auto write = [](const QString &path, const QByteArray &data) {
        assert(QDir().mkpath(QFileInfo(path).path()));
        QFile file(path);
        assert(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        assert(file.write(data) == data.size());
    };
    for (bool small : {false, true}) {
        for (const auto *name : {"dxgi.dll", "d3d11.dll", "d3d10core.dll", "d3d9.dll", "d3d8.dll", "d3d12.dll", "d3d12core.dll"}) {
            const QString dir = windows + (!std::strncmp(name, "d3d12", 5) ? "/vkd3d-proton/" : "/dxvk/");
            write(dir + (small ? "x32/" : "x64/") + name, QByteArray(small ? "32" : "64") + name);
            write(pe + (small ? "i386-windows/" : "x86_64-windows/") + name, "builtin");
            write((small ? wow : system) + name, "builtin");
        }
    }
    const auto run = [&] { return install(prefix, windows, runtime, false); };
    const auto ledger = prefix + "/.ready-graphics";
    write(system + "dxgi.dll", "DXVK old");
    assert(run());
    assert(digest(system + "dxgi.dll") == digest(windows + "/dxvk/x64/dxgi.dll"));
    assert(digest(wow + "dxgi.dll") == digest(pe + "i386-windows/dxgi.dll"));
    write(pe + "i386-windows/ntdll.dll", "WoW64");
    write(wow + "d3d12core.dll", "custom");
    write(windows + "/dxvk/x64/dxgi.dll", "next");
    assert(!run());
    assert(digest(system + "dxgi.dll") != digest(windows + "/dxvk/x64/dxgi.dll"));
    write(wow + "d3d12core.dll", "builtin");
    assert(run());
    assert(digest(wow + "d3d8.dll") == digest(windows + "/dxvk/x32/d3d8.dll"));
    assert(digest(wow + "d3d12core.dll") == digest(windows + "/vkd3d-proton/x32/d3d12core.dll"));
    assert(digest(system + "dxgi.dll") == digest(windows + "/dxvk/x64/dxgi.dll"));
    write(windows + "/dxvk/x32/d3d9.dll", "update");
    assert(run());
    assert(digest(wow + "d3d9.dll") == digest(windows + "/dxvk/x32/d3d9.dll"));
    auto manifest = digest(ledger);
    assert(!manifest.isEmpty() && run() && digest(ledger) == manifest);
    assert(QFile::remove(wow + "d3d8.dll"));
    assert(QFile::link(system + "d3d8.dll", wow + "d3d8.dll"));
    assert(!run());
    assert(QFile::remove(ledger) && QFile::link(root + "/absent", ledger));
    assert(!run());
    const auto apple = root + "/apple";
    write(runtime + "/windows/dxgi.dll", "metal");
    write(runtime + "/windows/d3d11.dll", "metal");
    assert(QDir().mkpath(apple + "/drive_c/windows/system32"));
    assert(install(apple, windows, runtime, true));
    assert(!QFileInfo::exists(apple + "/drive_c/windows/system32/d3d9.dll"));
    assert(!QFileInfo::exists(apple + "/drive_c/windows/syswow64"));
}

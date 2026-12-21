// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/FlatpakGl.hpp"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

using namespace RiftHome::App;

namespace
{

void make(const QString &path)
{
    QVERIFY(QDir().mkpath(path));
}

QString versionFile(const QTemporaryDir &dir, const QByteArray &version)
{
    const QString path = dir.filePath(QStringLiteral("version"));
    QFile f(path);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(version + "\n");
    }
    return path;
}

} // namespace

class TestFlatpakGl : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void extensionIds()
    {
        QCOMPARE(nvidiaGlExtensionId(QStringLiteral("620.85.02")), QStringLiteral("org.freedesktop.Platform.GL.nvidia-620-85-02"));
        QCOMPARE(nvidiaGlExtensionId(QStringLiteral("620.85.02"), true), QStringLiteral("org.freedesktop.Platform.GL32.nvidia-620-85-02"));
    }

    //! The 2026-12 case: driver 620.85.02, the user's apps with the 615.78.08 extension only. RiftLinux's words exactly.
    void oldExtensionAfterADriverUpdate()
    {
        QTemporaryDir dir;
        make(dir.filePath(QStringLiteral("user/app/com.stremio.Stremio")));
        make(dir.filePath(QStringLiteral("user/runtime/org.freedesktop.Platform.GL.nvidia-615-78-08")));
        make(dir.filePath(QStringLiteral("system/runtime/org.freedesktop.Platform.GL.default")));
        const FlatpakGlStatus s = flatpakGlStatus(versionFile(dir, "620.85.02"), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system")));
        QVERIFY(!s.ok());
        QCOMPARE(s.title(), QStringLiteral("NVIDIA driver for Flatpak apps"));
        QCOMPARE(s.message(), QStringLiteral("The NVIDIA driver is 620.85.02, but Flatpak apps have the NVIDIA extension for 615.78.08 only (user "
                                             "installation). They then draw without the graphics card (on the CPU, slowly), and Flatpak VR apps or "
                                             "Steam may not start. Install the matching one: flatpak install --user flathub "
                                             "org.freedesktop.Platform.GL.nvidia-620-85-02 org.freedesktop.Platform.GL32.nvidia-620-85-02"));
    }

    //! The matching extension there: fine, and said so.
    void matchingExtension()
    {
        QTemporaryDir dir;
        make(dir.filePath(QStringLiteral("user/app/com.stremio.Stremio")));
        make(dir.filePath(QStringLiteral("user/runtime/org.freedesktop.Platform.GL.nvidia-615-78-08")));
        make(dir.filePath(QStringLiteral("user/runtime/org.freedesktop.Platform.GL.nvidia-620-85-02")));
        const FlatpakGlStatus s = flatpakGlStatus(versionFile(dir, "620.85.02"), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system")));
        QVERIFY(s.ok());
        QCOMPARE(s.message(), QStringLiteral("Flatpak apps have the NVIDIA extension for 620.85.02."));
        QVERIFY(s.commands().isEmpty());
    }

    //! No NVIDIA driver (AMD, Intel), or no Flatpak apps: nothing to say.
    void nothingToCheck()
    {
        QTemporaryDir dir;
        make(dir.filePath(QStringLiteral("user/app/com.stremio.Stremio")));
        QVERIFY(flatpakGlStatus(dir.filePath(QStringLiteral("no-such-file")), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system"))).ok());
        QTemporaryDir empty;
        QVERIFY(flatpakGlStatus(versionFile(empty, "620.85.02"), empty.filePath(QStringLiteral("user")), empty.filePath(QStringLiteral("system"))).ok());
    }

    //! Apps in the system installation without any NVIDIA extension: its command has no --user; apps in both: both
    //! installations named, both commands joined with "; ". The extension in either installation serves both.
    void whichInstallation()
    {
        QTemporaryDir dir;
        make(dir.filePath(QStringLiteral("system/app/org.chromium.Chromium")));
        const FlatpakGlStatus s = flatpakGlStatus(versionFile(dir, "620.85.02"), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system")));
        QCOMPARE(s.commands(), QStringList{QStringLiteral("flatpak install flathub org.freedesktop.Platform.GL.nvidia-620-85-02 "
                                                          "org.freedesktop.Platform.GL32.nvidia-620-85-02")});
        QVERIFY(s.message().contains(QStringLiteral("but Flatpak apps have no NVIDIA extension (system installation).")));
        make(dir.filePath(QStringLiteral("user/app/com.stremio.Stremio")));
        const FlatpakGlStatus both = flatpakGlStatus(versionFile(dir, "620.85.02"), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system")));
        QCOMPARE(both.commands().size(), 2);
        QVERIFY(both.message().contains(QStringLiteral("(user installation and system installation)")));
        QVERIFY(both.message().endsWith(both.commands().join(QStringLiteral("; "))));
        make(dir.filePath(QStringLiteral("system/runtime/org.freedesktop.Platform.GL.nvidia-620-85-02")));
        QVERIFY(flatpakGlStatus(versionFile(dir, "620.85.02"), dir.filePath(QStringLiteral("user")), dir.filePath(QStringLiteral("system"))).ok());
    }
};

QTEST_GUILESS_MAIN(TestFlatpakGl)
#include "tst_flatpakgl.moc"

// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/AppLauncher.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <signal.h>

using RiftHome::App::AppLauncher;

//! Rift Home blocks SIGTERM and SIGINT in every thread (its event loop reads them from a signal file descriptor).
class BlockedStop
{
public:
    BlockedStop()
    {
        sigemptyset(&m_set);
        sigaddset(&m_set, SIGTERM);
        sigaddset(&m_set, SIGINT);
        pthread_sigmask(SIG_BLOCK, &m_set, nullptr);
    }
    ~BlockedStop()
    {
        pthread_sigmask(SIG_UNBLOCK, &m_set, nullptr);
    }

private:
    sigset_t m_set;
};

class TestAppLauncher : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! A program started here has no signal blocked, though Rift Home blocks SIGTERM and SIGINT (started by vfork, Qt
    //! put Rift Home's mask back after the launcher cleared it: programs ignored Leave and a terminal's Ctrl+C).
    void programsHaveNoSignalBlocked()
    {
        const BlockedStop blocked;
        QTemporaryDir logs;
        AppLauncher launcher({QStringLiteral("wayland-test"), logs.path(), QString()});
        launcher.launch(QStringLiteral("grep SigBlk /proc/self/status"));
        const QString log = logs.path() + QStringLiteral("/01-grep.log");
        QString line;
        QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                     QFile file(log);
                                     line = file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).trimmed() : QString();
                                     return !line.isEmpty();
                                 }()),
                                 5000);
        QCOMPARE(line, QStringLiteral("SigBlk:\t0000000000000000"));
    }
    //! Leave: a program asked to quit (SIGTERM) ends at once, well inside the grace time, not killed after it.
    void shutdownEndsAProgramAtOnce()
    {
        const BlockedStop blocked;
        QTemporaryDir logs;
        AppLauncher launcher({QStringLiteral("wayland-test"), logs.path(), QString()});
        qint64 pid = 0;
        launcher.launch(QStringLiteral("sleep 30"), [&pid](qint64 started) {
            pid = started;
        });
        QTRY_VERIFY_WITH_TIMEOUT(pid > 0, 5000);
        bool done = false;
        QElapsedTimer took;
        took.start();
        launcher.shutdown(5000, [&done] {
            done = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 7000);
        QVERIFY2(took.elapsed() < 2000, qPrintable(QStringLiteral("ended after %1 ms").arg(took.elapsed())));
    }
    //! xrizer as a game in Steam's container sees it: the host's /usr is under /run/host there, other folders as they are.
    void xrizerAsTheContainerSeesIt()
    {
        QCOMPARE(AppLauncher::xrizerSeenAs(QStringLiteral("/usr/lib/xrizer")), QStringLiteral("/run/host/usr/lib/xrizer"));
        QCOMPARE(AppLauncher::xrizerSeenAs(QStringLiteral("/opt/xrizer")), QStringLiteral("/opt/xrizer"));
        QCOMPARE(AppLauncher::xrizerSeenAs(QStringLiteral("/srv/games/xrizer")), QStringLiteral("/srv/games/xrizer"));
    }
    //! xrizer found as RiftLinux finds it (riftlinux-setup xrizer path), RIFT_HOME_XRIZER first: OpenVR's paths file in
    //! Rift Home's folder names it, and apps get the file and the folder shared into Steam's container.
    void xrizerFoundAsRiftLinuxFindsIt()
    {
        QTemporaryDir home;
        const QString root = home.path();
        // RiftLinux's runtime file, its client library beside it (Rift Home copies it for Steam's container).
        QVERIFY(QDir().mkpath(root + QStringLiteral("/riftlinux")));
        QFile library(root + QStringLiteral("/riftlinux/libopenxr_monado.so"));
        QVERIFY(library.open(QIODevice::WriteOnly) && library.write("library") > 0);
        library.close();
        QFile manifest(root + QStringLiteral("/riftlinux/openxr_riftlinux.json"));
        QVERIFY(manifest.open(QIODevice::WriteOnly));
        manifest.write(QJsonDocument(QJsonObject{{QStringLiteral("runtime"), QJsonObject{{QStringLiteral("library_path"), QStringLiteral("./libopenxr_monado.so")}}}}).toJson());
        manifest.close();
        // Two xrizer folders: the one riftlinux-setup names, and another for RIFT_HOME_XRIZER.
        const auto xrizer = [&root](const QString &name) {
            const QString folder = root + QLatin1Char('/') + name;
            QDir().mkpath(folder + QStringLiteral("/bin/linux64"));
            QFile client(folder + QStringLiteral("/bin/linux64/vrclient.so"));
            client.open(QIODevice::WriteOnly);
            return QFileInfo(folder).canonicalFilePath();
        };
        const QString named = xrizer(QStringLiteral("share/xrizer"));
        const QString own = xrizer(QStringLiteral("own-xrizer"));
        // A riftlinux-setup that answers as RiftLinux 0.1.8's does.
        QVERIFY(QDir().mkpath(root + QStringLiteral("/bin")));
        QFile setup(root + QStringLiteral("/bin/riftlinux-setup"));
        QVERIFY(setup.open(QIODevice::WriteOnly));
        setup.write(QStringLiteral("#!/bin/sh\n[ \"$1 $2\" = \"xrizer path\" ] && echo '%1' && exit 0\nexit 2\n").arg(named).toUtf8());
        setup.close();
        setup.setPermissions(setup.permissions() | QFileDevice::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", (root + QStringLiteral("/bin:")).toUtf8() + path);
        qputenv("XR_RUNTIME_JSON", manifest.fileName().toUtf8());
        qputenv("RIFT_HOME_STATE_DIR", (root + QStringLiteral("/state")).toUtf8());
        const auto runtimeOf = [](const QString &paths) {
            QFile file(paths);
            return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("runtime")).toArray().first().toString() : QString();
        };
        {
            QTemporaryDir logs;
            AppLauncher launcher({QStringLiteral("wayland-test"), logs.path(), QString()});
            QTRY_VERIFY_WITH_TIMEOUT(!launcher.xrizerPaths().isEmpty(), 10000);
            QCOMPARE(runtimeOf(launcher.xrizerPaths()), named);
            launcher.launch(QStringLiteral("sh -c 'echo \"$VR_PATHREG_OVERRIDE|$PRESSURE_VESSEL_FILESYSTEMS_RO\"'"));
            QString line;
            QTRY_VERIFY_WITH_TIMEOUT(([&] {
                                         QFile log(logs.path() + QStringLiteral("/01-sh.log"));
                                         line = log.open(QIODevice::ReadOnly) ? QString::fromUtf8(log.readAll()).trimmed() : QString();
                                         return !line.isEmpty();
                                     }()),
                                     5000);
            QCOMPARE(line, launcher.xrizerPaths() + QLatin1Char('|') + named);
        }
        {
            qputenv("RIFT_HOME_XRIZER", own.toUtf8());
            QTemporaryDir logs;
            AppLauncher launcher({QStringLiteral("wayland-test"), logs.path(), QString()});
            QVERIFY(!launcher.xrizerPaths().isEmpty());
            QCOMPARE(runtimeOf(launcher.xrizerPaths()), own);
            qputenv("RIFT_HOME_XRIZER", "0");
            AppLauncher none({QStringLiteral("wayland-test"), logs.path(), QString()});
            QVERIFY(none.xrizerPaths().isEmpty());
            qunsetenv("RIFT_HOME_XRIZER");
        }
        qputenv("PATH", path);
        qunsetenv("XR_RUNTIME_JSON");
        qunsetenv("RIFT_HOME_STATE_DIR");
    }
};

QTEST_GUILESS_MAIN(TestAppLauncher)
#include "tst_applauncher.moc"

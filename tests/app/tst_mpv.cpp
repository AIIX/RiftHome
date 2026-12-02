// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/MpvWatcher.hpp"

#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cmath>
#include <cstring>

using namespace RiftHome::App;

namespace
{

//! A pretend mpv's control socket at @p path, listening (accept never blocks).
int listenAt(const QString &path)
{
    const int server = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.toLocal8Bit().constData(), sizeof(address.sun_path) - 1);
    if (::bind(server, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || ::listen(server, 4) != 0) {
        ::close(server);
        return -1;
    }
    return server;
}

//! The connection the watcher made to @p server within @p ms, or -1.
int acceptFrom(int server, int ms)
{
    int client = -1;
    // (qWaitFor, not QTRY_VERIFY: that checks its expression once more, and a second accept finds nothing.)
    (void)QTest::qWaitFor([&] {
        client = ::accept4(server, nullptr, nullptr, SOCK_NONBLOCK);
        return client >= 0;
    }, ms);
    return client;
}

quint64 inode(const QString &path)
{
    struct stat info{};
    return ::stat(path.toLocal8Bit().constData(), &info) == 0 ? quint64(info.st_ino) : 0;
}

int s_leftBehindLines = 0;
QtMessageHandler s_previousHandler = nullptr;

void countLeftBehind(QtMsgType type, const QMessageLogContext &context, const QString &message)
{
    if (message.contains(QLatin1String("refuses connections"))) {
        ++s_leftBehindLines;
    }
    s_previousHandler(type, context, message);
}

} // namespace

class TestMpv : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! HDR10+: the scene peak is the brightest component of maxSCL, a change only when it changes; a component gone
    //! (null: the file ended) no longer counts, all gone is none.
    void hdr10Plus()
    {
        SceneLight light;
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-r"), 395.6));
        QVERIFY(!light.update(QStringLiteral("video-params/scene-max-g"), 206.3));
        QVERIFY(!light.update(QStringLiteral("video-params/scene-max-b"), 204.7));
        QCOMPARE(light.maxNits(), 395.6f);
        QCOMPARE(light.source(), SceneLight::Source::Hdr10Plus);
        // A cut (the lake clip at 9.967 s): the next scene's peak.
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-r"), 980.5));
        QVERIFY(!light.update(QStringLiteral("video-params/scene-max-g"), 935.5));
        QCOMPARE(light.maxNits(), 980.5f);
        QVERIFY(!light.update(QStringLiteral("video-params/scene-max-r"), 980.5)); // the same: no change
        QVERIFY(!light.update(QStringLiteral("video-params/gamma"), QStringLiteral("pq"))); // not followed
        // The file ends: one by one gone, then none.
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-r"), QJsonValue::Null));
        QCOMPARE(light.maxNits(), 935.5f);
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-g"), QJsonValue::Null));
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-b"), QJsonValue::Null));
        QCOMPARE(light.maxNits(), 0.0f);
        QCOMPARE(light.source(), SceneLight::Source::None);
        QVERIFY(!light.update(QStringLiteral("video-params/scene-max-r"), 0.0)); // 0: none either
    }

    /*!
     * Dolby Vision: its level 1 peak and average (PQ) count only while mpv shows Dolby Vision (for other video they are
     * mpv's own measure); HDR10+ comes first where a film has both. The values are a Dolby Vision profile 8.1 test clip's.
     */
    void dolbyVision()
    {
        SceneLight light;
        QVERIFY(!light.update(QStringLiteral("video-params/max-pq-y"), 0.6007)); // HDR10 video: mpv's measure, not taken
        QCOMPARE(light.maxNits(), 0.0f);
        QVERIFY(light.update(QStringLiteral("video-params/colormatrix"), QStringLiteral("dolbyvision")));
        QCOMPARE(light.source(), SceneLight::Source::DolbyVision);
        QVERIFY(std::abs(light.maxNits() - 245.7f) < 0.2f);
        QCOMPARE(light.averageNits(), 0.0f);
        QVERIFY(light.update(QStringLiteral("video-params/avg-pq-y"), 0.4176));
        QVERIFY(std::abs(light.averageNits() - 39.3f) < 0.2f);
        QVERIFY(light.update(QStringLiteral("video-params/max-pq-y"), 0.5971)); // the next frame's
        QVERIFY(std::abs(light.maxNits() - 237.3f) < 0.2f);
        // HDR10+ too: its scene peak, no average.
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-r"), 1000.0));
        QCOMPARE(light.source(), SceneLight::Source::Hdr10Plus);
        QCOMPARE(light.maxNits(), 1000.0f);
        QCOMPARE(light.averageNits(), 0.0f);
        QVERIFY(light.update(QStringLiteral("video-params/scene-max-r"), QJsonValue::Null));
        QCOMPARE(light.source(), SceneLight::Source::DolbyVision);
        // Not Dolby Vision any more (another file): none.
        QVERIFY(light.update(QStringLiteral("video-params/colormatrix"), QStringLiteral("bt.2020-ncl")));
        QCOMPARE(light.maxNits(), 0.0f);
    }

    void pq()
    {
        QVERIFY(std::abs(pqToNits(0.0)) < 1e-6);
        QVERIFY(std::abs(pqToNits(1.0) - 10000.0) < 0.01);
        QVERIFY(std::abs(pqToNits(0.7518) - 1000.0) < 2.0);
        QVERIFY(std::abs(pqToNits(0.5081) - 100.0) < 0.5);
    }

    //! The socket goes on mpv's command line, after the program, unless the command names one itself; other
    //! programs are left alone.
    void commandLine()
    {
        const QString s = QStringLiteral("/run/user/1000/rift-home-mpv-1-1.sock");
        QCOMPARE(withMpvSocket(QStringLiteral("mpv film.mkv"), s), QStringLiteral("mpv --input-ipc-server=/run/user/1000/rift-home-mpv-1-1.sock film.mkv"));
        QCOMPARE(withMpvSocket(QStringLiteral("env A=1 /usr/bin/mpv --fs film.mkv"), s),
                 QStringLiteral("env A=1 /usr/bin/mpv --input-ipc-server=/run/user/1000/rift-home-mpv-1-1.sock --fs film.mkv"));
        QCOMPARE(withMpvSocket(QStringLiteral("mpv --input-ipc-server=/tmp/mine film.mkv"), s), QStringLiteral("mpv --input-ipc-server=/tmp/mine film.mkv"));
        QCOMPARE(withMpvSocket(QStringLiteral("firefox --new-window"), s), QStringLiteral("firefox --new-window"));
        QCOMPARE(withMpvSocket(QStringLiteral("mpvpaper film.mkv"), s), QStringLiteral("mpvpaper film.mkv"));
    }

    /*!
     * A pretend mpv on a real socket: the watcher waits for the socket, takes the pid from the socket's peer (here this
     * process) and follows the scene peak's properties; each change it gets is said with the pid, and 0 when mpv quits
     * (its socket closes).
     */
    void followsAnMpv()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("mpv.sock"));
        MpvWatcher watcher;
        QSignalSpy changes(&watcher, &MpvWatcher::scenePeakChanged);
        watcher.watch(path); // before mpv has made it
        QTest::qWait(300);
        const int server = listenAt(path);
        QVERIFY(server >= 0);
        const int client = acceptFrom(server, 2000);
        QVERIFY(client >= 0);
        QByteArray asked;
        QVERIFY(QTest::qWaitFor([&] {
            char buffer[4096];
            const ssize_t got = ::read(client, buffer, sizeof(buffer));
            if (got > 0) {
                asked.append(buffer, got);
            }
            return asked.count('\n') >= 6;
        }, 2000));
        QVERIFY(asked.contains("video-params/scene-max-r") && asked.contains("video-params/scene-max-b"));
        QVERIFY(asked.contains("video-params/max-pq-y") && asked.contains("video-params/colormatrix"));
        const auto say = [client](const QByteArray &line) {
            const QByteArray l = line + '\n';
            QCOMPARE(::write(client, l.constData(), size_t(l.size())), ssize_t(l.size()));
        };
        say(R"({"event":"property-change","id":1,"name":"video-params/scene-max-r","data":395.6})");
        QTRY_COMPARE(changes.count(), 1);
        QCOMPARE(changes.at(0).at(0).toLongLong(), qint64(::getpid()));
        QCOMPARE(changes.at(0).at(1).toFloat(), 395.6f);
        say(R"({"event":"property-change","id":2,"name":"video-params/scene-max-g","data":980.5})");
        QTRY_COMPARE(changes.count(), 2);
        QCOMPARE(changes.at(1).at(1).toFloat(), 980.5f);
        say(R"({"event":"property-change","id":4,"name":"video-params/max-pq-y","data":0.75})"); // not Dolby Vision: not taken
        QTest::qWait(100);
        QCOMPARE(changes.count(), 2);
        // A cut: the three components at once (as mpv sends them, one by one): one change, the new scene's peak, not
        // the in-between maxima.
        say(R"({"event":"property-change","id":1,"name":"video-params/scene-max-r","data":175.5})"
            "\n"
            R"({"event":"property-change","id":2,"name":"video-params/scene-max-g","data":172.8})"
            "\n"
            R"({"event":"property-change","id":3,"name":"video-params/scene-max-b","data":148.5})");
        QTRY_COMPARE(changes.count(), 3);
        QTest::qWait(100);
        QCOMPARE(changes.count(), 3);
        QCOMPARE(changes.at(2).at(1).toFloat(), 175.5f);
        ::close(client); // mpv quits
        QTRY_COMPARE(changes.count(), 4);
        QCOMPARE(changes.at(3).at(0).toLongLong(), qint64(::getpid()));
        QCOMPARE(changes.at(3).at(1).toFloat(), 0.0f);
        QCOMPARE(changes.at(3).at(2).toFloat(), 0.0f);
        ::close(server);
    }

    //! The live view pauses an mpv that plays and plays it again after; one already paused stays as it was.
    void pausesWhatPlaysAndPlaysItAgain()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("mpv.sock"));
        const int server = listenAt(path);
        QVERIFY(server >= 0);
        MpvWatcher watcher;
        watcher.watch(path);
        const int client = acceptFrom(server, 2000);
        QVERIFY(client >= 0);
        QByteArray heard;
        const auto hear = [&](const QByteArray &what) {
            return QTest::qWaitFor([&] {
                char buffer[4096];
                const ssize_t got = ::read(client, buffer, sizeof(buffer));
                if (got > 0) {
                    heard.append(buffer, got);
                }
                return heard.contains(what);
            }, 2000);
        };
        QVERIFY(hear(R"("observe_property",7,"pause")"));
        const auto say = [client](const QByteArray &line) {
            const QByteArray l = line + '\n';
            QCOMPARE(::write(client, l.constData(), size_t(l.size())), ssize_t(l.size()));
        };
        // Paused already: not touched, nothing to play again.
        say(R"({"event":"property-change","id":7,"name":"pause","data":true})");
        QTest::qWait(100);
        QCOMPARE(watcher.pausePlaying(), 0);
        watcher.resumePaused();
        QTest::qWait(100);
        QVERIFY(!hear("set_property"));
        // Playing: paused, then played again.
        say(R"({"event":"property-change","id":7,"name":"pause","data":false})");
        QTRY_COMPARE(watcher.pausePlaying(), 1);
        QVERIFY(hear(R"({"command":["set_property","pause",true]})"));
        watcher.resumePaused();
        QVERIFY(hear(R"({"command":["set_property","pause",false]})"));
        ::close(client);
        ::close(server);
    }

    //! The scripts folder as mpv finds its configuration: MPV_HOME replaces every other; a legacy ~/.mpv only when
    //! ~/.config/mpv does not exist (older mpvs would stop reading ~/.mpv once it does: it is never made for them).
    void scriptsFolder()
    {
        QTemporaryDir dir;
        const QString home = dir.filePath(QStringLiteral("home")), config = home + QStringLiteral("/.config");
        QCOMPARE(mpvScriptsFolder(QStringLiteral("/m"), config, home), QStringLiteral("/m/scripts"));
        QCOMPARE(mpvScriptsFolder(QString(), config, home), config + QStringLiteral("/mpv/scripts")); // neither: mpv's usual
        QVERIFY(QDir().mkpath(home + QStringLiteral("/.mpv")));
        QCOMPARE(mpvScriptsFolder(QString(), config, home), home + QStringLiteral("/.mpv/scripts")); // legacy only
        QVERIFY(QDir().mkpath(config + QStringLiteral("/mpv")));
        QCOMPARE(mpvScriptsFolder(QString(), config, home), config + QStringLiteral("/mpv/scripts")); // both
        QCOMPARE(mpvScriptsFolder(QStringLiteral("/m"), config, home), QStringLiteral("/m/scripts"));
    }

    //! Written when missing or different (a new Rift Home's), left alone when the same.
    void installsTheScript()
    {
        QTemporaryDir dir;
        const QString folder = dir.filePath(QStringLiteral("mpv/scripts")), file = folder + QStringLiteral("/rift-home.lua");
        QVERIFY(installMpvScript(folder, "-- one\n"));
        QFile f(file);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("-- one\n"));
        f.close();
        const quint64 first = inode(file);
        QVERIFY(installMpvScript(folder, "-- one\n"));
        QCOMPARE(inode(file), first); // not written again
        QVERIFY(installMpvScript(folder, "-- two\n"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("-- two\n"));
    }

    /*!
     * The sockets Rift Home's script makes, found in the runtime folder: only those of Rift Home's own display, each one
     * followed once; one left behind by a killed mpv (refusing connections) is not tried again, a new one at the same
     * place is; an mpv's own socket is reached through the script's link, and only the link is removed after it quits.
     */
    void findsEveryMpv()
    {
        QTemporaryDir dir;
        const QString ours = dir.filePath(QStringLiteral("rift-home-mpv-rift-home-3-101.sock"));
        const QString other = dir.filePath(QStringLiteral("rift-home-mpv-rift-home-4-102.sock")); // another Rift Home's
        const int server = listenAt(ours), otherServer = listenAt(other);
        QVERIFY(server >= 0 && otherServer >= 0);
        MpvWatcher watcher;
        QSignalSpy changes(&watcher, &MpvWatcher::scenePeakChanged);
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3"));
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3")); // the folder changed again: the same mpv
        const int client = acceptFrom(server, 2000);
        QVERIFY(client >= 0);
        QCOMPARE(acceptFrom(server, 300), -1); // followed once
        QCOMPARE(acceptFrom(otherServer, 300), -1);

        // Left behind: a socket nobody listens on.
        const QString dead = dir.filePath(QStringLiteral("rift-home-mpv-rift-home-3-103.sock"));
        const int gone = listenAt(dead);
        QVERIFY(gone >= 0);
        ::close(gone);
        s_leftBehindLines = 0;
        s_previousHandler = qInstallMessageHandler(countLeftBehind);
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3"));
        QTRY_COMPARE_WITH_TIMEOUT(s_leftBehindLines, 1, 3000);
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3"));
        QTest::qWait(1500);
        qInstallMessageHandler(s_previousHandler);
        QCOMPARE(s_leftBehindLines, 1); // not tried again
        QCOMPARE(::unlink(dead.toLocal8Bit().constData()), 0);
        const int again = listenAt(dead); // an mpv at the same place later
        QVERIFY(again >= 0);
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3"));
        const int againClient = acceptFrom(again, 2000);
        QVERIFY(againClient >= 0);

        // An mpv with its own socket: the script's link.
        const QString own = dir.filePath(QStringLiteral("my-mpv.sock"));
        const QString link = dir.filePath(QStringLiteral("rift-home-mpv-rift-home-3-104.sock"));
        const int ownServer = listenAt(own);
        QVERIFY(ownServer >= 0);
        QCOMPARE(::symlink(own.toLocal8Bit().constData(), link.toLocal8Bit().constData()), 0);
        watcher.scanSockets(dir.path(), QStringLiteral("rift-home-3"));
        const int ownClient = acceptFrom(ownServer, 2000);
        QVERIFY(ownClient >= 0);
        const int before = int(changes.count());
        ::close(ownClient); // that mpv quits
        QTRY_COMPARE(changes.count(), before + 1);
        QTRY_VERIFY(!QFileInfo::exists(link) && !QFileInfo(link).isSymLink());
        QVERIFY(QFileInfo::exists(own)); // its own socket is mpv's, never removed

        for (int fd : {client, againClient, server, otherServer, again, ownServer}) {
            ::close(fd);
        }
    }

    /*!
     * The real script in a real mpv (when mpv is installed; no window, no sound): in Rift Home (its display's name) it
     * makes the control socket the watcher finds, with mpv's pid; elsewhere nothing.
     */
    void scriptInRealMpv()
    {
        const QString mpv = QStandardPaths::findExecutable(QStringLiteral("mpv"));
        if (mpv.isEmpty()) {
            QSKIP("mpv is not installed");
        }
        QTemporaryDir dir;
        const QString runtime = dir.filePath(QStringLiteral("run")), mpvHome = dir.filePath(QStringLiteral("mpv"));
        QVERIFY(QDir().mkpath(runtime));
        QFile source(QStringLiteral(RIFT_HOME_SOURCE_DIR "/data/mpv/rift-home.lua"));
        QVERIFY(source.open(QIODevice::ReadOnly));
        QVERIFY(installMpvScript(mpvHome + QStringLiteral("/scripts"), source.readAll()));
        const auto start = [&](QProcess &process, const QString &display) {
            QProcessEnvironment env;
            env.insert(QStringLiteral("PATH"), qEnvironmentVariable("PATH"));
            env.insert(QStringLiteral("HOME"), dir.path());
            env.insert(QStringLiteral("MPV_HOME"), mpvHome);
            env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtime);
            env.insert(QStringLiteral("WAYLAND_DISPLAY"), display);
            process.setProcessEnvironment(env);
            process.start(mpv, {QStringLiteral("--idle=yes"), QStringLiteral("--vo=null"), QStringLiteral("--ao=null"), QStringLiteral("--no-terminal")});
            return process.waitForStarted();
        };
        QProcess elsewhere, inRiftHome;
        QVERIFY(start(elsewhere, QStringLiteral("wayland-0")));
        QVERIFY(start(inRiftHome, QStringLiteral("rift-home-7")));
        const qint64 pid = inRiftHome.processId();
        const QString expected = runtime + QStringLiteral("/rift-home-mpv-rift-home-7-%1.sock").arg(pid);
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(expected), 10000);
        MpvWatcher watcher;
        QSignalSpy changes(&watcher, &MpvWatcher::scenePeakChanged);
        watcher.scanSockets(runtime, QStringLiteral("rift-home-7"));
        QTest::qWait(500);
        QCOMPARE(QDir(runtime).entryList({QStringLiteral("rift-home-mpv-*")}, QDir::System | QDir::Files).size(), 1); // none from the other
        inRiftHome.terminate(); // quits: its socket closes
        QTRY_COMPARE_WITH_TIMEOUT(changes.count(), 1, 10000);
        QCOMPARE(changes.at(0).at(0).toLongLong(), pid); // the socket's peer: mpv itself
        inRiftHome.waitForFinished();
        elsewhere.terminate();
        elsewhere.waitForFinished();
    }
};

QTEST_GUILESS_MAIN(TestMpv)
#include "tst_mpv.moc"

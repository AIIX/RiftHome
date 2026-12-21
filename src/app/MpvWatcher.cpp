// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/MpvWatcher.hpp"

#include "app/FirefoxPrefs.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QSaveFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

Q_LOGGING_CATEGORY(lcMpv, "rifthome.mpv")

namespace
{
//! Which file is at a path: its inode and change time (a new socket at the same path can get the same inode back).
QPair<quint64, qint64> identity(const struct stat &info)
{
    return {quint64(info.st_ino), qint64(info.st_ctim.tv_sec) * 1000000000 + info.st_ctim.tv_nsec};
}
} // namespace

namespace RiftHome::App
{

bool SceneLight::update(const QString &property, const QJsonValue &value)
{
    static const QString rgb[3] = {QStringLiteral("video-params/scene-max-r"), QStringLiteral("video-params/scene-max-g"),
                                   QStringLiteral("video-params/scene-max-b")};
    const std::optional<double> number = value.isDouble() && std::isfinite(value.toDouble()) && value.toDouble() > 0.0 ? std::optional(value.toDouble()) : std::nullopt;
    if (const auto at = std::find(std::begin(rgb), std::end(rgb), property); at != std::end(rgb)) {
        m_rgb[size_t(at - std::begin(rgb))] = number;
    } else if (property == QLatin1String("video-params/max-pq-y")) {
        m_maxPq = number;
    } else if (property == QLatin1String("video-params/avg-pq-y")) {
        m_averagePq = number;
    } else if (property == QLatin1String("video-params/colormatrix")) {
        m_dolbyVision = value.toString() == QLatin1String("dolbyvision");
    } else {
        return false;
    }
    float hdr10Plus = 0.0f;
    for (const std::optional<double> &c : m_rgb) {
        if (c) {
            hdr10Plus = std::max(hdr10Plus, float(*c));
        }
    }
    float max = 0.0f, average = 0.0f;
    Source source = Source::None;
    if (hdr10Plus > 0.0f) {
        max = hdr10Plus;
        source = Source::Hdr10Plus;
    } else if (m_dolbyVision && m_maxPq) {
        max = float(pqToNits(*m_maxPq));
        average = m_averagePq ? float(pqToNits(*m_averagePq)) : 0.0f;
        source = Source::DolbyVision;
    }
    if (max == m_max && average == m_average && source == m_source) {
        return false;
    }
    m_max = max;
    m_average = average;
    m_source = source;
    return true;
}

double pqToNits(double pq)
{
    constexpr double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
    constexpr double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
    const double e = std::pow(std::clamp(pq, 0.0, 1.0), 1.0 / m2);
    return 10000.0 * std::pow(std::max(e - c1, 0.0) / (c2 - c3 * e), 1.0 / m1);
}

QString withMpvSocket(const QString &command, const QString &socket)
{
    const QStringList words = FirefoxPrefs::words(command);
    qsizetype program = 0;
    while (program < words.size() && (words.at(program) == QLatin1String("env") || words.at(program) == QLatin1String("exec")
                                      || (words.at(program).contains(QLatin1Char('=')) && !words.at(program).startsWith(QLatin1Char('-'))))) {
        ++program;
    }
    if (program >= words.size() || QFileInfo(words.at(program)).fileName() != QLatin1String("mpv") || command.contains(QLatin1String("--input-ipc-server"))) {
        return command;
    }
    const qsizetype at = command.indexOf(words.at(program));
    if (at < 0) {
        return command;
    }
    QString out = command;
    out.insert(at + words.at(program).size(), QStringLiteral(" --input-ipc-server=") + socket);
    return out;
}

QString mpvScriptsFolder(const QString &mpvHome, const QString &configHome, const QString &home)
{
    if (!mpvHome.isEmpty()) {
        return mpvHome + QStringLiteral("/scripts");
    }
    const QString config = configHome + QStringLiteral("/mpv");
    const QString legacy = home + QStringLiteral("/.mpv");
    if (!QFileInfo::exists(config) && QFileInfo(legacy).isDir()) {
        return legacy + QStringLiteral("/scripts");
    }
    return config + QStringLiteral("/scripts");
}

bool installMpvScript(const QString &folder, const QByteArray &script)
{
    const QString file = folder + QStringLiteral("/rift-home.lua");
    if (QFile current(file); current.open(QIODevice::ReadOnly) && current.readAll() == script) {
        return true;
    }
    QSaveFile out(file);
    if (!QDir().mkpath(folder) || !out.open(QIODevice::WriteOnly) || out.write(script) != script.size() || !out.commit()) {
        qCWarning(lcMpv).noquote() << "Rift Home's script for mpv could not be written to" << file
                                   << "- only an mpv Rift Home starts gives its scenes' light";
        return false;
    }
    qCInfo(lcMpv).noquote() << "Rift Home's script for mpv written:" << file
                            << "(every mpv shown in Rift Home gives its scenes' light; elsewhere it does nothing)";
    return true;
}

struct MpvWatcher::Connection {
    int fd = -1;
    QString path;
    std::unique_ptr<QSocketNotifier> notifier;
    QByteArray pending;
    qint64 pid = 0;
    SceneLight light;
    SceneLight::Source logged = SceneLight::Source::None; //!< the source the last log line named
    QElapsedTimer sinceLogged;
    int unlogged = 0; //!< Dolby Vision's changes since the last line
    bool paused = true; //!< as it says (its "pause"; none said yet: not playing)
    bool pausedHere = false; //!< paused by pausePlaying()
};

MpvWatcher::MpvWatcher(QObject *parent)
    : QObject(parent)
{
}

MpvWatcher::~MpvWatcher()
{
    for (auto &[fd, c] : m_connections) {
        c->notifier.reset();
        ::close(fd);
    }
}

QString MpvWatcher::newSocketPath()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (dir.isEmpty()) {
        dir = QStringLiteral("/tmp");
    }
    return QStringLiteral("%1/rift-home-mpv-%2-%3.sock").arg(dir).arg(::getpid()).arg(++m_count);
}

void MpvWatcher::watch(const QString &path)
{
    if (m_known.contains(path)) {
        return;
    }
    m_known.insert(path);
    tryConnect(path, 0, 100);
}

void MpvWatcher::followEveryMpv(const QString &display)
{
    const QString runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (runtime.isEmpty() || display.isEmpty()) {
        return;
    }
    auto *folder = new QFileSystemWatcher({runtime}, this);
    connect(folder, &QFileSystemWatcher::directoryChanged, this, [this, runtime, display] {
        scanSockets(runtime, display);
    });
    scanSockets(runtime, display);
}

void MpvWatcher::scanSockets(const QString &dir, const QString &display)
{
    const QStringList found = QDir(dir).entryList({QStringLiteral("rift-home-mpv-%1-*.sock").arg(display)}, QDir::System | QDir::Files);
    for (const QString &name : found) {
        const QString path = dir + QLatin1Char('/') + name;
        struct stat info{};
        if (m_known.contains(path) || ::stat(path.toLocal8Bit().constData(), &info) != 0) {
            continue;
        }
        if (const auto left = m_leftBehind.constFind(path); left != m_leftBehind.cend() && *left == identity(info)) {
            continue; // the same socket, left behind by an mpv that was killed
        }
        m_leftBehind.remove(path);
        m_known.insert(path);
        tryConnect(path, 0, 5); // there already: a moment between mpv making it and listening on it
    }
}

void MpvWatcher::tryConnect(const QString &path, int attempt, int attempts)
{
    const QByteArray name = path.toLocal8Bit();
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (name.size() >= qsizetype(sizeof(address.sun_path))) {
        qCWarning(lcMpv).noquote() << "control socket path too long:" << path;
        return;
    }
    std::memcpy(address.sun_path, name.constData(), size_t(name.size()));
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        return;
    }
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
        ::close(fd);
        // mpv makes its socket a moment after it starts: again in 200 ms.
        if (attempt + 1 < attempts) {
            QTimer::singleShot(200, this, [this, path, attempt, attempts] {
                tryConnect(path, attempt + 1, attempts);
            });
            return;
        }
        m_known.remove(path);
        if (struct stat info{}; ::stat(name.constData(), &info) == 0) {
            m_leftBehind.insert(path, identity(info));
            qCInfo(lcMpv).noquote() << "control socket" << path << "refuses connections: left behind by an mpv that was killed";
        } else {
            qCInfo(lcMpv).noquote() << "no control socket at" << path << "(mpv quit or did not make it)";
        }
        return;
    }
    auto c = std::make_unique<Connection>();
    c->fd = fd;
    c->path = path;
    c->sinceLogged.start();
    c->notifier = std::make_unique<QSocketNotifier>(fd, QSocketNotifier::Read);
    Connection *raw = c.get();
    connect(c->notifier.get(), &QSocketNotifier::activated, this, [this, raw] {
        readFrom(*raw);
    });
    // Its pid, to find its windows: the socket's peer, as the Wayland connection's (mpv's own pid property is its pid
    // inside a container's pid namespace).
    ucred peer{};
    socklen_t length = sizeof(peer);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) == 0) {
        c->pid = peer.pid;
    }
    qCInfo(lcMpv).noquote() << QStringLiteral("mpv %1: following its scenes' light (HDR10+, Dolby Vision) (%2)").arg(c->pid).arg(path);
    m_connections[fd] = std::move(c);
    // The values followed.
    static const char *const properties[] = {"video-params/scene-max-r", "video-params/scene-max-g", "video-params/scene-max-b",
                                             "video-params/max-pq-y",    "video-params/avg-pq-y",    "video-params/colormatrix",
                                             "pause"};
    QByteArray commands;
    for (int i = 0; i < int(std::size(properties)); ++i) {
        commands += QStringLiteral(R"({"command":["observe_property",%1,"%2"]})").arg(i + 1).arg(QLatin1String(properties[i])).toUtf8() + '\n';
    }
    if (::write(fd, commands.constData(), size_t(commands.size())) != commands.size()) {
        qCWarning(lcMpv).noquote() << "could not ask" << path << "for its values";
    }
}

int MpvWatcher::pausePlaying()
{
    static const QByteArray command = R"({"command":["set_property","pause",true]})" "\n";
    int n = 0;
    for (auto &[fd, c] : m_connections) {
        if (!c->paused && ::write(fd, command.constData(), size_t(command.size())) == command.size()) {
            c->pausedHere = true;
            ++n;
        }
    }
    return n;
}

void MpvWatcher::resumePaused()
{
    static const QByteArray command = R"({"command":["set_property","pause",false]})" "\n";
    for (auto &[fd, c] : m_connections) {
        if (c->pausedHere) {
            c->pausedHere = false;
            if (::write(fd, command.constData(), size_t(command.size())) == command.size()) {
                qCInfo(lcMpv).noquote() << QStringLiteral("mpv %1: playing again").arg(c->pid);
            } else {
                qCWarning(lcMpv).noquote() << "could not play" << c->path << "again";
            }
        }
    }
}

void MpvWatcher::setFilm3d(qint64 pid, bool on)
{
    const QByteArray command = on ? QByteArray(R"({"command":["script-message","rift-home-3d","on"]})" "\n")
                                  : QByteArray(R"({"command":["script-message","rift-home-3d","off"]})" "\n");
    for (const auto &[fd, c] : m_connections) {
        if (c->pid == pid && ::write(fd, command.constData(), size_t(command.size())) == command.size()) {
            qCInfo(lcMpv).noquote() << QStringLiteral("mpv %1: shows a 3D film in 3D: %2").arg(pid).arg(on ? QStringLiteral("its controls and subtitles hidden")
                                                                                                          : QStringLiteral("no longer, they show again"));
        }
    }
}

void MpvWatcher::readFrom(Connection &c)
{
    char buffer[16384];
    while (true) {
        const ssize_t got = ::read(c.fd, buffer, sizeof(buffer));
        if (got > 0) {
            c.pending.append(buffer, qsizetype(got));
            continue;
        }
        if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            close(c.fd); // mpv quit
            return;
        }
        break;
    }
    qsizetype end;
    bool changed = false;
    while ((end = c.pending.indexOf('\n')) >= 0) {
        const QByteArray line = c.pending.left(end);
        c.pending.remove(0, end + 1);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (doc.isObject()) {
            changed = handle(c, doc.object()) || changed;
        }
    }
    if (changed) {
        report(c);
    }
}

bool MpvWatcher::handle(Connection &c, const QJsonValue &message)
{
    const QJsonObject o = message.toObject();
    if (o.value(QStringLiteral("event")).toString() != QLatin1String("property-change")) {
        return false;
    }
    if (o.value(QStringLiteral("name")).toString() == QLatin1String("pause")) {
        c.paused = o.value(QStringLiteral("data")).toBool(true);
        return false;
    }
    return c.light.update(o.value(QStringLiteral("name")).toString(), o.value(QStringLiteral("data")));
}

void MpvWatcher::report(Connection &c)
{
    if (c.pid > 0) {
        Q_EMIT scenePeakChanged(c.pid, c.light.maxNits(), c.light.averageNits());
    }
    // Logged: HDR10+'s every change (at cuts) and a change of source; Dolby Vision's at most twice a second.
    ++c.unlogged;
    const SceneLight::Source source = c.light.source();
    if (source != SceneLight::Source::DolbyVision || source != c.logged || c.sinceLogged.elapsed() >= 500) {
        const QString what = source == SceneLight::Source::Hdr10Plus ? QStringLiteral("HDR10+ scene peak %1 nits").arg(double(c.light.maxNits()), 0, 'f', 1)
            : source == SceneLight::Source::DolbyVision
            ? QStringLiteral("Dolby Vision peak %1 nits, average %2 nits (%3 changes)").arg(double(c.light.maxNits()), 0, 'f', 1).arg(double(c.light.averageNits()), 0, 'f', 1).arg(c.unlogged)
            : QStringLiteral("no scene metadata");
        qCInfo(lcMpv).noquote() << QStringLiteral("mpv %1: %2").arg(c.pid).arg(what);
        c.logged = source;
        c.unlogged = 0;
        c.sinceLogged.restart();
    }
}

void MpvWatcher::close(int fd)
{
    const auto it = m_connections.find(fd);
    if (it == m_connections.end()) {
        return;
    }
    std::unique_ptr<Connection> c = std::move(it->second);
    m_connections.erase(it);
    // Called from its own notifier's signal: that one goes once back in the event loop.
    c->notifier->setEnabled(false);
    c->notifier.release()->deleteLater();
    ::close(fd);
    ::unlink(c->path.toLocal8Bit().constData()); // mpv leaves it when killed
    m_known.remove(c->path);
    if (c->pid > 0) {
        qCInfo(lcMpv).noquote() << QStringLiteral("mpv %1: quit").arg(c->pid);
        Q_EMIT scenePeakChanged(c->pid, 0.0f, 0.0f);
    }
}

} // namespace RiftHome::App

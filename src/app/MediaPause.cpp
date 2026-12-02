// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "app/MediaPause.hpp"

#include "app/MpvWatcher.hpp"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QLoggingCategory>

Q_LOGGING_CATEGORY(lcMedia, "rifthome.media")

namespace RiftHome::App
{

namespace
{

const QString kPrefix = QStringLiteral("org.mpris.MediaPlayer2.");
const QString kPath = QStringLiteral("/org/mpris/MediaPlayer2");
const QString kPlayer = QStringLiteral("org.mpris.MediaPlayer2.Player");

void call(const QString &name, const QString &method)
{
    QDBusConnection::sessionBus().asyncCall(QDBusMessage::createMethodCall(name, kPath, kPlayer, method));
}

} // namespace

MediaPause::MediaPause(MpvWatcher *mpv, QObject *parent)
    : QObject(parent)
    , m_mpv(mpv)
{
}

void MediaPause::pause()
{
    const int generation = ++m_generation;
    if (m_mpv) {
        if (const int n = m_mpv->pausePlaying(); n > 0) {
            qCInfo(lcMedia) << "paused" << n << "mpv";
        }
    }
    QDBusConnectionInterface *bus = QDBusConnection::sessionBus().interface();
    if (!bus) {
        return;
    }
    for (const QString &name : bus->registeredServiceNames().value()) {
        if (!name.startsWith(kPrefix)) {
            continue;
        }
        QDBusMessage get = QDBusMessage::createMethodCall(name, kPath, QStringLiteral("org.freedesktop.DBus.Properties"), QStringLiteral("Get"));
        get << kPlayer << QStringLiteral("PlaybackStatus");
        auto *watcher = new QDBusPendingCallWatcher(QDBusConnection::sessionBus().asyncCall(get, 1000), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, name, generation](QDBusPendingCallWatcher *w) {
            w->deleteLater();
            const QDBusPendingReply<QDBusVariant> reply = *w;
            if (generation != m_generation || reply.isError() || reply.value().variant().toString() != QLatin1String("Playing")) {
                return;
            }
            call(name, QStringLiteral("Pause"));
            m_paused.append(name);
            qCInfo(lcMedia).noquote() << "paused" << name.mid(kPrefix.size());
        });
    }
}

void MediaPause::resume()
{
    ++m_generation;
    if (m_mpv) {
        m_mpv->resumePaused();
    }
    for (const QString &name : std::as_const(m_paused)) {
        call(name, QStringLiteral("Play"));
        qCInfo(lcMedia).noquote() << "playing again:" << name.mid(kPrefix.size());
    }
    m_paused.clear();
}

} // namespace RiftHome::App

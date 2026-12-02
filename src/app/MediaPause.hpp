// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QObject>
#include <QStringList>

namespace RiftHome::App
{

class MpvWatcher;

/*!
 * What plays, paused for a while and played again (the live view: the room's own view, nothing else to watch): the media
 * players on Rift Home's session bus (MPRIS: browsers, players) and the mpvs it follows. Only what it paused plays again.
 */
class MediaPause : public QObject
{
    Q_OBJECT

public:
    explicit MediaPause(MpvWatcher *mpv, QObject *parent = nullptr);

    //! Every player that plays now, paused (its name kept).
    void pause();
    //! The ones pause() paused, playing again (the ones gone since: nothing).
    void resume();

private:
    MpvWatcher *m_mpv;
    QStringList m_paused; //!< the bus names of the players paused
    int m_generation = 0; //!< a pause's answers that come after a resume are not acted on
};

} // namespace RiftHome::App

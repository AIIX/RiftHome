// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QJsonValue>
#include <QObject>
#include <QSet>
#include <QString>

#include <array>
#include <map>
#include <memory>
#include <optional>

class QSocketNotifier;
class QTimer;

namespace RiftHome::App
{

/*!
 * The light of the scene on an mpv's screen as the film's own metadata gives it, as mpv reports it:
 * - HDR10+ (SMPTE ST 2094-40): the colourist's maximum for the scene, maxSCL in cd/m² a colour component
 *   (video-params/scene-max-r, -g, -b), changing at scene cuts; the peak is the brightest of the three;
 * - Dolby Vision: its level 1 metadata, a shot's (or frame's) maximum and average in PQ (video-params/max-pq-y,
 *   avg-pq-y), taken only while mpv shows Dolby Vision (video-params/colormatrix "dolbyvision"): for other video
 *   those are mpv's own measure, which the runtime makes itself.
 * HDR10+ first where a film has both. 0 when there is none (no dynamic metadata, the file ended, an older mpv).
 */
class SceneLight
{
public:
    enum class Source { None, Hdr10Plus, DolbyVision };
    //! A change of @p property (others are ignored) to @p value (null: gone). True when the scene's light changed.
    bool update(const QString &property, const QJsonValue &value);
    float maxNits() const
    {
        return m_max;
    }
    float averageNits() const
    {
        return m_average;
    }
    Source source() const
    {
        return m_source;
    }

private:
    std::array<std::optional<double>, 3> m_rgb;
    std::optional<double> m_maxPq, m_averagePq;
    bool m_dolbyVision = false;
    float m_max = 0.0f;
    float m_average = 0.0f;
    Source m_source = Source::None;
};

//! A PQ code value (0-1, SMPTE ST 2084) as cd/m².
double pqToNits(double pq);

/*!
 * @p command with mpv's control socket at @p socket (--input-ipc-server) when it runs mpv and names none itself;
 * unchanged otherwise.
 */
QString withMpvSocket(const QString &command, const QString &socket);

/*!
 * The scripts folder of the user's mpv, as mpv finds its configuration: @p mpvHome (MPV_HOME) when set, which replaces
 * every other; else @p configHome's mpv (XDG_CONFIG_HOME, ~/.config); a legacy ~/.mpv (@p home's) when only that one
 * exists (older mpvs read ~/.mpv only while ~/.config/mpv does not exist: it is never made for them).
 */
QString mpvScriptsFolder(const QString &mpvHome, const QString &configHome, const QString &home);

/*!
 * @p script (Rift Home's script for mpv, data/mpv/rift-home.lua) as @p folder/rift-home.lua: written when missing or
 * different (a new Rift Home's), left alone when the same. False when it could not be written.
 */
bool installMpvScript(const QString &folder, const QByteArray &script);

/*!
 * The control sockets of the mpvs shown in Rift Home: each one's pid (the socket's peer: the same as its Wayland
 * client's) and the light of the scene it shows (SceneLight; scenePeakChanged: the server gives it to that mpv's windows'
 * HDR layers, and the runtime follows the scene's peak as the film was graded instead of measuring it). An mpv Rift
 * Home starts gets its socket on the command line; any other (Stremio's external player, a file manager's) makes one
 * through Rift Home's script for mpv, found in XDG_RUNTIME_DIR. Logged: HDR10+'s every change, Dolby Vision's (which
 * can change every frame) at most twice a second.
 */
class MpvWatcher : public QObject
{
    Q_OBJECT

public:
    explicit MpvWatcher(QObject *parent = nullptr);
    ~MpvWatcher() override;

    //! A new socket path for the next mpv (in XDG_RUNTIME_DIR).
    QString newSocketPath();
    //! Connects to @p path once mpv has made it (tried for 20 s), then follows that mpv until it quits. Once a path.
    void watch(const QString &path);
    /*!
     * Every mpv on Rift Home's display @p display (WAYLAND_DISPLAY), however it was started: XDG_RUNTIME_DIR watched
     * for the sockets Rift Home's script for mpv makes there, rift-home-mpv-<display>-<pid>.sock, each one followed.
     */
    void followEveryMpv(const QString &display);
    /*!
     * @p dir's sockets of mpvs on @p display not followed yet, followed (also from tests, without the folder watcher).
     * One that refuses a connection for a second (mpv was killed, its socket left behind) is not tried again.
     */
    void scanSockets(const QString &dir, const QString &display);
    //! The mpvs that play now, paused (MediaPause): how many.
    int pausePlaying();
    //! The ones pausePlaying() paused, playing again.
    void resumePaused();
    /*!
     * @p pid's mpv shows a 3D film in 3D (each eye its own half of the picture), or no longer: told to Rift Home's script
     * for mpv (script-message rift-home-3d on|off), which hides what mpv draws over the film while it does (its controls,
     * messages and subtitles: drawn across both halves, each eye saw part of them) and shows them as they were after.
     */
    void setFilm3d(qint64 pid, bool on);

Q_SIGNALS:
    //! @p pid's mpv shows a scene whose peak is @p maxNits and average @p averageNits (0: none known; both 0 also when
    //! it quits).
    void scenePeakChanged(qint64 pid, float maxNits, float averageNits);

private:
    struct Connection;
    //! @p attempts: how often (every 200 ms) before giving up; a found socket's last refusal marks it left behind.
    void tryConnect(const QString &path, int attempt, int attempts);
    void readFrom(Connection &c);
    //! True when it changed the scene's light.
    bool handle(Connection &c, const QJsonValue &message);
    //! The scene's light as it is now, said and logged (once for everything mpv sent at once: at a cut its three
    //! components come one by one).
    void report(Connection &c);
    void close(int fd);

    std::map<int, std::unique_ptr<Connection>> m_connections; //!< by socket
    QSet<QString> m_known; //!< socket paths being tried or followed
    QHash<QString, QPair<quint64, qint64>> m_leftBehind; //!< found sockets that refused connections: inode, change time (ns)
    int m_count = 0;
};

} // namespace RiftHome::App

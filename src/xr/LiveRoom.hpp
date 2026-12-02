// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QImage>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace RiftHome::Xr
{

/*!
 * A camera's lens, for its picture to be made a true pinhole's on the GPU as it is shown (straight lines straight, each
 * pixel where its ray is): OpenCV's rational model in the picture's pixels (the centre of its top-left pixel 0, 0).
 */
struct LiveRoomLens {
    float fx = 0.0f, fy = 0.0f, cx = 0.0f, cy = 0.0f;
    float k1 = 0.0f, k2 = 0.0f, k3 = 0.0f, k4 = 0.0f, k5 = 0.0f, k6 = 0.0f, p1 = 0.0f, p2 = 0.0f;
    //! The pinhole picture's focal length, its pixels (it has the picture's size, its middle on the optical axis).
    float focal = 0.0f;
    //! Its edges faded out over this share of each side as it is made (an opaque picture: NV12), 0: as it is.
    float feather = 0.0f;
    bool operator==(const LiveRoomLens &) const = default;
};

//! A live room's newest picture (8-bit RGBA, sRGB) and where it looked.
struct LiveRoomPicture {
    QByteArray rgba;
    int width = 0;
    int height = 0;
    int stride = 0;
    std::chrono::steady_clock::time_point arrived; //!< when it arrived
    /*!
     * When it was taken (its middle row), where the source's stream says (a capture time stamp): it is placed by the
     * head at that moment, each frame by its own, however late it arrived. Else by its arrival less its age.
     */
    std::optional<std::chrono::steady_clock::time_point> captured;
    /*!
     * How long before its moment (when it was taken, where known, else when it arrived) the camera saw it: as the
     * source knows it (its measured delay; about 0 where taken is known), until Rift Home has measured it from the
     * head's turns (LiveCalibration).
     */
    float ageMs = 0.0f;
    float fovDegrees = 54.0f; //!< the angle it covers across, as the source knows it, until measured
    /*!
     * fovDegrees is the lens' own (its focal length over its sensor), not a guess: kept, and the head's turns measure
     * only its timing. (Measured from the picture's motion, a wide rectilinear lens reads narrower than it is: its
     * picture moves faster at the edges.)
     */
    bool lensKnown = false;
    //! The source's kind and mode, for what is measured of it (its delay and lens angle): "camera/fast".
    QString calibrationKey;
    //! The camera moves with the head: the picture is placed where the head looked when it was taken. Else it is fixed
    //! in front of the home.
    bool onHeadset = true;
    float distance = 2.5f; //!< metres: shown this far
    float rollDegrees = 0.0f; //!< turned about its middle (a camera mounted upside down: 180)
    float scale = 1.0f; //!< a fixed camera's picture this much larger (on the headset it stays true size)
    //! Its edges fade out (premultiplied alpha), into what is shown around it; else opaque.
    bool feathered = false;
    //! Sharpened as it is enlarged for the headset (0 none, 1 strong): a soft camera's picture made crisper.
    float sharpen = 0.0f;
    /*!
     * How long its rows took to be taken, top row to bottom, milliseconds (a rolling shutter; negative: bottom up). Its
     * moment is its middle row's. On the headset it is shown in strips, each where the head looked when its rows were
     * taken. 0: all at once, or not known.
     */
    float readoutMs = 0.0f;
    //! Made a true pinhole's through its lens as it is shown (fovDegrees then the pinhole picture's angle).
    std::optional<LiveRoomLens> lens;
    /*!
     * How the camera sits on the headset, where its source measured it: its rotation in the head's axes (x, y, z, w;
     * the camera's orientation in the room is the head's times it, the camera looking along its own -Z).
     */
    std::optional<std::array<float, 4>> mount;
    /*!
     * rgba holds NV12 instead: the camera's picture as it was decoded (width x height luma rows, then its interleaved
     * chroma rows; BT.709, limited range; stride its width), turned into colour on the GPU: a third of RGBA's bytes and
     * no conversion on the CPU. Opaque: its edges are faded as it is made a pinhole's (its lens' feather).
     */
    bool nv12 = false;
    //! A small RGBA copy (premultiplied) for what is made around it (the glow, the panorama kept), where rgba is NV12.
    QImage thumbnail;
    /*!
     * rgba holds P010 instead (HDR: BT.2020, PQ; 16-bit samples, 10 bits at the top; luma rows of 2 x width bytes, then
     * the interleaved chroma rows): shown as HDR, the runtime mapping it as any HDR video (its peak and average light).
     */
    bool p010 = false;
    float hdrMaxNits = 0.0f; //!< its peak (MaxCLL), 0: not given
    float hdrMaxFallNits = 0.0f;
    //! Its moment: when it was taken where known, else when it arrived.
    std::chrono::steady_clock::time_point moment() const
    {
        return captured.value_or(arrived);
    }
};

/*!
 * How a live room's picture moved from one frame to the next (pixels; x to the right, y down), as the source measured
 * it: with the head's turns between the two frames it gives the frames' age and the lens' angle (LiveCalibration).
 */
struct LiveRoomMotion {
    std::chrono::steady_clock::time_point previous; //!< the earlier frame's moment (LiveRoomPicture::moment)
    std::chrono::steady_clock::time_point arrived; //!< this one's
    //! The moments are when the frames were taken (stamped), not when they arrived: their age is about 0, give or take.
    bool captured = false;
    float dx = 0.0f;
    float dy = 0.0f;
    float quality = 0.0f; //!< 0..1: how surely the shift was found (texture, not blurred)
    int width = 0; //!< the picture's pixels
    int height = 0;
    QString calibrationKey;
};

/*!
 * A room that is a live picture rather than a photo or a scene ("live:<name>" as the room's path): an experimental
 * source, built only where its parts are and shown only when its experimental feature is on.
 */
class LiveRoomSource
{
public:
    virtual ~LiveRoomSource() = default;
    //! Shown as the room: it runs with @p options (the settings' "liveRoom" group); again when they change.
    virtual void show(const QJsonObject &options) = 0;
    //! The newest picture since the last call, if any. Any thread; never waits on the source.
    virtual std::optional<LiveRoomPicture> takePicture() = 0;
    //! Something to tell the user since the last call (the source not found, found again), empty if nothing.
    virtual QString takeMessage() = 0;
    //! The motion measured between its frames since the last call (none when it does not measure it).
    virtual std::vector<LiveRoomMotion> takeMotion()
    {
        return {};
    }
    //! Whether its motion is wanted (Rift Home is measuring the camera; once it has, measuring it would only cost time).
    virtual void setMeasuring(bool on)
    {
        Q_UNUSED(on);
    }
    /*!
     * Where the head is at @p at (the moment the runtime predicted it for), each XR frame, for a source that uses it
     * (a camera's processor aligning its frames by the head's turns). Called on the XR thread: never waits.
     * @p orientation x, y, z, w and @p position (metres) in the room, OpenXR's axes (+Y up, -Z forward).
     */
    virtual void headMoved(std::chrono::steady_clock::time_point at, const std::array<float, 4> &orientation, const std::array<float, 3> &position)
    {
        Q_UNUSED(at);
        Q_UNUSED(orientation);
        Q_UNUSED(position);
    }
};

using LiveRoomMaker = std::function<std::unique_ptr<LiveRoomSource>()>;

//! A live room source of this build, "live:@p name", shown when @p feature is among the experimental features.
bool registerLiveRoom(const QString &name, const QString &feature, LiveRoomMaker make);

/*!
 * A program of this build that comes with an experimental feature (installed next to rift-home): offered in Home's
 * launcher after Settings while its feature is on.
 */
struct ExperimentalApp {
    QString id; //!< its app id (its windows' and the launcher's), without ".desktop"
    QString name;
    QString program; //!< its file name next to rift-home
    std::function<QImage(int size)> icon; //!< its launcher icon, @p size pixels a side
    //! The live room ("live:<name>") it shows in a window: with that room's "view" "window", the room before it stays
    //! and this app opens instead.
    QString windowOf;
    float widthMeters = 0.0f; //!< its window's width the first time it opens (0: its own)
    bool follows = false; //!< its window follows the user (follow mode), every time it opens
    float distanceMeters = 0.0f; //!< following: this far away (behind the other windows); 0: as other new windows
};
bool registerExperimentalApp(const QString &feature, ExperimentalApp app);
//! The ones whose feature is on, in the order they registered.
std::vector<ExperimentalApp> experimentalApps();

//! The experimental features asked for (--experimental, RIFT_HOME_EXPERIMENTAL; a comma list).
void setExperimentalFeatures(const QStringList &features);
QStringList experimentalFeatures();

bool isLiveRoom(const QString &path);
//! The live room at @p path can be shown: built in, and its feature on.
bool liveRoomAvailable(const QString &path);
//! Its source when available, else null.
std::unique_ptr<LiveRoomSource> makeLiveRoom(const QString &path);
//! The first live room this build can show now ("live:<name>", by name), for the live view; none: empty.
QString firstAvailableLiveRoom();

} // namespace RiftHome::Xr

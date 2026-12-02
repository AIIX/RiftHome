// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "spatial/Math.hpp"

#include <chrono>
#include <deque>
#include <optional>
#include <vector>

namespace RiftHome::Spatial
{

/*!
 * Where the head was over the last moments, for a live picture that arrives late: a camera's frame is placed where the
 * head looked when it was taken, so it stays still in the room while the head moves on (never fixed to the view).
 */
class PoseHistory
{
public:
    using Clock = std::chrono::steady_clock;
    //! Kept for @p span (placing pictures needs a second; measuring their age from the head's turns, longer).
    explicit PoseHistory(std::chrono::milliseconds span = std::chrono::milliseconds(1000))
        : m_span(span)
    {
    }
    //! The head at @p time (later than the ones before).
    void add(Clock::time_point time, const Pose &pose);
    /*!
     * The head at @p time: between the two poses around it (position linear, orientation slerp); the oldest or newest
     * one outside them. None when nothing was added.
     */
    std::optional<Pose> at(Clock::time_point time) const;
    void clear()
    {
        m_poses.clear();
    }

private:
    std::chrono::milliseconds m_span;
    std::deque<std::pair<Clock::time_point, Pose>> m_poses;
};

//! A flat picture in the room: its centre's pose (facing the eye that sees it) and size, metres.
struct LiveQuad {
    Pose pose;
    float width = 0.0f;
    float height = 0.0f;
};

/*!
 * A camera's picture as it saw the room: from @p camera (looking along its -Z), @p distance metres away, as wide as
 * @p fovDegrees across and @p aspect (width over height) high; facing the camera, turned @p rollDegrees about its
 * middle (counter-clockwise as seen; a camera mounted upside down: 180).
 */
LiveQuad liveViewQuad(const Pose &camera, float fovDegrees, float aspect, float distance, float rollDegrees = 0.0f);

/*!
 * A camera on the headset when it took a picture: the head's pose then (@p head, the eyes' middle), the camera's place on
 * the headset (@p offset, metres in the head's axes: x right, y up, z back; one on the headset's front about
 * {0, 0, -0.07}) and how it is turned there (@p mount). Its picture shows the room from there: the head turns about the
 * neck, so the camera moves as it turns (about 0.19 m a radian), and the room's content shifts in its picture by more than
 * the turn alone (7 to 19 % more in real rooms). A picture placed as if seen from anywhere else slides against the room by
 * that much as the head turns.
 */
Pose headsetCamera(const Pose &head, const Vec3 &offset, const Quat &mount);

//! The head's turn from @p a to @p b in the head's own axes (at @p a), as a rotation vector (radians): x pitch, y yaw, z roll.
Vec3 turnBetween(const Quat &a, const Quat &b);

//! A live picture's shift from one frame to the next (pixels; x to the right, y down) and when the two arrived.
struct MotionSample {
    PoseHistory::Clock::time_point previous;
    PoseHistory::Clock::time_point current;
    float dx = 0.0f;
    float dy = 0.0f;
};

//! What a camera on the headset is, measured from its pictures' motion and the head's turns.
struct LiveCalibration {
    float delayMs = 0.0f; //!< how old a frame is at its time (when it arrived; about 0 when that is when it was taken)
    float pixelsPerRadian = 0.0f; //!< the lens (its focal length in pixels): the angle a picture covers
    float mountDegrees = 0.0f; //!< how the camera is turned about its axis on the headset (0: upright)
    float fit = 0.0f; //!< the share of the pictures' motion the head's turns explain (R squared)
    int samples = 0; //!< frames with the head turning, used
};

/*!
 * A camera on the headset turns with the head: between two frames its picture shifts by the lens' pixels a radian times
 * the head's turn between the moments they were taken. Those moments are the frames' times (their arrival, or when they
 * were taken where stamped) less their age, the same for all: the age (@p leastDelay to @p maxDelay, by @p step) whose
 * turns explain the measured shifts best, with the lens (a 2x2 map from the head's yaw and pitch to the picture's x and
 * y: its scale and its turn) fitted for it. Only frames with the head turning more than a tenth of a degree count. None
 * with fewer than @p minSamples of them, or when the turns explain less than @p minFit of the motion (a moving scene, a
 * blank wall).
 */
std::optional<LiveCalibration> calibrateLiveView(const std::vector<MotionSample> &samples, const PoseHistory &heads,
                                                 std::chrono::milliseconds maxDelay = std::chrono::milliseconds(300),
                                                 std::chrono::milliseconds step = std::chrono::milliseconds(5), int minSamples = 40,
                                                 float minFit = 0.6f, std::chrono::milliseconds leastDelay = std::chrono::milliseconds(0));

//! The angle across a picture @p width pixels wide through a lens of @p pixelsPerRadian, degrees.
float fovDegreesFor(float pixelsPerRadian, int width);

} // namespace RiftHome::Spatial

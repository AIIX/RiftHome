// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "spatial/LiveView.hpp"

#include <algorithm>
#include <cmath>

namespace RiftHome::Spatial
{

void PoseHistory::add(Clock::time_point time, const Pose &pose)
{
    if (!m_poses.empty() && time <= m_poses.back().first) {
        return;
    }
    m_poses.emplace_back(time, pose);
    while (m_poses.size() > 2 && time - m_poses.front().first > m_span) {
        m_poses.pop_front();
    }
}

std::optional<Pose> PoseHistory::at(Clock::time_point time) const
{
    if (m_poses.empty()) {
        return std::nullopt;
    }
    if (time <= m_poses.front().first) {
        return m_poses.front().second;
    }
    if (time >= m_poses.back().first) {
        return m_poses.back().second;
    }
    const auto after = std::lower_bound(m_poses.begin(), m_poses.end(), time, [](const auto &entry, Clock::time_point t) {
        return entry.first < t;
    });
    const auto before = std::prev(after);
    const double span = std::chrono::duration<double>(after->first - before->first).count();
    const float t = span > 0.0 ? float(std::chrono::duration<double>(time - before->first).count() / span) : 0.0f;
    const Vec3 a = before->second.position, b = after->second.position;
    return Pose{slerp(before->second.orientation, after->second.orientation, t), a + (b - a) * t};
}

LiveQuad liveViewQuad(const Pose &camera, float fovDegrees, float aspect, float distance, float rollDegrees)
{
    const float width = 2.0f * distance * std::tan(radians(std::clamp(fovDegrees, 1.0f, 170.0f)) / 2.0f);
    const float half = radians(rollDegrees) / 2.0f;
    const Quat roll{0.0f, 0.0f, std::sin(half), std::cos(half)};
    return {{camera.orientation * roll, camera.transform({0.0f, 0.0f, -distance})}, width, width / std::max(aspect, 0.01f)};
}

Pose headsetCamera(const Pose &head, const Vec3 &offset, const Quat &mount)
{
    return {head.orientation * mount, head.transform(offset)};
}

Vec3 turnBetween(const Quat &a, const Quat &b)
{
    Quat r = a.conjugate() * b;
    if (r.w < 0.0f) {
        r = {-r.x, -r.y, -r.z, -r.w};
    }
    const float s = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z);
    if (s < 1e-9f) {
        return {};
    }
    const float angle = 2.0f * std::atan2(s, r.w);
    return Vec3{r.x, r.y, r.z} * (angle / s);
}

namespace
{


//! Least squares of v = p * u + q * w over the samples: {p, q, residual}.
struct Fit2 {
    double p = 0.0, q = 0.0, residual = 0.0;
};

Fit2 fit2(const std::vector<double> &u, const std::vector<double> &w, const std::vector<double> &v)
{
    double uu = 0, uw = 0, ww = 0, uv = 0, wv = 0, vv = 0;
    for (size_t i = 0; i < v.size(); ++i) {
        uu += u[i] * u[i];
        uw += u[i] * w[i];
        ww += w[i] * w[i];
        uv += u[i] * v[i];
        wv += w[i] * v[i];
        vv += v[i] * v[i];
    }
    const double det = uu * ww - uw * uw;
    Fit2 f;
    if (std::abs(det) < 1e-18) {
        f.residual = vv;
        return f;
    }
    f.p = (uv * ww - wv * uw) / det;
    f.q = (wv * uu - uv * uw) / det;
    f.residual = std::max(0.0, vv - f.p * uv - f.q * wv);
    return f;
}

} // namespace

std::optional<LiveCalibration> calibrateLiveView(const std::vector<MotionSample> &samples, const PoseHistory &heads, std::chrono::milliseconds maxDelay,
                                                 std::chrono::milliseconds step, int minSamples, float minFit, std::chrono::milliseconds leastDelay)
{
    constexpr double kMoving = 0.00175; // radians: a tenth of a degree between two frames
    std::optional<LiveCalibration> best;
    double bestResidual = 0.0;
    std::vector<double> yaw, pitch, dx, dy;
    for (auto delay = leastDelay; delay <= maxDelay; delay += std::max(step, std::chrono::milliseconds(1))) {
        yaw.clear();
        pitch.clear();
        dx.clear();
        dy.clear();
        for (const MotionSample &s : samples) {
            const std::optional<Pose> a = heads.at(s.previous - delay);
            const std::optional<Pose> b = heads.at(s.current - delay);
            if (!a || !b) {
                continue;
            }
            const Vec3 turn = turnBetween(a->orientation, b->orientation);
            if (std::hypot(turn.x, turn.y) < kMoving) {
                continue;
            }
            yaw.push_back(turn.y);
            pitch.push_back(turn.x);
            dx.push_back(s.dx);
            dy.push_back(s.dy);
        }
        if (int(dx.size()) < minSamples) {
            continue;
        }
        // The picture's x and y from the head's yaw and pitch: dx = a yaw + b pitch, dy = c yaw + e pitch.
        const Fit2 x = fit2(yaw, pitch, dx);
        const Fit2 y = fit2(yaw, pitch, dy);
        double total = 0.0;
        for (size_t i = 0; i < dx.size(); ++i) {
            total += dx[i] * dx[i] + dy[i] * dy[i];
        }
        const double residual = (x.residual + y.residual) / double(dx.size());
        if (best && residual >= bestResidual) {
            continue;
        }
        LiveCalibration c;
        c.delayMs = float(std::chrono::duration<double, std::milli>(delay).count());
        c.pixelsPerRadian = float(std::sqrt(std::abs(x.p * y.q - x.q * y.p)));
        c.mountDegrees = float(std::atan2(y.p - x.q, x.p + y.q) * 180.0 / M_PI);
        c.fit = total > 0.0 ? float(1.0 - (x.residual + y.residual) / total) : 0.0f;
        c.samples = int(dx.size());
        best = c;
        bestResidual = residual;
    }
    if (!best || best->fit < minFit || best->pixelsPerRadian <= 0.0f) {
        return std::nullopt;
    }
    return best;
}

float fovDegreesFor(float pixelsPerRadian, int width)
{
    return pixelsPerRadian > 0.0f ? float(2.0 * std::atan(double(width) / 2.0 / pixelsPerRadian) * 180.0 / M_PI) : 0.0f;
}

} // namespace RiftHome::Spatial

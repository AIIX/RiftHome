// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/LiveSurround.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace RiftHome::Xr
{

QImage liveViewGlow(const QImage &picture, float spanDegrees, float fadeDegrees, int width)
{
    const int height = width / 2;
    QImage glow(width, height, QImage::Format_RGBA8888_Premultiplied);
    glow.fill(Qt::black);
    if (picture.isNull() || picture.width() < 8 || picture.height() < 8 || spanDegrees <= 1.0f) {
        return glow;
    }
    const QImage source = picture.convertToFormat(QImage::Format_RGBA8888);
    // Its edges' colours, in 16 sectors around its middle (by the angle to the edge point, on the picture's own frame).
    constexpr int kSectors = 16;
    std::array<std::array<double, 3>, kSectors> sum{};
    std::array<int, kSectors> count{};
    const int w = source.width(), h = source.height(), band = std::max(2, std::min(w, h) / 10);
    for (int y = 0; y < h; ++y) {
        const uchar *row = source.constScanLine(y);
        for (int x = 0; x < w; ++x) {
            if (x >= band && x < w - band && y >= band && y < h - band) {
                x = w - band - 1; // the middle: not an edge
                continue;
            }
            const double a = std::atan2(-(y - h / 2.0) / h, (x - w / 2.0) / w); // picture-normalised, + up
            const int s = int(std::floor((a + M_PI) / (2.0 * M_PI) * kSectors)) % kSectors;
            for (int c = 0; c < 3; ++c) {
                sum[s][c] += row[x * 4 + c];
            }
            ++count[s];
        }
    }
    std::array<std::array<float, 3>, kSectors> colour{};
    for (int s = 0; s < kSectors; ++s) {
        for (int c = 0; c < 3; ++c) {
            colour[s][c] = count[s] ? float(sum[s][c] / count[s]) : 0.0f;
        }
    }
    const float halfX = spanDegrees / 2.0f * float(M_PI) / 180.0f;
    const float halfY = std::atan(std::tan(halfX) * float(h) / float(w));
    const float fade = std::max(fadeDegrees, 1.0f) * float(M_PI) / 180.0f;
    for (int v = 0; v < height; ++v) {
        uchar *row = glow.scanLine(v);
        const float lat = (0.5f - (v + 0.5f) / height) * float(M_PI); // + up
        for (int u = 0; u < width; ++u) {
            const float lon = ((u + 0.5f) / width - 0.5f) * 2.0f * float(M_PI); // + right, 0 the middle
            // Past the picture's edge (an ellipse through its corners' sides): how far, and which edge.
            const float rx = lon / halfX, ry = lat / halfY;
            const float r = std::sqrt(rx * rx + ry * ry);
            const float beyond = std::max(0.0f, std::hypot(std::max(std::fabs(lon) - halfX, 0.0f), std::max(std::fabs(lat) - halfY, 0.0f)));
            const float k = r <= 1.0f ? 1.0f : std::exp(-beyond / fade);
            const double a = std::atan2(double(ry), double(rx));
            const double at = (a + M_PI) / (2.0 * M_PI) * kSectors - 0.5;
            const int s0 = (int(std::floor(at)) + kSectors) % kSectors, s1 = (s0 + 1) % kSectors;
            const float t = float(at - std::floor(at));
            const float dim = 0.55f * k;
            for (int c = 0; c < 3; ++c) {
                row[u * 4 + c] = uchar(std::clamp((colour[s0][c] * (1.0f - t) + colour[s1][c] * t) * dim, 0.0f, 255.0f));
            }
            row[u * 4 + 3] = 255;
        }
    }
    return glow;
}

} // namespace RiftHome::Xr

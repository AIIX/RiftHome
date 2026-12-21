// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "Sequence.hpp"

#include "WarpRunner.hpp"
#include "video3d/Stereo3d.hpp"

#include <QFloat16>
#include <QSize>

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>

namespace RiftHome::Video3dMetrics
{

using Video3dReplay::WarpRunner;

namespace
{

//! The region a coarse pixel stands for: the most telling kind in its footprint (no correspondence first).
uint8_t footprintRegion(const Frame &f, int x0, int y0, int x1, int y1)
{
    static const int priority[RegionSpreads::kRegions] = {0, 1, 4, 3, 2, 6, 6}; // Still, Moving, Boundary, Caption, Line, Exposed, AfterCut
    uint8_t best = Still;
    for (int y = std::max(y0, 0); y < std::min(y1, f.height); ++y) {
        for (int x = std::max(x0, 0); x < std::min(x1, f.width); ++x) {
            const uint8_t r = f.region[size_t(y) * f.width + x];
            if (priority[r] > priority[best]) {
                best = r;
            }
        }
    }
    return best;
}

//! The truth at another size: for each coarse pixel, where it was in the picture before (coarse pixels) and its region.
void truthAt(const Frame &f, int width, int height, std::vector<float> &fromX, std::vector<float> &fromY, std::vector<uint8_t> &region)
{
    const double sx = double(f.width) / width, sy = double(f.height) / height;
    fromX.assign(size_t(width) * height, std::nanf(""));
    fromY.assign(size_t(width) * height, std::nanf(""));
    region.assign(size_t(width) * height, Still);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t i = size_t(y) * width + x;
            region[i] = footprintRegion(f, int(std::floor(x * sx)), int(std::floor(y * sy)), int(std::ceil((x + 1) * sx)), int(std::ceil((y + 1) * sy)));
            if (region[i] == Exposed || region[i] == AfterCut) {
                continue;
            }
            const int fx = std::clamp(int((x + 0.5) * sx), 0, f.width - 1), fy = std::clamp(int((y + 0.5) * sy), 0, f.height - 1);
            const size_t j = size_t(fy) * f.width + fx;
            if (std::isfinite(f.fromX[j])) {
                // The full-size pixel's motion, applied to the coarse pixel's own centre.
                const double dx = (fx + 0.5) - f.fromX[j], dy = (fy + 0.5) - f.fromY[j];
                fromX[i] = float(((x + 0.5) * sx - dx) / sx);
                fromY[i] = float(((y + 0.5) * sy - dy) / sy);
            }
        }
    }
}

QByteArray halfPixels(const std::vector<float> &rgba)
{
    QByteArray out(qsizetype(rgba.size() * 2), Qt::Uninitialized);
    auto *h = reinterpret_cast<qfloat16 *>(out.data());
    for (size_t i = 0; i < rgba.size(); ++i) {
        h[i] = qfloat16(rgba[i]);
    }
    return out;
}

} // namespace

SequenceReport runSequence(Scene scene, const SequenceSettings &s, WarpRunner &runner)
{
    SequenceReport report;
    report.scene = QString::fromLatin1(sceneName(scene));
    if (!runner.ready()) {
        report.notes << QStringLiteral("no Vulkan device");
        return report;
    }
    const int shownWidth = s.shownWidth > 0 ? s.shownWidth : s.width, shownHeight = s.shownHeight > 0 ? s.shownHeight : s.height;
    const bool resampled = shownWidth != s.width || shownHeight != s.height;
    Video3d::Parallax parallax;
    parallax.strength = s.strength;
    parallax.rounder = s.rounder;
    parallax.rangeFollow = s.rangeFollow;
    parallax.alignDepth = s.alignDepth;
    parallax.smoothing = s.smoothing;
    parallax.relaxThin = s.relaxThin;
    std::vector<double> shiftValues[RegionSpreads::kRegions];
    std::vector<double> eyeValues[2][RegionSpreads::kRegions];
    std::vector<double> lineChange[2], lineStraight[2], lineContrast[2];
    std::vector<float> previousShift;
    Gray previousSource, previousEyes[2];
    std::map<std::pair<int, int>, float> previousLine[2]; //!< (line, row): eye - source the picture before
    // Each eye's largest move at this strength, in shown pixels, and the patch matched.
    const int reach = int(std::ceil(s.strength * 0.5f * float(shownWidth))) + 3;
    const int radius = 5;
    size_t fillCounts[2][4] = {};
    size_t fillTotal = 0;
    for (int t = 0; t < s.pictures; ++t) {
        const Frame f = makeFrame(scene, t, s.width, s.height);
        // The shift, as the worker makes it from the model's output.
        const std::vector<float> depth = areaResize(f.modelOutput, s.width, s.height, s.depthWidth, s.depthHeight);
        std::vector<float> shift;
        parallax.rightShift(depth, QSize(s.depthWidth, s.depthHeight), shift);
        {
            const std::vector<float> truth = areaResize(f.nearness, s.width, s.height, s.depthWidth, s.depthHeight);
            const auto [lo, hi] = std::minmax_element(truth.begin(), truth.end());
            double nearSum = 0.0, farSum = 0.0;
            size_t nearCount = 0, farCount = 0;
            for (size_t i = 0; i < truth.size(); ++i) {
                if (truth[i] >= *hi - 0.02f) {
                    nearSum += shift[i];
                    ++nearCount;
                } else if (truth[i] <= *lo + 0.02f) {
                    farSum += shift[i];
                    ++farCount;
                }
            }
            report.separation.push_back(nearCount && farCount ? (nearSum / double(nearCount) - farSum / double(farCount)) * double(s.width) : 0.0);
        }
        // Both eyes, with the warp's decisions over the whole picture.
        WarpRunner::Input in;
        in.width = s.width;
        in.height = s.height;
        in.half = true;
        in.pixels = halfPixels(f.rgba);
        in.shiftWidth = s.depthWidth;
        in.shiftHeight = s.depthHeight;
        in.shift = shift;
        in.film[2] = s.depthWidth - 1;
        in.film[3] = s.depthHeight - 1;
        in.debugRect = QRect(0, 0, s.width, s.height);
        WarpRunner::Output out;
        if (!runner.run(in, out)) {
            report.notes << QStringLiteral("picture %1: the warp did not run").arg(t);
            return report;
        }
        const size_t pixels = size_t(s.width) * s.height;
        for (int eye = 0; eye < 2; ++eye) {
            for (size_t i = 0; i < pixels; ++i) {
                const int kind = std::clamp(int(out.decisions[eye][pixels + i][0]), 0, 3);
                ++fillCounts[eye][kind];
            }
        }
        fillTotal += pixels;
        // The eyes as shown, and the source at that size, as lightness.
        Gray eyes[2];
        for (int eye = 0; eye < 2; ++eye) {
            QByteArray shown = eye == 0 ? out.left : out.right;
            if (resampled) {
                WarpRunner::ResampleInput r;
                r.width = s.width;
                r.height = s.height;
                r.half = true;
                r.pixels = shown;
                r.shownWidth = shownWidth;
                r.shownHeight = shownHeight;
                r.encoding = 0;
                r.mode = shownWidth < s.width ? 0 : 1;
                if (!runner.resample(r, shown)) {
                    report.notes << QStringLiteral("picture %1: the resample did not run").arg(t);
                    return report;
                }
            }
            eyes[eye] = grayFromHalfs(reinterpret_cast<const uint16_t *>(shown.constData()), shownWidth, shownHeight, Encoding::Linear);
        }
        Gray sourceFull = grayFromFloats(f.rgba.data(), s.width, s.height, Encoding::Linear);
        Gray source;
        source.width = shownWidth;
        source.height = shownHeight;
        source.values = resampled ? areaResize(sourceFull.values, s.width, s.height, shownWidth, shownHeight) : sourceFull.values;

        // The shift's residual at the depth's size.
        std::vector<float> fromX, fromY;
        std::vector<uint8_t> region;
        if (!previousShift.empty()) {
            truthAt(f, s.depthWidth, s.depthHeight, fromX, fromY, region);
            const RegionSpreads r = temporalResidual(previousShift, shift, s.depthWidth, s.depthHeight, fromX, fromY, region, double(s.width));
            for (int k = 0; k < RegionSpreads::kRegions; ++k) {
                report.shiftResidual.total[k] += r.total[k];
                report.shiftResidual.covered[k] += r.covered[k];
            }
            // (The spreads pooled over pictures: each pixel's value again.)
            Gray before;
            before.width = s.depthWidth;
            before.height = s.depthHeight;
            before.values = previousShift;
            for (size_t i = 0; i < shift.size(); ++i) {
                const float fx = fromX[i], fy = fromY[i];
                if (std::isfinite(fx) && fx >= 0.5f && fy >= 0.5f && fx <= float(s.depthWidth) - 0.5f && fy <= float(s.depthHeight) - 0.5f) {
                    shiftValues[region[i]].push_back(std::abs(double(shift[i]) - double(before.bilinear(fx, fy))) * double(s.width));
                }
            }
        }
        // Each eye's displacement along the truth, at the shown size.
        if (t > 0) {
            truthAt(f, shownWidth, shownHeight, fromX, fromY, region);
            for (int y = radius + 2; y < shownHeight - radius - 2; y += 6) {
                for (int x = reach + radius + 2; x < shownWidth - reach - radius - 2; x += 6) {
                    const size_t i = size_t(y) * shownWidth + x;
                    const float qx = float(x) + 0.5f, qy = float(y) + 0.5f;
                    for (int eye = 0; eye < 2; ++eye) {
                        ++report.eyeChange[eye].total[region[i]];
                        if (!std::isfinite(fromX[i])) {
                            continue;
                        }
                        const RowMatch now = matchAlongRow(source, eyes[eye], qx, qy, radius, reach);
                        const RowMatch before = matchAlongRow(previousSource, previousEyes[eye], fromX[i], fromY[i], radius, reach);
                        if (now.score < 0.8f || before.score < 0.8f || now.ambiguous || before.ambiguous) {
                            continue;
                        }
                        ++report.eyeChange[eye].covered[region[i]];
                        eyeValues[eye][region[i]].push_back(std::abs(double(now.x - qx) - double(before.x - fromX[i])));
                    }
                }
            }
        }
        // Thin lines: each row's crossing in each eye against the source's.
        if (scene == Scene::ThinLines) {
            const double sx = double(shownWidth) / s.width, sy = double(s.height) / shownHeight;
            const int window = int(0.04 * shownWidth) - 1;
            std::map<std::pair<int, int>, float> lineNow[2];
            std::map<int, std::vector<double>> alongLine[2];
            for (int y = 4; y < shownHeight - 4; y += 2) {
                const float yFull = float((y + 0.5) * sy);
                for (int k = -2; k < 40; ++k) {
                    const float xs = float(lineCentre(k, yFull, t, s.width) * sx);
                    if (xs < float(window + reach + 4) || xs > float(shownWidth - window - reach - 4)) {
                        continue;
                    }
                    const Crossing src = ridgeCrossing(source, y, xs, 3, true);
                    if (src.contrast <= 0.0f) {
                        continue;
                    }
                    for (int eye = 0; eye < 2; ++eye) {
                        const Crossing c = ridgeCrossing(eyes[eye], y, src.x, window, true);
                        ++report.lines[eye].crossings;
                        if (c.peaks >= 2) {
                            ++report.lines[eye].doubled;
                        }
                        if (c.contrast < 0.3f * src.contrast) {
                            ++report.lines[eye].lost;
                            continue;
                        }
                        lineContrast[eye].push_back(double(c.contrast / src.contrast));
                        const float e = c.x - src.x;
                        lineNow[eye][{k, y}] = e;
                        alongLine[eye][k].push_back(e);
                        if (const auto was = previousLine[eye].find({k, y}); was != previousLine[eye].end()) {
                            lineChange[eye].push_back(std::abs(double(e) - double(was->second)));
                        }
                    }
                }
            }
            for (int eye = 0; eye < 2; ++eye) {
                for (const auto &[k, values] : alongLine[eye]) {
                    if (values.size() < 4) {
                        continue;
                    }
                    double mean = 0.0, sq = 0.0;
                    for (double v : values) {
                        mean += v;
                    }
                    mean /= double(values.size());
                    for (double v : values) {
                        sq += (v - mean) * (v - mean);
                    }
                    lineStraight[eye].push_back(std::sqrt(sq / double(values.size())));
                }
                previousLine[eye] = std::move(lineNow[eye]);
            }
        }
        previousShift = std::move(shift);
        previousSource = std::move(source);
        previousEyes[0] = std::move(eyes[0]);
        previousEyes[1] = std::move(eyes[1]);
    }
    for (int k = 0; k < RegionSpreads::kRegions; ++k) {
        report.shiftResidual.region[k] = spreadOf(std::move(shiftValues[k]));
        for (int eye = 0; eye < 2; ++eye) {
            report.eyeChange[eye].region[k] = spreadOf(std::move(eyeValues[eye][k]));
        }
    }
    for (int eye = 0; eye < 2; ++eye) {
        report.lines[eye].change = spreadOf(std::move(lineChange[eye]));
        report.lines[eye].straightness = spreadOf(std::move(lineStraight[eye]));
        report.lines[eye].contrast = spreadOf(std::move(lineContrast[eye]));
        for (int kind = 0; kind < 4; ++kind) {
            report.fill[eye][kind] = fillTotal > 0 ? double(fillCounts[eye][kind]) / double(fillTotal) : 0.0;
        }
    }
    report.ran = true;
    return report;
}

} // namespace RiftHome::Video3dMetrics

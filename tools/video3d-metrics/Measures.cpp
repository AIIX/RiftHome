// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "Measures.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace RiftHome::Video3dMetrics
{

namespace
{

float halfToFloat(uint16_t h)
{
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exponent = (h >> 10) & 0x1fu;
    uint32_t mantissa = h & 0x3ffu;
    uint32_t bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else { // subnormal
            int e = -1;
            do {
                ++e;
                mantissa <<= 1;
            } while ((mantissa & 0x400u) == 0);
            bits = sign | (uint32_t(127 - 15 - e) << 23) | ((mantissa & 0x3ffu) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127 - 15) << 23) | (mantissa << 13);
    }
    float f;
    std::memcpy(&f, &bits, sizeof(f));
    return f;
}

float srgbToLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

//! PQ to linear light where 1 is SDR's reference white (203 nits).
float pqToRelative(float e)
{
    const float m1 = 2610.0f / 16384.0f, m2 = 2523.0f / 4096.0f * 128.0f;
    const float c1 = 3424.0f / 4096.0f, c2 = 2413.0f / 4096.0f * 32.0f, c3 = 2392.0f / 4096.0f * 32.0f;
    const float x = std::pow(std::clamp(e, 0.0f, 1.0f), 1.0f / m2);
    return 10000.0f / 203.0f * std::pow(std::max(x - c1, 0.0f) / (c2 - c3 * x), 1.0f / m1);
}

//! Linear light to the lightness compared: Rec. 709 weights, highlights compressed gently, a 2.2 curve.
float lightness(float r, float g, float b)
{
    const float y = std::max(0.2126f * r + 0.7152f * g + 0.0722f * b, 0.0f);
    return std::pow(y / (1.0f + y / 16.0f), 1.0f / 2.2f);
}

template<typename Channel>
Gray grayFrom(const Channel *rgba, int width, int height, Encoding encoding, float (*value)(Channel))
{
    Gray g;
    g.width = width;
    g.height = height;
    g.values.resize(size_t(width) * height);
    for (size_t i = 0; i < g.values.size(); ++i) {
        float c[3];
        const float alpha = value(rgba[i * 4 + 3]);
        for (int ch = 0; ch < 3; ++ch) {
            float v = value(rgba[i * 4 + size_t(ch)]);
            if (encoding == Encoding::Srgb) {
                v = srgbToLinear(std::clamp(v, 0.0f, 1.0f));
            } else if (encoding == Encoding::Pq) {
                v = alpha > 0.0f ? pqToRelative(v / alpha) * alpha : 0.0f;
            }
            c[ch] = v;
        }
        g.values[i] = lightness(c[0], c[1], c[2]);
    }
    return g;
}

double percentile(const std::vector<double> &sorted, double p)
{
    if (sorted.empty()) {
        return 0.0;
    }
    const double at = p * double(sorted.size() - 1);
    const size_t i = size_t(std::floor(at));
    const double t = at - double(i);
    return i + 1 < sorted.size() ? sorted[i] * (1.0 - t) + sorted[i + 1] * t : sorted[i];
}

} // namespace

Spread spreadOf(std::vector<double> values)
{
    Spread s;
    s.count = values.size();
    if (values.empty()) {
        return s;
    }
    std::sort(values.begin(), values.end());
    s.p05 = percentile(values, 0.05);
    s.p50 = percentile(values, 0.50);
    s.p95 = percentile(values, 0.95);
    s.p99 = percentile(values, 0.99);
    s.max = values.back();
    double sum = 0.0;
    for (double v : values) {
        sum += v;
    }
    s.mean = sum / double(values.size());
    return s;
}

float Gray::bilinear(float x, float y) const
{
    const float qx = x - 0.5f, qy = y - 0.5f;
    const int ix = int(std::floor(qx)), iy = int(std::floor(qy));
    const float tx = qx - float(ix), ty = qy - float(iy);
    const auto v = [this](int px, int py) {
        return at(std::clamp(px, 0, width - 1), std::clamp(py, 0, height - 1));
    };
    return (v(ix, iy) * (1.0f - tx) + v(ix + 1, iy) * tx) * (1.0f - ty) + (v(ix, iy + 1) * (1.0f - tx) + v(ix + 1, iy + 1) * tx) * ty;
}

Gray grayFromFloats(const float *rgba, int width, int height, Encoding encoding)
{
    return grayFrom<float>(rgba, width, height, encoding, [](float v) {
        return v;
    });
}

Gray grayFromHalfs(const uint16_t *rgba, int width, int height, Encoding encoding)
{
    return grayFrom<uint16_t>(rgba, width, height, encoding, [](uint16_t v) {
        return halfToFloat(v);
    });
}

Gray grayFromBytes(const uint8_t *rgba, int width, int height, Encoding encoding)
{
    return grayFrom<uint8_t>(rgba, width, height, encoding, [](uint8_t v) {
        return float(v) / 255.0f;
    });
}

RegionSpreads temporalResidual(const std::vector<float> &before, const std::vector<float> &now, int width, int height, const std::vector<float> &fromX,
                               const std::vector<float> &fromY, const std::vector<uint8_t> &region, double scale)
{
    RegionSpreads out;
    std::vector<double> values[RegionSpreads::kRegions];
    Gray previous;
    previous.width = width;
    previous.height = height;
    previous.values = before;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t i = size_t(y) * width + x;
            const int kind = std::min<int>(region[i], RegionSpreads::kRegions - 1);
            ++out.total[kind];
            const float fx = fromX[i], fy = fromY[i];
            // A correspondence, and inside the picture before with its bilinear neighbours.
            if (!std::isfinite(fx) || !std::isfinite(fy) || fx < 0.5f || fy < 0.5f || fx > float(width) - 0.5f || fy > float(height) - 0.5f) {
                continue;
            }
            ++out.covered[kind];
            values[kind].push_back(std::abs(double(now[i]) - double(previous.bilinear(fx, fy))) * scale);
        }
    }
    for (int k = 0; k < RegionSpreads::kRegions; ++k) {
        out.region[k] = spreadOf(std::move(values[k]));
    }
    return out;
}

RowMatch matchAlongRow(const Gray &source, const Gray &eye, float x, float y, int radius, int reach)
{
    // Whole pixels on both sides (no interpolation to blur detail near the pixel's size): the source's patch around the
    // pixel holding (x, y), compared with the eye's at each whole-pixel offset; the best refined by a parabola.
    RowMatch best;
    const int cx = int(std::floor(x)), cy = int(std::floor(y));
    if (cy - radius < 0 || cy + radius >= source.height || cy + radius >= eye.height || cx - radius - reach < 0 || cx + radius + reach >= eye.width
        || cx + radius >= source.width) {
        return best;
    }
    const int side = 2 * radius + 1;
    std::vector<float> patch(size_t(side) * side);
    double mean = 0.0;
    for (int dy = -radius; dy <= radius; ++dy) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const float v = source.at(cx + dx, cy + dy);
            patch[size_t(dy + radius) * side + size_t(dx + radius)] = v;
            mean += v;
        }
    }
    mean /= double(patch.size());
    double variance = 0.0;
    for (float &v : patch) {
        v -= float(mean);
        variance += double(v) * v;
    }
    if (variance < 1e-6 * double(patch.size())) {
        return best; // nothing to match: no texture
    }
    std::vector<double> scores(size_t(2 * reach + 1), -1.0);
    for (int k = -reach; k <= reach; ++k) {
        double cMean = 0.0;
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx) {
                cMean += eye.at(cx + k + dx, cy + dy);
            }
        }
        cMean /= double(patch.size());
        double cross = 0.0, cVariance = 0.0;
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx) {
                const double c = double(eye.at(cx + k + dx, cy + dy)) - cMean;
                cross += c * patch[size_t(dy + radius) * side + size_t(dx + radius)];
                cVariance += c * c;
            }
        }
        scores[size_t(k + reach)] = cVariance > 0.0 ? cross / std::sqrt(variance * cVariance) : -1.0;
    }
    int at = 0;
    for (int i = 1; i < int(scores.size()); ++i) {
        if (scores[size_t(i)] > scores[size_t(at)]) {
            at = i;
        }
    }
    // To a fraction of a pixel: the source's patch kept on whole pixels, the eye's taken at fractional offsets through a
    // windowed sinc (Lanczos, 6 lobes: its phase is right for detail up to about two thirds of the pixel's frequency
    // limit). A parabola through whole-pixel scores leans toward whole pixels and linear interpolation shifts fine
    // detail's phase, each by up to a tenth of a pixel: as content moves, that alone would look like trembling.
    const auto lanczos = [](double t) {
        constexpr double a = 6.0, pi = 3.14159265358979;
        t = std::abs(t);
        if (t < 1e-9) {
            return 1.0;
        }
        return t >= a ? 0.0 : a * std::sin(pi * t) * std::sin(pi * t / a) / (pi * pi * t * t);
    };
    const auto halfway = [&](double offset) {
        const int whole = int(std::floor(offset));
        const double f = offset - double(whole);
        double taps[12], tapSum = 0.0;
        for (int j = 0; j < 12; ++j) {
            taps[j] = lanczos(double(j - 5) - f); // eye pixels whole - 5 .. whole + 6 around each position
            tapSum += taps[j];
        }
        double eMean = 0.0;
        std::vector<double> ev(patch.size());
        size_t n = 0;
        for (int dy = -radius; dy <= radius; ++dy) {
            for (int dx = -radius; dx <= radius; ++dx, ++n) {
                double v = 0.0;
                for (int j = 0; j < 12; ++j) {
                    v += taps[j] * double(eye.at(std::clamp(cx + dx + whole + j - 5, 0, eye.width - 1), cy + dy));
                }
                ev[n] = v / tapSum;
                eMean += ev[n];
            }
        }
        eMean /= double(n);
        double cross = 0.0, eVar = 0.0;
        for (size_t i = 0; i < n; ++i) {
            cross += double(patch[i]) * (ev[i] - eMean);
            eVar += (ev[i] - eMean) * (ev[i] - eMean);
        }
        return eVar > 0.0 ? cross / std::sqrt(variance * eVar) : -1.0;
    };
    // A quarter-pixel pass within a pixel of the whole-pixel best, then twentieths around its best, then a parabola.
    const double whole = double(at - reach);
    double coarseBest = whole, coarseScore = -2.0;
    for (int i = -4; i <= 4; ++i) {
        const double score = halfway(whole + i * 0.25);
        if (score > coarseScore) {
            coarseScore = score;
            coarseBest = whole + i * 0.25;
        }
    }
    constexpr double kStep = 0.05;
    double fine[11];
    for (int i = 0; i < 11; ++i) {
        fine[i] = halfway(coarseBest + (i - 5) * kStep);
    }
    int fineAt = 0;
    for (int i = 1; i < 11; ++i) {
        if (fine[i] > fine[fineAt]) {
            fineAt = i;
        }
    }
    double fineBest = coarseBest + (fineAt - 5) * kStep;
    const double fineScore = fine[fineAt];
    if (fineAt > 0 && fineAt < 10) {
        const double a = fine[fineAt - 1], b = fine[fineAt], c = fine[fineAt + 1];
        const double denominator = a - 2.0 * b + c;
        fineBest += denominator < 0.0 ? std::clamp(0.5 * (a - c) / denominator, -0.5, 0.5) * kStep : 0.0;
    }
    best.x = x + float(fineBest);
    best.score = float(std::max(fineScore, scores[size_t(at)]));
    for (int i = 1; i + 1 < int(scores.size()); ++i) {
        const bool peak = scores[size_t(i)] > scores[size_t(i - 1)] && scores[size_t(i)] >= scores[size_t(i + 1)];
        if (peak && std::abs(i - at) > 2 && scores[size_t(i)] > 0.9 * scores[size_t(at)] && scores[size_t(at)] > 0.0) {
            best.ambiguous = true;
        }
    }
    return best;
}

Crossing ridgeCrossing(const Gray &image, int y, float x, int window, bool bright)
{
    Crossing c;
    if (y < 0 || y >= image.height) {
        return c;
    }
    const int first = std::max(int(std::floor(x)) - window, 3), last = std::min(int(std::floor(x)) + window, image.width - 4);
    if (last < first) {
        return c;
    }
    std::vector<float> response(size_t(last - first + 1));
    for (int px = first; px <= last; ++px) {
        const float r = image.at(px, y) - 0.5f * (image.at(px - 3, y) + image.at(px + 3, y));
        response[size_t(px - first)] = bright ? r : -r;
    }
    int at = 0;
    for (int i = 1; i < int(response.size()); ++i) {
        if (response[size_t(i)] > response[size_t(at)]) {
            at = i;
        }
    }
    const float peak = response[size_t(at)];
    if (peak <= 0.0f) {
        return c;
    }
    // Its centre: the centroid of the response's positive part within 2 pixels of its peak (no threshold taken off: that
    // would pull the centre toward the peak pixel).
    double sum = 0.0, weight = 0.0;
    for (int i = std::max(at - 2, 0); i <= std::min(at + 2, int(response.size()) - 1); ++i) {
        const double w = std::max(double(response[size_t(i)]), 0.0);
        sum += w * (double(first + i) + 0.5);
        weight += w;
    }
    c.x = float(sum / weight);
    c.contrast = peak;
    // Separate peaks of at least half its contrast (local maxima more than 2 pixels apart).
    int lastPeak = -100;
    for (int i = 0; i < int(response.size()); ++i) {
        const float r = response[size_t(i)];
        const bool left = i == 0 || r > response[size_t(i - 1)];
        const bool right = i + 1 == int(response.size()) || r >= response[size_t(i + 1)];
        if (left && right && r >= 0.5f * peak && i - lastPeak > 2) {
            ++c.peaks;
            lastPeak = i;
        }
    }
    return c;
}

} // namespace RiftHome::Video3dMetrics

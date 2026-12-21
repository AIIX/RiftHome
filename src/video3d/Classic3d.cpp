// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
// Rift Home 0.1.2's Parallax, kept exactly as it was (its depth's range, its look, the bend of what is behind a near
// thing around it): the default conversion's shift, warped by video3d_warp_classic.comp.
#include "video3d/Classic3d.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include <QDataStream>
#include <QIODevice>

namespace RiftHome::Video3d
{

QByteArray ClassicParallax::saveState() const
{
    QByteArray state;
    QDataStream out(&state, QIODevice::WriteOnly);
    out.setFloatingPointPrecision(QDataStream::SinglePrecision);
    out << qint32(1) << m_started << m_low << m_high << quint32(m_near.size());
    for (float v : m_near) {
        out << v;
    }
    return state;
}

bool ClassicParallax::restoreState(const QByteArray &state)
{
    QDataStream in(state);
    in.setFloatingPointPrecision(QDataStream::SinglePrecision);
    qint32 version = 0;
    bool started = false;
    float low = 0.0f, high = 1.0f;
    quint32 count = 0;
    in >> version >> started >> low >> high >> count;
    if (version != 1 || in.status() != QDataStream::Ok || count > (1u << 26)) {
        return false;
    }
    std::vector<float> nearness(count);
    for (float &v : nearness) {
        in >> v;
    }
    if (in.status() != QDataStream::Ok) {
        return false;
    }
    m_started = started;
    m_low = low;
    m_high = high;
    m_near = std::move(nearness);
    return true;
}

void ClassicParallax::reset()
{
    m_started = false;
    m_near.clear();
}

void ClassicParallax::rightShift(const std::vector<float> &depth, QSize size, std::vector<float> &shift)
{
    const int w = size.width();
    const int h = size.height();
    const size_t pixels = size_t(std::max(w, 0)) * size_t(std::max(h, 0));
    shift.assign(pixels, 0.0f);
    if (w < 2 || h < 1 || depth.size() != pixels) {
        return;
    }
    // The depth's range: its 2nd and 98th percentiles (a few odd pixels do not stretch it), followed smoothly.
    m_sorted.clear();
    for (size_t i = 0; i < pixels; i += 7) { // (a seventh of the pixels tell the range as well)
        m_sorted.push_back(depth[i]);
    }
    const auto at = [this](double share) {
        const auto nth = m_sorted.begin() + std::ptrdiff_t(share * double(m_sorted.size() - 1));
        std::nth_element(m_sorted.begin(), nth, m_sorted.end());
        return *nth;
    };
    const float low = at(0.02);
    const float high = at(0.98);
    const bool sameSize = m_near.size() == pixels;
    if (!m_started || !sameSize) {
        m_low = low;
        m_high = high;
    } else {
        m_low += 0.2f * (low - m_low);
        m_high += 0.2f * (high - m_high);
    }
    const float range = m_high - m_low;
    // Nearness 0 (farthest) .. 1 (nearest). A small change from the last picture's is the model's flicker: half of it
    // taken; a large one is something moving: all of it at once (halving it there left a moving thing's depth trailing
    // behind it).
    if (!sameSize) {
        m_near.assign(pixels, 0.5f);
    }
    constexpr float kFlicker = 0.08f;
    for (size_t i = 0; i < pixels; ++i) {
        const float n = range > 1e-6f ? std::clamp((depth[i] - m_low) / range, 0.0f, 1.0f) : 0.5f;
        const float change = n - m_near[i];
        // (A change too small to see is taken whole: halving it picture after picture made numbers so small the CPU
        // slows down on them, denormals: 2 ms became 10.)
        m_near[i] = m_started && sameSize && std::abs(change) < kFlicker && std::abs(change) > 1e-3f ? m_near[i] + 0.5f * change : n;
    }
    m_started = true;
    // The parallax (depth pixels; the farther, the more to the right in the right eye's picture), near things' spread
    // around them at most kSlope a pixel: what is behind a near thing bends around it (stretched a little) instead of
    // tearing away from it (a gap to fill, edges that look torn) or folding over it (its edge twice). Near things keep
    // their shape. Below a slope of 1, the right eye's picture takes each of the left one's pixels once, in order.
    constexpr float kSlope = 0.8f;
    const std::vector<float> *nearness = &m_near;
    if (rounder) {
        // A near thing's depth a depth pixel wider (3 x 3 most, along rows then columns): its soft edge stretched behind
        // it, not in it.
        m_rows.resize(pixels);
        for (int y = 0; y < h; ++y) {
            const float *in = &m_near[size_t(y) * w];
            float *out = &m_rows[size_t(y) * w];
            for (int x = 0; x < w; ++x) {
                out[x] = std::max({in[std::max(x - 1, 0)], in[x], in[std::min(x + 1, w - 1)]});
            }
        }
        m_shaped.resize(pixels);
        for (int y = 0; y < h; ++y) {
            const float *above = &m_rows[size_t(std::max(y - 1, 0)) * w];
            const float *row = &m_rows[size_t(y) * w];
            const float *below = &m_rows[size_t(std::min(y + 1, h - 1)) * w];
            float *out = &m_shaped[size_t(y) * w];
            for (int x = 0; x < w; ++x) {
                out[x] = std::max({above[x], row[x], below[x]});
            }
        }
        // Its own detail boosted: the difference from an edge-keeping smoothing (a guided filter of the nearness by
        // itself: smoothed where it changes little, kept where it steps, an edge), 0.6 of it added. Box sums only: under
        // a millisecond (an edge-keeping blur's taps took 9-12).
        constexpr int kRadius = 6;
        constexpr float kEdge = 0.01f; // a variance in nearness (0.1 squared): beyond it, an edge, kept
        constexpr float kDetail = 0.6f;
        const auto box = [&](const std::vector<float> &from, std::vector<float> &to) {
            to.resize(pixels);
            m_rows.resize(pixels);
            for (int y = 0; y < h; ++y) { // along each row: a running sum, the window cut at the ends
                const float *in = &from[size_t(y) * w];
                float *out = &m_rows[size_t(y) * w];
                float sum = 0.0f;
                for (int x = 0; x <= std::min(kRadius, w - 1); ++x) {
                    sum += in[x];
                }
                for (int x = 0; x < w; ++x) {
                    const int lo = std::max(x - kRadius, 0), hi = std::min(x + kRadius, w - 1);
                    out[x] = sum / float(hi - lo + 1);
                    if (x + kRadius + 1 < w) {
                        sum += in[x + kRadius + 1];
                    }
                    if (x - kRadius >= 0) {
                        sum -= in[x - kRadius];
                    }
                }
            }
            m_sums.assign(size_t(w), 0.0f); // then down each column, a row at a time (along memory)
            for (int y = 0; y <= std::min(kRadius, h - 1); ++y) {
                const float *in = &m_rows[size_t(y) * w];
                for (int x = 0; x < w; ++x) {
                    m_sums[size_t(x)] += in[x];
                }
            }
            for (int y = 0; y < h; ++y) {
                const int lo = std::max(y - kRadius, 0), hi = std::min(y + kRadius, h - 1);
                const float count = float(hi - lo + 1);
                float *out = &to[size_t(y) * w];
                for (int x = 0; x < w; ++x) {
                    out[x] = m_sums[size_t(x)] / count;
                }
                if (y + kRadius + 1 < h) {
                    const float *add = &m_rows[size_t(y + kRadius + 1) * w];
                    for (int x = 0; x < w; ++x) {
                        m_sums[size_t(x)] += add[x];
                    }
                }
                if (y - kRadius >= 0) {
                    const float *take = &m_rows[size_t(y - kRadius) * w];
                    for (int x = 0; x < w; ++x) {
                        m_sums[size_t(x)] -= take[x];
                    }
                }
            }
        };
        const std::vector<float> &guide = m_shaped;
        m_squares.resize(pixels);
        for (size_t i = 0; i < pixels; ++i) {
            m_squares[i] = guide[i] * guide[i];
        }
        box(guide, m_mean);
        box(m_squares, m_meanSquares);
        for (size_t i = 0; i < pixels; ++i) { // a = variance / (variance + edge), b = mean (1 - a)
            const float variance = std::max(m_meanSquares[i] - m_mean[i] * m_mean[i], 0.0f);
            const float a = variance / (variance + kEdge);
            m_squares[i] = a;
            m_meanSquares[i] = m_mean[i] * (1.0f - a);
        }
        box(m_squares, m_mean); // the a's mean
        box(m_meanSquares, m_squares); // the b's mean
        for (size_t i = 0; i < pixels; ++i) {
            const float smooth = m_mean[i] * guide[i] + m_squares[i];
            m_shaped[i] = std::clamp(guide[i] + kDetail * (guide[i] - smooth), 0.0f, 1.0f);
        }
        nearness = &m_shaped;
    }
    m_parallax.resize(pixels);
    for (size_t i = 0; i < pixels; ++i) {
        m_parallax[i] = strength * (convergence - (*nearness)[i]) * float(w);
    }
    if (rounder) {
        // The picture's left and right edges at the window: the parallax faded out over their outer 3 % (a frame bent
        // by the depth near it looked broken).
        const float margin = 0.03f * float(w);
        for (int x = 0; x < w; ++x) {
            const float t = std::clamp(std::min(float(x) + 0.5f, float(w) - float(x) - 0.5f) / margin, 0.0f, 1.0f);
            const float fade = t * t * (3.0f - 2.0f * t);
            if (fade < 1.0f) {
                for (int y = 0; y < h; ++y) {
                    m_parallax[size_t(y) * w + x] *= fade;
                }
            }
        }
    }
    const auto spreadRows = [&] {
        for (int y = 0; y < h; ++y) {
            float *p = &m_parallax[size_t(y) * w];
            for (int x = 1; x < w; ++x) {
                p[x] = std::min(p[x], p[x - 1] + kSlope);
            }
            for (int x = w - 2; x >= 0; --x) {
                p[x] = std::min(p[x], p[x + 1] + kSlope);
            }
        }
    };
    spreadRows();
    // And up and down (no shear above and below a near thing): a row at a time against the one before it (along memory;
    // column by column the CPU's cache missed every pixel).
    for (int y = 1; y < h; ++y) {
        float *p = &m_parallax[size_t(y) * w];
        const float *above = p - w;
        for (int x = 0; x < w; ++x) {
            p[x] = std::min(p[x], above[x] + kSlope);
        }
    }
    for (int y = h - 2; y >= 0; --y) {
        float *p = &m_parallax[size_t(y) * w];
        const float *below = p + w;
        for (int x = 0; x < w; ++x) {
            p[x] = std::min(p[x], below[x] + kSlope);
        }
    }
    spreadRows(); // (the columns' spreading kept within the rows' slope)
    for (size_t i = 0; i < pixels; ++i) {
        shift[i] = m_parallax[i] / float(w);
    }
}

} // namespace RiftHome::Video3d

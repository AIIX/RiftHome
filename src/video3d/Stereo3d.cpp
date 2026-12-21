// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/Stereo3d.hpp"

#include <QDataStream>
#include <QIODevice>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>

namespace RiftHome::Video3d
{

namespace
{

//! A picture's brightness (grey levels), for comparing its parts.
struct Grey {
    std::vector<float> values;
    int width = 0;
    int height = 0;
    float at(int x, int y) const
    {
        return values[size_t(y) * width + x];
    }
};

Grey toGrey(const uint8_t *rgba, int width, int height)
{
    Grey g;
    g.width = std::max(width, 0);
    g.height = std::max(height, 0);
    g.values.resize(size_t(g.width) * g.height);
    for (size_t i = 0; rgba && i < g.values.size(); ++i) {
        const uint8_t *p = rgba + i * 4;
        g.values[i] = 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
    }
    return g;
}

/*!
 * How alike two parts of the picture are: [0, length) and [offset, offset + length) along it (columns side by side,
 * rows top and bottom), the whole of it the other way; every other row (top and bottom: every other row of each part).
 * Each part's row and column averages out first (a sky, the ground darker, a light from one side say nothing). The
 * best normalised correlation over sideways shifts up to maxShift (a film's parallax); NaN when either part has too
 * little in it to tell.
 */
float partsAlike(const Grey &g, bool sideBySide, int offset, int length, int maxShift)
{
    const int along = sideBySide ? g.width : g.height;
    const int w = sideBySide ? length : g.width; // the parts' columns
    const int h = sideBySide ? g.height / 2 : length / 2; // and rows (every other one)
    if (offset < 0 || offset + length > along || w < 4 * maxShift + 16 || h < 8) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    std::vector<float> a(size_t(w) * h);
    std::vector<float> b(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            a[size_t(y) * w + x] = g.at(x, 2 * y);
            b[size_t(y) * w + x] = sideBySide ? g.at(offset + x, 2 * y) : g.at(x, offset + 2 * y);
        }
    }
    const auto flatten = [&](std::vector<float> &v) {
        for (int y = 0; y < h; ++y) {
            float sum = 0.0f;
            for (int x = 0; x < w; ++x) {
                sum += v[size_t(y) * w + x];
            }
            for (int x = 0; x < w; ++x) {
                v[size_t(y) * w + x] -= sum / float(w);
            }
        }
        for (int x = 0; x < w; ++x) {
            float sum = 0.0f;
            for (int y = 0; y < h; ++y) {
                sum += v[size_t(y) * w + x];
            }
            for (int y = 0; y < h; ++y) {
                v[size_t(y) * w + x] -= sum / float(h);
            }
        }
    };
    flatten(a);
    flatten(b);
    const auto spread = [&](const std::vector<float> &v) {
        double sum = 0.0;
        for (const float value : v) {
            sum += double(value) * value;
        }
        return std::sqrt(sum / double(v.size()));
    };
    constexpr double plain = 3.0; // grey levels: less detail than this, nothing to tell by
    if (spread(a) < plain || spread(b) < plain) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    float best = -1.0f;
    for (int shift = -maxShift; shift <= maxShift; ++shift) {
        double ab = 0.0;
        double aa = 0.0;
        double bb = 0.0;
        for (int y = 0; y < h; ++y) {
            const float *ra = &a[size_t(y) * w];
            const float *rb = &b[size_t(y) * w];
            for (int x = maxShift; x < w - maxShift; ++x) {
                const float va = ra[x];
                const float vb = rb[x + shift];
                ab += double(va) * vb;
                aa += double(va) * va;
                bb += double(vb) * vb;
            }
        }
        if (aa > 0.0 && bb > 0.0) {
            best = std::max(best, float(ab / std::sqrt(aa * bb)));
        }
    }
    return best;
}

constexpr int kParallax = 10; //!< a film's parallax at the probe's size: up to about 4 % of a half's width
constexpr int kElsewhereNear = 16; //!< "elsewhere": this far from the halves' match and more...
constexpr int kElsewhereFar = 64; //!< ...up to this

float halvesAlike(const Grey &g, bool sideBySide)
{
    const int half = (sideBySide ? g.width : g.height) / 2;
    return partsAlike(g, sideBySide, half, half, kParallax);
}

float elsewhereAlike(const Grey &g, bool sideBySide)
{
    const int half = (sideBySide ? g.width : g.height) / 2;
    const int length = half - kElsewhereFar;
    float best = std::numeric_limits<float>::quiet_NaN();
    for (int k = kElsewhereNear; k <= kElsewhereFar; k += 2) {
        for (const int offset : {half - k, half + k}) {
            const float alike = partsAlike(g, sideBySide, offset, length, 0);
            if (!std::isnan(alike) && !(alike <= best)) {
                best = alike;
            }
        }
    }
    return best;
}

//! The model's nearness of one picture into the running one (Parallax::rightShift). Its own function, its pointers
//! sharing nothing and no branches inside, so the compiler does several pixels at once (one at a time: 0.9 ms).
template<bool Flat, bool Smooth>
void followNearness(const float *__restrict depth, float *__restrict nearness, size_t pixels, float low, float range, float flicker, float follow)
{
    // The change's size taken as the bits of a float not below zero (in the same order as the numbers; a NaN's beyond
    // any) and the choice made with them, so nothing in it stops the compiler from doing several pixels at once.
    const uint32_t least = std::bit_cast<uint32_t>(1e-3f);
    const uint32_t span = std::bit_cast<uint32_t>(flicker) - least - 1u;
    for (size_t i = 0; i < pixels; ++i) {
        const float n = Flat ? 0.5f : std::min(std::max((depth[i] - low) / range, 0.0f), 1.0f);
        if constexpr (!Smooth) {
            nearness[i] = n;
            continue;
        }
        const float change = n - nearness[i];
        const uint32_t size = std::bit_cast<uint32_t>(change) & 0x7fffffffu;
        const uint32_t half = 0u - uint32_t(size - least - 1u < span); // all ones: between 1e-3 and the flicker's size
        const float halfway = nearness[i] + follow * change;
        nearness[i] = std::bit_cast<float>((std::bit_cast<uint32_t>(halfway) & half) | (std::bit_cast<uint32_t>(n) & ~half));
    }
}

//! A row's parallax (depth pixels) from its nearness; with @p width > 0, the shift, a share of it.
void rowParallax(const float *__restrict nearness, float *__restrict out, int count, float strength, float window, float scale, float width)
{
    if (width > 0.0f) {
        for (int x = 0; x < count; ++x) {
            out[x] = strength * (window - nearness[x]) * scale / width;
        }
        return;
    }
    for (int x = 0; x < count; ++x) {
        out[x] = strength * (window - nearness[x]) * scale;
    }
}

void divided(const float *__restrict in, float *__restrict out, size_t count, float by)
{
    for (size_t i = 0; i < count; ++i) {
        out[i] = in[i] / by;
    }
}

//! The rounder look's box mean of @p radius (the window cut at the picture's edges: each the mean of what is in it),
//! along rows into @p rows, then down columns into @p to (@p sums: a row of scratch). Pointers sharing nothing and
//! @p N rows' running sums side by side, so the compiler does several at once (as a lambda over the members it did one
//! at a time: the four took 3 ms).
template<int N>
void boxRows(const float *__restrict from, float *__restrict rows, int y0, int w, int radius)
{
    const float *in[N];
    float *out[N];
    float sum[N] = {};
    for (int k = 0; k < N; ++k) {
        in[k] = from + size_t(y0 + k) * w;
        out[k] = rows + size_t(y0 + k) * w;
        for (int x = 0; x <= std::min(radius, w - 1); ++x) {
            sum[k] += in[k][x];
        }
    }
    // Each pixel: the mean so far, then the pixel entering the window added and the one leaving taken (in three runs:
    // the window cut at the left end, whole, cut at the right end; no test inside a run).
    const auto step = [&](int x, bool add, bool take) {
        const int lo = std::max(x - radius, 0), hi = std::min(x + radius, w - 1);
        const float count = float(hi - lo + 1);
        for (int k = 0; k < N; ++k) {
            out[k][x] = sum[k] / count;
            if (add) {
                sum[k] += in[k][x + radius + 1];
            }
            if (take) {
                sum[k] -= in[k][x - radius];
            }
        }
    };
    const int whole = std::max(w - radius - 1, 0); // x below it: one enters the window
    int x = 0;
    for (; x < std::min(radius, whole); ++x) {
        step(x, true, false);
    }
    if (x == radius) {
        const float count = float(2 * radius + 1);
        for (; x < whole; ++x) {
            for (int k = 0; k < N; ++k) {
                out[k][x] = sum[k] / count;
                sum[k] += in[k][x + radius + 1];
                sum[k] -= in[k][x - radius];
            }
        }
    }
    for (; x < w; ++x) {
        step(x, x + radius + 1 < w, x - radius >= 0);
    }
}

void boxMean(const float *__restrict from, float *__restrict to, float *__restrict rows, float *__restrict sums, int w, int h, int radius)
{
    int y = 0;
    for (; y + 4 <= h; y += 4) { // along each row: a running sum, the window cut at the ends
        boxRows<4>(from, rows, y, w, radius);
    }
    for (; y < h; ++y) {
        boxRows<1>(from, rows, y, w, radius);
    }
    std::fill(sums, sums + w, 0.0f); // then down each column, a row at a time (along memory)
    for (int r = 0; r <= std::min(radius, h - 1); ++r) {
        const float *in = rows + size_t(r) * w;
        for (int x = 0; x < w; ++x) {
            sums[x] += in[x];
        }
    }
    for (int r = 0; r < h; ++r) {
        const int lo = std::max(r - radius, 0), hi = std::min(r + radius, h - 1);
        const float count = float(hi - lo + 1);
        float *out = to + size_t(r) * w;
        for (int x = 0; x < w; ++x) {
            out[x] = sums[x] / count;
        }
        if (r + radius + 1 < h) {
            const float *add = rows + size_t(r + radius + 1) * w;
            for (int x = 0; x < w; ++x) {
                sums[x] += add[x];
            }
        }
        if (r - radius >= 0) {
            const float *take = rows + size_t(r - radius) * w;
            for (int x = 0; x < w; ++x) {
                sums[x] -= take[x];
            }
        }
    }
}

void squared(const float *__restrict in, float *__restrict out, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        out[i] = in[i] * in[i];
    }
}

//! The guided filter's a = variance / (variance + edge) into @p a, and b = mean (1 - a) into @p meanSquares (in place).
void guidedCoefficients(const float *__restrict mean, float *__restrict meanSquares, float *__restrict a, size_t count, float edge)
{
    for (size_t i = 0; i < count; ++i) {
        const float variance = std::max(meanSquares[i] - mean[i] * mean[i], 0.0f);
        const float share = variance / (variance + edge);
        a[i] = share;
        meanSquares[i] = mean[i] * (1.0f - share);
    }
}

//! The nearness @p guide with its own detail boosted (in place): the difference from its smoothing (meanA guide + meanB).
void detailBoosted(float *__restrict guide, const float *__restrict meanA, const float *__restrict meanB, size_t count, float detail)
{
    for (size_t i = 0; i < count; ++i) {
        const float smooth = meanA[i] * guide[i] + meanB[i];
        guide[i] = std::min(std::max(guide[i] + detail * (guide[i] - smooth), 0.0f), 1.0f);
    }
}

} // namespace

float halvesAlike(const uint8_t *rgba, int width, int height, bool sideBySide)
{
    return halvesAlike(toGrey(rgba, width, height), sideBySide);
}

float elsewhereAlike(const uint8_t *rgba, int width, int height, bool sideBySide)
{
    return elsewhereAlike(toGrey(rgba, width, height), sideBySide);
}

PictureKind PictureKindVote::add(const uint8_t *rgba, int width, int height)
{
    if (m_decided != PictureKind::Unknown) {
        return m_decided;
    }
    const Grey g = toGrey(rgba, width, height);
    const float sideBySide = halvesAlike(g, true);
    const float topBottom = halvesAlike(g, false);
    if (std::isnan(sideBySide) && std::isnan(topBottom)) {
        return m_decided; // nothing in it to tell by (a dark scene, a title on black)
    }
    const float sbs = std::isnan(sideBySide) ? -1.0f : sideBySide;
    const float tb = std::isnan(topBottom) ? -1.0f : topBottom;
    // Alike halves, and nowhere else alike: a pattern repeating across a 2D picture is alike at many places.
    const auto onlyThere = [&](bool across) {
        const float elsewhere = elsewhereAlike(g, across);
        return !std::isnan(elsewhere) && elsewhere < kElsewhere;
    };
    ++m_seen;
    if (sbs >= kAlike && sbs >= tb && onlyThere(true)) {
        ++m_sideBySide;
    } else if (tb >= kAlike && tb > sbs && onlyThere(false)) {
        ++m_topBottom;
    } else if (sbs < kUnlike && tb < kUnlike) {
        ++m_flat;
    }
    if (m_sideBySide >= kFilmVotes) {
        m_decided = PictureKind::SideBySide;
    } else if (m_topBottom >= kFilmVotes) {
        m_decided = PictureKind::TopBottom;
    } else if (m_flat >= kVotes || m_seen >= kMostPictures) {
        m_decided = PictureKind::Flat;
    }
    return m_decided;
}

void PictureKindVote::reset()
{
    *this = PictureKindVote();
}

void FilmArea::add(const uint8_t *rgba, int width, int height)
{
    if (width <= 0 || height <= 0) {
        return;
    }
    if (width != m_width || height != m_height) {
        reset();
        m_width = width;
        m_height = height;
        m_rowLast.assign(size_t(height), -1);
        m_columnLast.assign(size_t(width), -1);
        m_rowShare.assign(size_t(height), 1.0f);
        m_columnShare.assign(size_t(width), 1.0f);
    }
    std::vector<int> columnDark(size_t(width), 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t *row = rgba + size_t(y) * size_t(width) * 4;
        int dark = 0;
        for (int x = 0; x < width; ++x) {
            const uint8_t *p = row + 4 * x;
            if (((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8) <= kBlackLuma) {
                ++dark;
                ++columnDark[size_t(x)];
            }
        }
        if (float(dark) < kBlackShare * float(width)) {
            m_rowLast[size_t(y)] = m_pictures;
        }
        m_rowShare[size_t(y)] += kMean * (float(dark) / float(width) - m_rowShare[size_t(y)]);
    }
    for (int x = 0; x < width; ++x) {
        if (float(columnDark[size_t(x)]) < kBlackShare * float(height)) {
            m_columnLast[size_t(x)] = m_pictures;
        }
        m_columnShare[size_t(x)] += kMean * (float(columnDark[size_t(x)]) / float(height) - m_columnShare[size_t(x)]);
    }
    ++m_pictures;
}

namespace
{

//! A pair of bars (FilmArea's rule): each side's run of rows (columns) with nothing in them lately from its edge; none
//! unless both sides have one.
std::pair<int, int> barPair(const std::vector<int> &last, const std::vector<float> &share, int pictures)
{
    const int n = int(last.size());
    const auto bar = [&](int i) {
        return last[size_t(i)] < 0 || pictures - last[size_t(i)] > FilmArea::kMemory;
    };
    int first = 0;
    while (first < n && bar(first)) {
        ++first;
    }
    int end = 0;
    while (end < n && bar(n - 1 - end)) {
        ++end;
    }
    if (first == 0 || end == 0) {
        return {0, 0};
    }
    const int deeper = std::max(first, end);
    const auto mostlyBlack = [&](int from, int to) { // indices from..to-1
        for (int i = from; i < to; ++i) {
            if (share[size_t(i)] < FilmArea::kMostlyBlack) {
                return false;
            }
        }
        return true;
    };
    if (first < deeper && mostlyBlack(first, deeper)) {
        first = deeper;
    }
    if (end < deeper && mostlyBlack(n - deeper, n - end)) {
        end = deeper;
    }
    const int size = std::min(first, end);
    return {size, size};
}

} // namespace

QRect FilmArea::region() const
{
    const QRect all(0, 0, m_width, m_height);
    if (m_pictures < kKnown) {
        return all;
    }
    const auto [top, bottom] = barPair(m_rowLast, m_rowShare, m_pictures);
    const auto [left, right] = barPair(m_columnLast, m_columnShare, m_pictures);
    const QRect film(left, top, m_width - left - right, m_height - top - bottom);
    if (film.width() < kSmallest * m_width || film.height() < kSmallest * m_height) {
        return all;
    }
    return film;
}

void FilmArea::reset()
{
    m_width = m_height = m_pictures = 0;
    m_rowLast.clear();
    m_columnLast.clear();
    m_rowShare.clear();
    m_columnShare.clear();
}

namespace
{

constexpr qint32 kStateVersion = 1;
//! Parallax's saved state: 2 with alignDepth's reference.
constexpr qint32 kParallaxStateVersion = 2;
//! alignDepth: the share of the range a shot's depth fills at its start (the rest for something coming nearer); the
//! strength and the window scaled by it, so the shot's own depth and placement are as without it.
constexpr float kShotHeadroom = 0.75f;

void writeFloats(QDataStream &out, const std::vector<float> &values)
{
    out << quint32(values.size());
    out.writeRawData(reinterpret_cast<const char *>(values.data()), int(values.size() * sizeof(float)));
}

bool readFloats(QDataStream &in, std::vector<float> &values)
{
    quint32 count = 0;
    in >> count;
    if (in.status() != QDataStream::Ok || count > (1u << 26)) {
        return false;
    }
    values.resize(count);
    return in.readRawData(reinterpret_cast<char *>(values.data()), int(count * sizeof(float))) == int(count * sizeof(float));
}

} // namespace

QByteArray FilmArea::saveState() const
{
    QByteArray state;
    QDataStream out(&state, QIODevice::WriteOnly);
    out.setFloatingPointPrecision(QDataStream::SinglePrecision);
    out << kStateVersion << qint32(m_width) << qint32(m_height) << qint32(m_pictures);
    out << quint32(m_rowLast.size());
    for (int v : m_rowLast) {
        out << qint32(v);
    }
    out << quint32(m_columnLast.size());
    for (int v : m_columnLast) {
        out << qint32(v);
    }
    writeFloats(out, m_rowShare);
    writeFloats(out, m_columnShare);
    return state;
}

bool FilmArea::restoreState(const QByteArray &state)
{
    QDataStream in(state);
    in.setFloatingPointPrecision(QDataStream::SinglePrecision);
    qint32 version = 0, width = 0, height = 0, pictures = 0;
    in >> version >> width >> height >> pictures;
    if (version != kStateVersion) {
        return false;
    }
    const auto readInts = [&in](std::vector<int> &values) {
        quint32 count = 0;
        in >> count;
        if (in.status() != QDataStream::Ok || count > (1u << 24)) {
            return false;
        }
        values.resize(count);
        for (int &v : values) {
            qint32 x = 0;
            in >> x;
            v = x;
        }
        return in.status() == QDataStream::Ok;
    };
    std::vector<int> rowLast, columnLast;
    std::vector<float> rowShare, columnShare;
    if (!readInts(rowLast) || !readInts(columnLast) || !readFloats(in, rowShare) || !readFloats(in, columnShare)) {
        return false;
    }
    m_width = width;
    m_height = height;
    m_pictures = pictures;
    m_rowLast = std::move(rowLast);
    m_columnLast = std::move(columnLast);
    m_rowShare = std::move(rowShare);
    m_columnShare = std::move(columnShare);
    return true;
}

QByteArray Parallax::saveState() const
{
    QByteArray state;
    QDataStream out(&state, QIODevice::WriteOnly);
    out.setFloatingPointPrecision(QDataStream::SinglePrecision);
    out << kParallaxStateVersion << m_started << m_edgeStarted << m_low << m_high << m_edge << m_region;
    writeFloats(out, m_near);
    writeFloats(out, m_reference);
    return state;
}

bool Parallax::restoreState(const QByteArray &state)
{
    QDataStream in(state);
    in.setFloatingPointPrecision(QDataStream::SinglePrecision);
    qint32 version = 0;
    bool started = false, edgeStarted = false;
    float low = 0.0f, high = 0.0f, edge = 0.0f;
    QRect region;
    std::vector<float> nearness, reference;
    in >> version >> started >> edgeStarted >> low >> high >> edge >> region;
    if (version != kParallaxStateVersion || in.status() != QDataStream::Ok || !readFloats(in, nearness) || !readFloats(in, reference)) {
        return false;
    }
    m_reference = std::move(reference);
    m_started = started;
    m_edgeStarted = edgeStarted;
    m_low = low;
    m_high = high;
    m_edge = edge;
    m_region = region;
    m_near = std::move(nearness);
    return true;
}

void Parallax::reset()
{
    m_started = false;
    m_edgeStarted = false;
    m_near.clear();
    m_reference.clear();
    m_region = QRect();
}

bool Parallax::align(const std::vector<float> &depth, int w, int h, const QRect &box, bool comparable, Stages *stages)
{
    const size_t pixels = size_t(w) * size_t(h);
    const auto newShot = [&] {
        m_aligned = depth;
        m_reference = m_aligned;
        if (stages) {
            stages->alignScale = 1.0f;
            stages->alignOffset = 0.0f;
            stages->alignAgreeing = 0.0f;
            stages->shotStarted = true;
        }
        return true;
    };
    if (!comparable || m_reference.size() != pixels) {
        return newShot();
    }
    // Samples spread over the film box (a grid of about 64 x 36, every row and column used alike).
    m_fitDepth.clear();
    m_fitReference.clear();
    const int stepX = std::max(box.width() / 64, 1), stepY = std::max(box.height() / 36, 1);
    for (int y = box.top() + stepY / 2; y <= box.bottom(); y += stepY) {
        for (int x = box.left() + stepX / 2; x <= box.right(); x += stepX) {
            m_fitDepth.push_back(depth[size_t(y) * w + x]);
            m_fitReference.push_back(m_reference[size_t(y) * w + x]);
        }
    }
    const size_t n = m_fitDepth.size();
    if (n < 16) {
        return newShot();
    }
    const auto median = [this](std::vector<float> values) {
        const auto mid = values.begin() + std::ptrdiff_t(values.size() / 2);
        std::nth_element(values.begin(), mid, values.end());
        return double(*mid);
    };
    const auto spread = [&](const std::vector<float> &values, double centre) {
        m_fitResiduals.resize(values.size());
        for (size_t i = 0; i < values.size(); ++i) {
            m_fitResiduals[i] = float(std::abs(double(values[i]) - centre));
        }
        return median(m_fitResiduals);
    };
    // The reference's spread (the scene's depth variation): its median absolute deviation, or a quarter of its 5th to
    // 95th percentile span where most of it is one flat surface (the deviation is then 0).
    const double referenceMedian = median(m_fitReference);
    double referenceSpread = spread(m_fitReference, referenceMedian);
    {
        std::vector<float> sorted = m_fitReference;
        std::sort(sorted.begin(), sorted.end());
        referenceSpread = std::max(referenceSpread, 0.25 * double(sorted[n * 95 / 100] - sorted[n * 5 / 100]));
    }
    if (!(referenceSpread > 1e-9)) {
        return newShot(); // a flat depth: nothing to fit
    }
    constexpr double kLeast = 0.67, kMost = 1.5; // the model's own scale changes less than this from picture to picture
    // From no change in scale and the median offset; the scale is fitted only where the agreeing pixels vary in depth.
    double a = 1.0;
    m_fitResiduals.resize(n);
    for (size_t i = 0; i < n; ++i) {
        m_fitResiduals[i] = m_fitReference[i] - m_fitDepth[i];
    }
    double b = median(m_fitResiduals);
    // Iteratively reweighted least squares with Tukey's biweight: the pixels that agree decide (what moved does not).
    const double floor = 0.01 * referenceSpread;
    double agreeing = 0.0;
    for (int iteration = 0; iteration < 8; ++iteration) {
        m_fitResiduals.resize(n);
        for (size_t i = 0; i < n; ++i) {
            m_fitResiduals[i] = float(std::abs(a * m_fitDepth[i] + b - m_fitReference[i]));
        }
        const double sigma = std::max(1.4826 * median(m_fitResiduals), floor);
        const double c = 4.685 * sigma;
        double sw = 0.0, swd = 0.0, swr = 0.0, swdd = 0.0, swdr = 0.0;
        size_t inside = 0;
        for (size_t i = 0; i < n; ++i) {
            const double e = a * m_fitDepth[i] + b - m_fitReference[i];
            if (std::abs(e) >= c) {
                continue;
            }
            const double t = e / c, weight = (1.0 - t * t) * (1.0 - t * t);
            const double d = m_fitDepth[i], r = m_fitReference[i];
            sw += weight;
            swd += weight * d;
            swr += weight * r;
            swdd += weight * d * d;
            swdr += weight * d * r;
            ++inside;
        }
        agreeing = double(inside) / double(n);
        if (!(sw > 0.0)) {
            break;
        }
        // The agreeing pixels' own depth variation decides whether a scale can be told from them (a flat surface alone
        // gives only an offset).
        const double det = sw * swdd - swd * swd;
        const double variance = det / (sw * sw);
        if (variance > 1e-4 * referenceSpread * referenceSpread) {
            a = std::clamp((sw * swdr - swd * swr) / det, kLeast, kMost);
            b = (swr - a * swd) / sw;
        } else {
            a = 1.0;
            b = (swr - swd) / sw;
        }
    }
    // Agreement measured against the scene's own depth, not the fit's residuals (those adapt to anything): a sample
    // agrees within 0.15 of the reference's spread. Half the samples or fewer: a cut, or nothing to anchor to: a new shot.
    {
        size_t agree = 0;
        const double within = 0.15 * referenceSpread;
        for (size_t i = 0; i < n; ++i) {
            agree += std::abs(a * m_fitDepth[i] + b - m_fitReference[i]) < within ? 1 : 0;
        }
        agreeing = double(agree) / double(n);
    }
    if (!(agreeing > 0.5) || !std::isfinite(a) || !std::isfinite(b)) {
        return newShot();
    }
    m_aligned.resize(pixels);
    const float fa = float(a), fb = float(b);
    for (size_t i = 0; i < pixels; ++i) {
        m_aligned[i] = fa * depth[i] + fb;
    }
    m_reference = m_aligned;
    if (stages) {
        stages->alignScale = fa;
        stages->alignOffset = fb;
        stages->alignAgreeing = float(agreeing);
        stages->shotStarted = false;
    }
    return false;
}

void Parallax::rightShift(const std::vector<float> &depth, QSize size, std::vector<float> &shift)
{
    const int w = size.width();
    const int h = size.height();
    const size_t pixels = size_t(std::max(w, 0)) * size_t(std::max(h, 0));
    shift.assign(pixels, 0.0f);
    if (w < 2 || h < 1 || depth.size() != pixels) {
        return;
    }
    // The video's box (all of it when none is given, or none fits).
    QRect box = region.intersected(QRect(0, 0, w, h));
    if (box.width() < 2 || box.height() < 1) {
        box = QRect(0, 0, w, h);
    }
    // alignDepth: this depth in the shot's common scale first.
    const bool comparable = m_started && m_near.size() == pixels && box == m_region;
    const bool shotStart = alignDepth && align(depth, w, h, box, comparable, stages);
    if (shotStart) {
        m_edgeStarted = false; // a new shot: every history starts again (the pixels' nearness below, the edges')
    }
    const std::vector<float> &input = alignDepth ? m_aligned : depth;
    // The depth's range in it: its 2nd and 98th percentiles (a few odd pixels do not stretch it), followed smoothly.
    // (alignDepth: every pixel, and the top at the 99.5th percentile: a small near thing, a thin line, a caption, is in
    // the shot's range, not beyond it in the headroom's extra depth; a seventh of the pixels sampled the same columns.)
    m_sorted.clear();
    const int every = alignDepth ? 1 : 7; // (a seventh of the pixels tell the range as well)
    int countdown = 0; // (a division by a step not known at compile time, every pixel, cost 0.2 ms)
    for (int y = box.top(); y <= box.bottom(); ++y) {
        for (int x = box.left(); x <= box.right(); ++x) {
            if (countdown-- == 0) {
                m_sorted.push_back(input[size_t(y) * w + x]);
                countdown = every - 1;
            }
        }
    }
    const auto at = [this](double share) {
        const auto nth = m_sorted.begin() + std::ptrdiff_t(share * double(m_sorted.size() - 1));
        std::nth_element(m_sorted.begin(), nth, m_sorted.end());
        return *nth;
    };
    const float low = at(0.02);
    const float high = at(alignDepth ? 0.995 : 0.98);
    const bool sameSize = m_near.size() == pixels;
    const bool sameBox = box == m_region;
    m_region = box;
    if (alignDepth) {
        // Once per shot, with headroom: the shot's depth fills three quarters of the range, so something coming nearer
        // still comes nearer; widened slowly, never narrowed, while the shot goes on.
        constexpr float kHeadroom = kShotHeadroom, kWiden = 0.05f;
        if (shotStart || !m_started || !sameSize || !sameBox) {
            m_low = low;
            m_high = low + (high - low) / kHeadroom;
        } else {
            m_low = low < m_low ? m_low + kWiden * (low - m_low) : m_low;
            m_high = high > m_high ? m_high + kWiden * (high - m_high) : m_high;
        }
    } else if (!m_started || !sameSize || !sameBox) {
        m_low = low;
        m_high = high;
    } else {
        m_low += rangeFollow * (low - m_low);
        m_high += rangeFollow * (high - m_high);
    }
    const float range = m_high - m_low;
    // Nearness 0 (farthest) .. 1 (nearest). A small change from the last picture's is the model's flicker: half of it
    // taken; a large one is something moving: all of it at once (halving it there left a moving thing's depth trailing
    // behind it).
    if (!sameSize) {
        m_near.assign(pixels, 0.5f);
    }
    constexpr float kFlicker = 0.08f;
    // (A change too small to see is taken whole: halving it picture after picture made numbers so small the CPU slows
    // down on them, denormals: 2 ms became 10.)
    {
        const bool smooth = m_started && sameSize && !shotStart;
        const bool flat = !(range > 1e-6f);
        auto *const follow = flat ? (smooth ? &followNearness<true, true> : &followNearness<true, false>)
                                  : (smooth ? &followNearness<false, true> : &followNearness<false, false>);
        follow(input.data(), m_near.data(), pixels, m_low, range, kFlicker, flickerFollow);
    }
    m_started = true;
    if (stages) {
        stages->followed = m_near;
        stages->low = low;
        stages->high = high;
        stages->followedLow = m_low;
        stages->followedHigh = m_high;
        stages->box = box;
    }
    // The parallax (depth pixels; the farther, the more to the right in the right eye's picture), as it is: the warp
    // sends each pixel where its own depth takes it, the nearer winning where two land together, and fills what a near
    // thing uncovers from what is behind it (video3d_warp.comp). (Bending what is behind a near thing around it, at most
    // 0.8 of a pixel a pixel along rows and down columns, kept the old warp whole but bent everything near an edge, and
    // dragged what is below a near thing (a street lamp's building) to its depth.)
    // widenNear: a near thing's depth a depth pixel wider (3 x 3 most, along rows then columns), as converters' "edge
    // fix" does. Off: as it is (the warp puts the depth's edges on the picture's own).
    m_rows.resize(pixels);
    m_shaped.resize(pixels);
    if (!widenNear) {
        m_shaped = m_near;
    } else {
        for (int y = 0; y < h; ++y) {
            const float *in = &m_near[size_t(y) * w];
            float *out = &m_rows[size_t(y) * w];
            for (int x = 0; x < w; ++x) {
                out[x] = std::max({in[std::max(x - 1, 0)], in[x], in[std::min(x + 1, w - 1)]});
            }
        }
        for (int y = 0; y < h; ++y) {
            const float *above = &m_rows[size_t(std::max(y - 1, 0)) * w];
            const float *row = &m_rows[size_t(y) * w];
            const float *below = &m_rows[size_t(std::min(y + 1, h - 1)) * w];
            float *out = &m_shaped[size_t(y) * w];
            for (int x = 0; x < w; ++x) {
                out[x] = std::max({above[x], row[x], below[x]});
            }
        }
    }
    if (relaxThin > 0) {
        // Opening: the least over (2r + 1) squares, then the most, as r passes of 3 x 3 each way; each pass a row pass and
        // a column pass written so the compiler vectorises them (a test of the image's edge at every tap cost 0.8 ms).
        m_mean.resize(pixels);
        const auto rows = [w, h](const float *in, float *out, bool least) {
            for (int y = 0; y < h; ++y) {
                const float *a = in + size_t(y) * w;
                float *o = out + size_t(y) * w;
                o[0] = least ? std::min(a[0], a[1]) : std::max(a[0], a[1]);
                for (int x = 1; x < w - 1; ++x) {
                    o[x] = least ? std::min(std::min(a[x - 1], a[x]), a[x + 1]) : std::max(std::max(a[x - 1], a[x]), a[x + 1]);
                }
                o[w - 1] = least ? std::min(a[w - 2], a[w - 1]) : std::max(a[w - 2], a[w - 1]);
            }
        };
        const auto columns = [w, h](const float *in, float *out, bool least) {
            for (int y = 0; y < h; ++y) {
                const float *above = in + size_t(std::max(y - 1, 0)) * w, *row = in + size_t(y) * w, *below = in + size_t(std::min(y + 1, h - 1)) * w;
                float *o = out + size_t(y) * w;
                if (least) {
                    for (int x = 0; x < w; ++x) {
                        o[x] = std::min(std::min(above[x], row[x]), below[x]);
                    }
                } else {
                    for (int x = 0; x < w; ++x) {
                        o[x] = std::max(std::max(above[x], row[x]), below[x]);
                    }
                }
            }
        };
        for (const bool least : {true, false}) {
            for (int pass = 0; pass < relaxThin; ++pass) {
                rows(m_shaped.data(), m_rows.data(), least);
                columns(m_rows.data(), m_shaped.data(), least);
            }
        }
    }
    if (smoothing > 0) {
        m_sums.resize(size_t(w));
        m_mean.resize(pixels);
        boxMean(m_shaped.data(), m_mean.data(), m_rows.data(), m_sums.data(), w, h, smoothing);
        boxMean(m_mean.data(), m_shaped.data(), m_rows.data(), m_sums.data(), w, h, smoothing);
    }
    const std::vector<float> *nearness = &m_shaped;
    if (rounder) {
        // Its own detail boosted: the difference from an edge-keeping smoothing (a guided filter of the nearness by
        // itself: smoothed where it changes little, kept where it steps, an edge), 0.6 of it added. Box sums only: under
        // a millisecond (an edge-keeping blur's taps took 9-12).
        constexpr int kRadius = 6;
        constexpr float kEdge = 0.01f; // a variance in nearness (0.1 squared): beyond it, an edge, kept
        constexpr float kDetail = 0.6f;
        const std::vector<float> &guide = m_shaped;
        m_rows.resize(pixels);
        m_sums.resize(size_t(w));
        m_squares.resize(pixels);
        m_mean.resize(pixels);
        m_meanSquares.resize(pixels);
        const auto box = [&](const std::vector<float> &from, std::vector<float> &to) {
            boxMean(from.data(), to.data(), m_rows.data(), m_sums.data(), w, h, kRadius);
        };
        squared(guide.data(), m_squares.data(), pixels);
        box(guide, m_mean);
        box(m_squares, m_meanSquares);
        guidedCoefficients(m_mean.data(), m_meanSquares.data(), m_squares.data(), pixels, kEdge); // a in m_squares, b in m_meanSquares
        box(m_squares, m_mean); // the a's mean
        box(m_meanSquares, m_squares); // the b's mean
        detailBoosted(m_shaped.data(), m_mean.data(), m_squares.data(), pixels, kDetail);
        nearness = &m_shaped;
    }
    // The window at the nearness along the video's edges (their nearest tenth left out: an odd spot), when that is
    // nearer than the convergence: its edges at the window or behind it, the frame never behind the picture. (Only
    // with edgesAtWindow: the window at the convergence needs none of it.)
    if (edgesAtWindow) {
        const int band = std::max(2, int(std::lround(0.04f * float(std::min(box.width(), box.height())))));
        const QRect inner = box.adjusted(band, band, -band, -band);
        m_sorted.clear();
        for (int y = box.top(); y <= box.bottom(); ++y) {
            const float *row = &(*nearness)[size_t(y) * w];
            if (y < inner.top() || y > inner.bottom() || inner.width() <= 0) {
                m_sorted.insert(m_sorted.end(), row + box.left(), row + box.right() + 1);
                continue;
            }
            m_sorted.insert(m_sorted.end(), row + box.left(), row + inner.left());
            m_sorted.insert(m_sorted.end(), row + inner.right() + 1, row + box.right() + 1);
        }
        const float edge = m_sorted.empty() ? 0.0f : at(0.9);
        m_edge = sameSize && sameBox && m_edgeStarted ? m_edge + 0.2f * (edge - m_edge) : edge;
        m_edgeStarted = true;
    }
    // alignDepth: the shot's depth fills kShotHeadroom of the range: the window there, the strength over it (the shot's
    // own depth and place as without it; something coming nearer comes out of the window).
    const float headroom = alignDepth ? kShotHeadroom : 1.0f;
    const float window = edgesAtWindow ? std::max(convergence * headroom, m_edge) : convergence * headroom;
    if (stages) {
        stages->shaped = *nearness;
        stages->window = window;
    }
    // Row by row, the film box's part only (a test of each pixel against the film box, two divisions a pixel, took most of the
    // shift's 2.5 ms).
    const float strengthNow = strength / headroom;
    const float width = float(w);
    const size_t first = size_t(box.left());
    if (!rounder) { // the shift itself, at once (shift is all 0 outside the film box)
        for (int y = box.top(); y <= box.bottom(); ++y) {
            const size_t row = size_t(y) * w + first;
            rowParallax(nearness->data() + row, shift.data() + row, box.width(), strengthNow, window, width, width);
        }
        return;
    }
    m_parallax.assign(pixels, 0.0f);
    for (int y = box.top(); y <= box.bottom(); ++y) {
        const size_t row = size_t(y) * w + first;
        rowParallax(nearness->data() + row, m_parallax.data() + row, box.width(), strengthNow, window, width, 0.0f);
    }
    {
        // The video's left and right edges at the window: the parallax faded out over their outer 3 % (a frame bent by
        // the depth near it looked broken).
        const float margin = 0.03f * float(box.width());
        for (int x = box.left(); x <= box.right(); ++x) {
            const float t = std::clamp(std::min(float(x - box.left()) + 0.5f, float(box.right() + 1 - x) - 0.5f) / margin, 0.0f, 1.0f);
            const float fade = t * t * (3.0f - 2.0f * t);
            if (fade < 1.0f) {
                for (int y = 0; y < h; ++y) {
                    m_parallax[size_t(y) * w + x] *= fade;
                }
            }
        }
    }
    divided(m_parallax.data(), shift.data(), pixels, width);
}

} // namespace RiftHome::Video3d

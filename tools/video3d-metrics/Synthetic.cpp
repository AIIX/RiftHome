// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "Synthetic.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace RiftHome::Video3dMetrics
{

namespace
{

constexpr float kPi = 3.14159265358979f;
constexpr int kSamples = 4; //!< each pixel area-filtered from 4 x 4 samples
const float kNowhere = std::numeric_limits<float>::quiet_NaN();

//! A lattice value in [0, 1) for integer @p x, @p y (and a seed).
float lattice(int x, int y, uint32_t seed)
{
    uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + seed * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return float(h & 0xffffff) / float(0x1000000);
}

//! Smooth value noise, continuous everywhere: lattice values blended with a quintic.
float valueNoise(float x, float y, uint32_t seed)
{
    const float fx = std::floor(x), fy = std::floor(y);
    const int ix = int(fx), iy = int(fy);
    const auto fade = [](float t) {
        return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
    };
    const float tx = fade(x - fx), ty = fade(y - fy);
    const float a = lattice(ix, iy, seed), b = lattice(ix + 1, iy, seed), c = lattice(ix, iy + 1, seed), d = lattice(ix + 1, iy + 1, seed);
    return (a + (b - a) * tx) * (1.0f - ty) + (c + (d - c) * tx) * ty;
}

//! A non-repeating texture with detail down to a few pixels: two octaves of noise in each channel.
std::array<float, 3> texture(float x, float y, uint32_t seed)
{
    std::array<float, 3> c{};
    for (int ch = 0; ch < 3; ++ch) {
        const uint32_t s = seed * 7u + uint32_t(ch);
        c[size_t(ch)] = 0.08f + 0.6f * (0.65f * valueNoise(x / 7.0f, y / 7.0f, s) + 0.35f * valueNoise(x / 2.5f, y / 2.5f, s + 101u));
    }
    return c;
}

//! A smooth depth attached to the content (it moves with it): between 0.2 and 0.8.
float ramp(float x, int width, bool leftToRight)
{
    const float t = std::clamp(x / float(std::max(width, 1)), -0.5f, 1.5f);
    return leftToRight ? 0.2f + 0.6f * (0.5f + 0.5f * std::sin(kPi * (t - 0.5f))) : 0.8f - 0.6f * (0.5f + 0.5f * std::sin(kPi * (t - 0.5f)));
}

struct Sample {
    std::array<float, 3> colour;
    float nearness;
};

//! The thin lines: their centre at row @p y, in content coordinates, for line @p k; width 1 or 2 px.
//! Lines far enough apart that each eye's largest move at High (1.5 % of the width) cannot reach the next one.
float lineSpacing(int width)
{
    return std::max(23.0f, 0.08f * float(width));
}
constexpr float kLineTilt = 0.0874887f; // tan 5 degrees
float lineWidth(int k)
{
    return (k & 1) ? 2.0f : 1.0f;
}

//! How far (in pixels) @p x is from line @p k's centre at @p y; and which line is nearest.
float nearestLine(float x, float y, float spacing, int &k)
{
    const float u = x - kLineTilt * y;
    k = int(std::floor(u / spacing + 0.5f));
    return std::abs(u - float(k) * spacing) / std::sqrt(1.0f + kLineTilt * kLineTilt); // across the line, not along the row
}

//! Is (x, y) (content coordinates of a caption at its place) on one of its glyph-like strokes (0 none, 1 outline, 2 stroke)?
int captionAt(float x, float y, int width, int height)
{
    // A line of 12 "glyphs" at the bottom middle: each a vertical stroke, a top bar and every other a middle bar.
    const float glyph = std::max(8.0f, float(height) / 18.0f); // a glyph's height
    const float advance = glyph * 0.7f;
    const float left = float(width) / 2.0f - 6.0f * advance, top = float(height) * 0.82f;
    const float stroke = std::max(2.0f, glyph / 7.0f);
    const float outline = 2.0f;
    int best = 0;
    for (int g = 0; g < 12; ++g) {
        const float gx = left + float(g) * advance;
        const auto inRect = [&](float x0, float y0, float x1, float y1, float grow) {
            return x >= x0 - grow && x < x1 + grow && y >= y0 - grow && y < y1 + grow;
        };
        const float bars[3][4] = {{gx, top, gx + stroke, top + glyph},
                                  {gx, top, gx + advance * 0.6f, top + stroke},
                                  {gx, top + glyph / 2.0f, gx + advance * 0.6f, top + glyph / 2.0f + stroke}};
        for (int b = 0; b < ((g & 1) ? 3 : 2); ++b) {
            if (inRect(bars[b][0], bars[b][1], bars[b][2], bars[b][3], 0.0f)) {
                return 2;
            }
            if (inRect(bars[b][0], bars[b][1], bars[b][2], bars[b][3], outline)) {
                best = 1;
            }
        }
    }
    return best;
}

//! The square's place in picture @p index (its left and top) and size.
void squareAt(int index, int width, int height, float &left, float &top, float &size)
{
    size = float(std::min(width, height)) * 0.35f;
    left = float(width) * 0.2f + 1.3f * float(index);
    top = (float(height) - size) / 2.0f;
}

//! The scene's colour and nearness at picture position (x, y) of picture @p index.
Sample sampleAt(Scene scene, int index, float x, float y, int width, int height)
{
    switch (scene) {
    case Scene::Stripes: {
        const float u = x - 0.37f * float(index);
        const float v = 0.5f + 0.42f * std::sin(2.0f * kPi * u / 12.0f);
        return {{v, 0.7f * v + 0.1f, 0.4f * v + 0.05f}, ramp(u, width, true)};
    }
    case Scene::Noise:
    case Scene::UniformOffset: {
        const bool still = scene == Scene::UniformOffset;
        const float u = x - (still ? 0.0f : 0.37f * float(index)), w = y - (still ? 0.0f : 0.11f * float(index));
        return {texture(u, w, 1u), ramp(u, width, true)};
    }
    case Scene::MovingSquare: {
        float left, top, size;
        squareAt(index, width, height, left, top, size);
        if (x >= left && x < left + size && y >= top && y < top + size) {
            const std::array<float, 3> c = texture(x - left, y - top, 9u);
            return {{0.3f + 0.7f * c[0], 0.2f + 0.6f * c[1], 0.1f + 0.4f * c[2]}, 0.9f};
        }
        return {texture(x, y, 2u), 0.15f + 0.1f * y / float(height)};
    }
    case Scene::ThinLines: {
        const float u = x - 0.43f * float(index);
        int k = 0;
        const float distance = nearestLine(u, y, lineSpacing(width), k);
        if (distance < lineWidth(k) / 2.0f) {
            return {{0.95f, 0.8f, 0.45f}, 0.75f};
        }
        return {{0.05f + 0.1f * y / float(height), 0.06f, 0.12f + 0.15f * x / float(width)}, 0.15f};
    }
    case Scene::Caption: {
        const int c = captionAt(x, y, width, height);
        if (c == 2) {
            return {{0.95f, 0.95f, 0.95f}, 0.9f};
        }
        if (c == 1) {
            return {{0.01f, 0.01f, 0.01f}, 0.9f};
        }
        const float u = x - 0.8f * float(index);
        return {texture(u, y, 3u), ramp(u, width, true)};
    }
    case Scene::Approach: {
        float left, top, size;
        squareAt(0, width, height, left, top, size);
        if (x >= left && x < left + size && y >= top && y < top + size) {
            const std::array<float, 3> c = texture(x - left, y - top, 7u);
            return {{0.3f + 0.7f * c[0], 0.25f + 0.6f * c[1], 0.1f + 0.4f * c[2]}, 0.4f + 0.5f * std::min(float(index), 23.0f) / 23.0f};
        }
        return {texture(x, y, 6u), 0.2f};
    }
    case Scene::Cut: {
        const bool after = index >= 10;
        const float u = x - 0.37f * float(index);
        return {texture(u, y, after ? 5u : 4u), ramp(u, width, !after)};
    }
    }
    return {{0.0f, 0.0f, 0.0f}, 0.0f};
}

} // namespace

Frame makeFrame(Scene scene, int index, int width, int height)
{
    Frame f;
    f.width = width;
    f.height = height;
    const size_t n = size_t(width) * height;
    f.rgba.resize(n * 4);
    f.nearness.resize(n);
    f.modelOutput.resize(n);
    f.fromX.resize(n);
    f.fromY.resize(n);
    f.region.resize(n);
    float sqLeft = 0, sqTop = 0, sqSize = 0, prevLeft = 0, prevTop = 0, prevSize = 0;
    squareAt(index, width, height, sqLeft, sqTop, sqSize);
    squareAt(index - 1, width, height, prevLeft, prevTop, prevSize);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t i = size_t(y) * width + x;
            std::array<float, 3> sum{};
            for (int sy = 0; sy < kSamples; ++sy) {
                for (int sx = 0; sx < kSamples; ++sx) {
                    const Sample s = sampleAt(scene, index, float(x) + (float(sx) + 0.5f) / kSamples, float(y) + (float(sy) + 0.5f) / kSamples, width, height);
                    for (int ch = 0; ch < 3; ++ch) {
                        sum[size_t(ch)] += s.colour[size_t(ch)];
                    }
                }
            }
            for (int ch = 0; ch < 3; ++ch) {
                f.rgba[i * 4 + size_t(ch)] = sum[size_t(ch)] / float(kSamples * kSamples);
            }
            f.rgba[i * 4 + 3] = 1.0f;
            const float cx = float(x) + 0.5f, cy = float(y) + 0.5f; // the pixel's centre
            f.nearness[i] = sampleAt(scene, index, cx, cy, width, height).nearness;
            f.modelOutput[i] = f.nearness[i] + (scene == Scene::UniformOffset && (index & 1) ? 0.15f : 0.0f);
            // Where it was, and what it is.
            float dx = 0.0f, dy = 0.0f;
            uint8_t region = Still;
            bool exposed = false;
            switch (scene) {
            case Scene::Stripes:
                dx = 0.37f;
                region = Moving;
                break;
            case Scene::Noise:
                dx = 0.37f;
                dy = 0.11f;
                region = Moving;
                break;
            case Scene::UniformOffset:
                break;
            case Scene::MovingSquare: {
                const bool inside = cx >= sqLeft && cx < sqLeft + sqSize && cy >= sqTop && cy < sqTop + sqSize;
                const bool wasInside = cx >= prevLeft && cx < prevLeft + prevSize && cy >= prevTop && cy < prevTop + prevSize;
                const float edge = std::min({std::abs(cx - sqLeft), std::abs(cx - sqLeft - sqSize), std::abs(cy - sqTop), std::abs(cy - sqTop - sqSize)});
                const bool alongIt = cy >= sqTop - 3.0f && cy < sqTop + sqSize + 3.0f && cx >= sqLeft - 3.0f && cx < sqLeft + sqSize + 3.0f;
                if (inside) {
                    dx = 1.3f;
                    region = Moving;
                } else {
                    exposed = wasInside;
                }
                if (alongIt && edge <= 3.0f) {
                    region = Boundary;
                }
                break;
            }
            case Scene::ThinLines: {
                int k = 0;
                const float distance = nearestLine(cx - 0.43f * float(index), cy, lineSpacing(width), k);
                int kBefore = 0;
                const float before = nearestLine(cx - 0.43f * float(index - 1), cy, lineSpacing(width), kBefore);
                if (distance < lineWidth(k) / 2.0f) {
                    dx = 0.43f;
                    region = ThinLine;
                } else {
                    exposed = before < lineWidth(kBefore) / 2.0f;
                    region = distance < lineWidth(k) / 2.0f + 1.0f ? ThinLine : Still;
                }
                break;
            }
            case Scene::Caption:
                if (captionAt(cx, cy, width, height) > 0) {
                    region = CaptionText;
                } else {
                    dx = 0.8f;
                    region = Moving;
                    exposed = captionAt(cx - 0.8f, cy, width, height) > 0;
                }
                break;
            case Scene::Approach: {
                // Nothing moves across the picture; the square's depth changes (labelled moving: its depth does).
                float left, top, size;
                squareAt(0, width, height, left, top, size);
                const bool inside = cx >= left && cx < left + size && cy >= top && cy < top + size;
                const float edge = std::min({std::abs(cx - left), std::abs(cx - left - size), std::abs(cy - top), std::abs(cy - top - size)});
                region = inside ? Moving : Still;
                if (cy >= top - 3.0f && cy < top + size + 3.0f && cx >= left - 3.0f && cx < left + size + 3.0f && edge <= 3.0f) {
                    region = Boundary;
                }
                break;
            }
            case Scene::Cut:
                dx = 0.37f;
                region = Moving;
                if (index == 10) {
                    region = AfterCut;
                }
                break;
            }
            if (index == 0 || region == AfterCut) {
                f.fromX[i] = kNowhere;
                f.fromY[i] = kNowhere;
            } else if (exposed) {
                f.fromX[i] = kNowhere;
                f.fromY[i] = kNowhere;
                region = Exposed;
            } else {
                f.fromX[i] = cx - dx;
                f.fromY[i] = cy - dy;
            }
            f.region[i] = region;
        }
    }
    return f;
}

float lineCentre(int k, float y, int index, int width)
{
    return float(k) * lineSpacing(width) + kLineTilt * y + 0.43f * float(index);
}

float lineWidthOf(int k)
{
    return lineWidth(k);
}

std::vector<float> areaResize(const std::vector<float> &values, int width, int height, int outWidth, int outHeight)
{
    std::vector<float> out(size_t(outWidth) * outHeight, 0.0f);
    const double sx = double(width) / outWidth, sy = double(height) / outHeight;
    for (int oy = 0; oy < outHeight; ++oy) {
        const double y0 = oy * sy, y1 = (oy + 1) * sy;
        for (int ox = 0; ox < outWidth; ++ox) {
            const double x0 = ox * sx, x1 = (ox + 1) * sx;
            double sum = 0.0, area = 0.0;
            for (int y = int(std::floor(y0)); y < int(std::ceil(y1)) && y < height; ++y) {
                const double wy = std::min(y1, double(y + 1)) - std::max(y0, double(y));
                for (int x = int(std::floor(x0)); x < int(std::ceil(x1)) && x < width; ++x) {
                    const double w = (std::min(x1, double(x + 1)) - std::max(x0, double(x))) * wy;
                    sum += w * values[size_t(y) * width + x];
                    area += w;
                }
            }
            out[size_t(oy) * outWidth + ox] = float(area > 0.0 ? sum / area : 0.0);
        }
    }
    return out;
}

const char *sceneName(Scene scene)
{
    switch (scene) {
    case Scene::Stripes:
        return "stripes";
    case Scene::Noise:
        return "noise";
    case Scene::MovingSquare:
        return "square";
    case Scene::ThinLines:
        return "lines";
    case Scene::UniformOffset:
        return "offset";
    case Scene::Caption:
        return "caption";
    case Scene::Cut:
        return "cut";
    case Scene::Approach:
        return "approach";
    }
    return "";
}

bool sceneFromName(const char *name, Scene &scene)
{
    for (Scene s : {Scene::Stripes, Scene::Noise, Scene::MovingSquare, Scene::ThinLines, Scene::UniformOffset, Scene::Caption, Scene::Cut, Scene::Approach}) {
        if (std::strcmp(name, sceneName(s)) == 0) {
            scene = s;
            return true;
        }
    }
    return false;
}

} // namespace RiftHome::Video3dMetrics

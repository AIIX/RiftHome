// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <vector>

namespace RiftHome::Video3dMetrics
{

/*!
 * Measurements of the 3D pipeline that do not depend on how it works: they look at its output (the shift, the eyes)
 * along correspondences given from outside it (a synthetic scene's truth, or feature tracks checked forward and back),
 * never at what the pipeline itself estimated.
 */

//! A distribution: how many values, their 5th percentile, median, 95th and 99th percentiles, largest and mean.
struct Spread {
    size_t count = 0;
    double p05 = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;
    double mean = 0.0;
};
Spread spreadOf(std::vector<double> values);

//! A picture's perceptual lightness (a single channel), what the measurements compare.
struct Gray {
    int width = 0;
    int height = 0;
    std::vector<float> values;
    float at(int x, int y) const
    {
        return values[size_t(y) * width + x];
    }
    float bilinear(float x, float y) const; //!< at a position in pixels (centres at i + 0.5), edges clamped
};

//! How a picture's values are encoded (as Rift Home's pictures: linear light, sRGB, PQ).
enum class Encoding { Linear = 0, Srgb = 1, Pq = 2 };

//! Lightness from RGBA: float values (@p halfFloats: 16-bit, else 32-bit) or 8-bit ones; Rec. 709 weights on linear
//! light, then the sRGB curve (PQ: brought to SDR's range at 203 nits as reference white, clamped at 1).
Gray grayFromFloats(const float *rgba, int width, int height, Encoding encoding);
Gray grayFromHalfs(const uint16_t *rgba, int width, int height, Encoding encoding);
Gray grayFromBytes(const uint8_t *rgba, int width, int height, Encoding encoding);

/*!
 * The temporal residual of a shift (or any per-pixel value): each pixel's value now minus the value the picture before
 * had where that point was then (bilinear), for pixels with a correspondence; times @p scale (a share of the width to
 * pixels). Spread for each region kind (Synthetic's Region), with how many pixels had a correspondence.
 */
struct RegionSpreads {
    static constexpr int kRegions = 7;
    Spread region[kRegions];
    size_t total[kRegions] = {}; //!< pixels of that kind
    size_t covered[kRegions] = {}; //!< of them, with a correspondence measured
};
RegionSpreads temporalResidual(const std::vector<float> &before, const std::vector<float> &now, int width, int height, const std::vector<float> &fromX,
                               const std::vector<float> &fromY, const std::vector<uint8_t> &region, double scale);

/*!
 * Where the patch of @p source around (@p x, @p y) is along the same row of @p eye (the warp moves pixels only along
 * rows): normalised cross-correlation of the (2 radius + 1) square of whole pixels around the one holding (x, y) with
 * the eye's at every whole-pixel offset within @p reach (no interpolation on either side), the best refined by a
 * parabola through its neighbours; @p x: the source position moved by that. @p score: its correlation (1 the same patch); @p ambiguous: another
 * peak, more than 2 pixels away, nearly as good (a repeating pattern: the match cannot be trusted).
 */
struct RowMatch {
    float x = 0.0f;
    float score = -1.0f;
    bool ambiguous = false;
};
RowMatch matchAlongRow(const Gray &source, const Gray &eye, float x, float y, int radius, int reach);

/*!
 * A thin line crossing row @p y near @p x (within @p window pixels): the ridge (lightness against the mean of its
 * neighbours 3 pixels each side), its centre to a fraction of a pixel (the centroid of the ridge's positive part within 2
 * pixels of its peak), and how many separate peaks of at least half its contrast there are (2 or more: the line doubled; 0: lost).
 * @p bright: a light line on darker ground, else dark on light.
 */
struct Crossing {
    float x = 0.0f;
    float contrast = 0.0f;
    int peaks = 0;
};
Crossing ridgeCrossing(const Gray &image, int y, float x, int window, bool bright);

} // namespace RiftHome::Video3dMetrics

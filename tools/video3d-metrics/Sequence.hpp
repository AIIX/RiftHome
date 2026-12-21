// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Measures.hpp"
#include "Synthetic.hpp"

#include <QStringList>

namespace RiftHome::Video3dReplay
{
class WarpRunner;
}

namespace RiftHome::Video3dMetrics
{

/*!
 * A synthetic scene through the 3D pipeline's own stages: a perfect model's output made the depth's size (area
 * filter), the shift (Video3d::Parallax with the given settings, following picture after picture as the worker does),
 * the warp and the resample to the shown size on a Vulkan device (the real shaders). Measured against the scene's truth:
 *  - the shift's temporal residual along the true correspondences, at the depth's size, in picture pixels;
 *  - each eye's displacement (where a source patch is found along its row in the eye, at the shown size) and how much
 *    it changes from one picture to the next for the same scene point; a still depth should keep it still;
 *  - thin lines (ThinLines): each row's line crossing in each eye against the source's, its change from picture to
 *    picture, how straight the line stays, lines doubled or lost, and the contrast kept;
 *  - the eyes' pixels by how the warp filled them (landed, stretched, filled from the band, none).
 */
struct SequenceSettings {
    int width = 960; //!< the picture (and the warp's eyes)
    int height = 540;
    int depthWidth = 518;
    int depthHeight = 294;
    int shownWidth = 0; //!< the eyes as shown (0: the picture's size, no resample)
    int shownHeight = 0;
    int pictures = 24;
    float strength = 0.03f; //!< High
    bool rounder = true;
    float rangeFollow = 0.2f; //!< Parallax::rangeFollow (0.2 the shipped path; 1: each picture's own percentiles)
    bool alignDepth = false; //!< Parallax::alignDepth
    int smoothing = 0; //!< Parallax::smoothing (box mean radius in depth pixels; 0 none)
    int relaxThin = 0; //!< Parallax::relaxThin
};

struct LineMeasures {
    size_t crossings = 0; //!< rows of lines measured in this eye
    Spread change; //!< |(eye - source) now - (eye - source) the picture before|, shown pixels
    Spread straightness; //!< a line's (eye - source) spread along its rows in one picture (standard deviation), shown pixels
    size_t doubled = 0; //!< crossings with two or more peaks
    size_t lost = 0; //!< crossings with under 30 % of the source's contrast
    Spread contrast; //!< the eye's contrast over the source's
};

struct SequenceReport {
    QString scene;
    RegionSpreads shiftResidual; //!< picture pixels
    RegionSpreads eyeChange[2]; //!< shown pixels; covered: points matched in both pictures
    LineMeasures lines[2];
    double fill[2][4] = {}; //!< shares of the eye's pixels: landed, stretched, band, none
    //! Depth kept, each picture: the mean shift (picture pixels, signed) of the nearest true surface minus the farthest's
    //! (depth pixels within 0.02 of the picture's largest and smallest true nearness). A frozen or flattened depth fails.
    std::vector<double> separation;
    QStringList notes;
    bool ran = false;
};

SequenceReport runSequence(Scene scene, const SequenceSettings &settings, Video3dReplay::WarpRunner &runner);

} // namespace RiftHome::Video3dMetrics

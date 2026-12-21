// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QSize>

#include <vector>

namespace RiftHome::Video3d
{

//! Rift Home 0.1.2's depth to shift, kept exactly as it was (the default 2D video made 3D, with video3d_warp_classic.comp):
/*!
 * The shift between the eyes' pictures of a 2D picture, from its depth: for each pixel, how far apart the two eyes see
 * it, a share of the picture's width (the depth's size; the GPU enlarges it to the picture's). Each eye takes half of
 * it, one each way. The depth is the model's (larger: nearer), its range followed smoothly from picture to picture so
 * the 3D does not pump. The middle of the depth sits at the window (convergence), nearer things a little in front of
 * it, farther ones behind, strength of the width between the nearest and the farthest (as stereo converters do, 1.5 to
 * 2 %). What is behind a near thing bends around it (the shift changing at most 0.8 of a pixel a pixel): never torn
 * from it (a gap to fill), never folded over it (its edge twice).
 */
class ClassicParallax
{
public:
    float strength = 0.02f; //!< the parallax between the nearest and the farthest things, a share of the picture's width
    float convergence = 0.5f; //!< the nearness (0 farthest, 1 nearest) seen at the window itself: the middle
    /*!
     * The rounder look (Settings' 3D setup, "Look"): a near thing's depth widened by a depth pixel (the model's soft
     * edge stretched in what is behind it, not in its outline), the depth's own detail inside each thing boosted (an
     * edge-keeping blur's difference: faces round, not cut-outs; its outline's step no larger) and the picture's left and
     * right edges kept at the window (the shift faded out over their outer 3 %: the frame does not bend). Off: classic.
     */
    bool rounder = false;

    void rightShift(const std::vector<float> &depth, QSize size, std::vector<float> &shift);
    void reset();
    //! What it followed from the pictures before (its range, each pixel's nearness), to go on from it elsewhere (a
    //! recording's replay: the same depths then give the same shifts, bit for bit), and back.
    QByteArray saveState() const;
    bool restoreState(const QByteArray &state);

private:
    bool m_started = false;
    float m_low = 0.0f;
    float m_high = 1.0f;
    std::vector<float> m_near; //!< the nearness, smoothed over pictures
    std::vector<float> m_sorted; //!< (scratch)
    std::vector<float> m_parallax; //!< (scratch)
    std::vector<float> m_shaped; //!< (scratch: the rounder look's nearness)
    std::vector<float> m_rows, m_sums, m_squares, m_mean, m_meanSquares; //!< (scratch: its guided filter)
};

} // namespace RiftHome::Video3d

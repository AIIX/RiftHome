// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QSize>

#include <cstdint>
#include <vector>

/*!
 * A window's video in 3D, the parts that need no GPU: whether its picture is a 3D film's (two pictures in one), and
 * for a 2D one, where the right eye's picture takes each of its pixels from (the left eye sees the window's own).
 */
namespace RiftHome::Video3d
{

//! What a window's picture is, as far as 3D goes.
enum class PictureKind {
    Unknown, //!< not sure yet (too few pictures with something in them)
    Flat, //!< a 2D picture: made 3D from its depth
    SideBySide, //!< a 3D film's two pictures side by side (the left eye's on the left)
    TopBottom, //!< a 3D film's two pictures one over the other (the left eye's on top)
};

/*!
 * How alike a picture's two halves are (side by side: left and right; else top and bottom), -1..1: the best normalised
 * correlation over small sideways shifts (a 3D film's two pictures differ by their parallax). Each row's and each
 * column's average are taken out first, so a sky over the ground or a light from one side is not taken for two alike
 * halves. NaN when the halves have too little in them to tell (a dark or plain picture).
 */
float halvesAlike(const uint8_t *rgba, int width, int height, bool sideBySide);

/*!
 * How alike the first half is to parts of the picture further along that are not the other half: 16 to 64 pixels
 * either side of it (beyond a film's parallax), the best of them. A 3D film's halves are alike only where they meet as
 * two pictures; a pattern repeating across a 2D picture (tiles, a fence) is alike at many places. NaN when there is too
 * little in it to tell.
 */
float elsewhereAlike(const uint8_t *rgba, int width, int height, bool sideBySide);

/*!
 * Whether a window shows a 3D film, from several of its pictures: a kind is decided once enough pictures agree on it,
 * and kept (reset() for a new video). A 3D film's pictures have alike halves, alike nowhere else; a 2D video's halves
 * are unlike. Pictures with nothing in them (dark, plain) do not count; a video still undecided after many
 * pictures is 2D.
 */
class PictureKindVote
{
public:
    //! One more picture (RGBA, 8 bits a channel, rows packed): the kind decided so far.
    PictureKind add(const uint8_t *rgba, int width, int height);
    PictureKind decided() const
    {
        return m_decided;
    }
    void reset();

    static constexpr int kVotes = 8; //!< 2D pictures before a video is 2D
    static constexpr int kFilmVotes = 12; //!< 3D pictures before a video is a 3D film (a mistake there is worse)
    static constexpr int kMostPictures = 60; //!< pictures with something in them, after which a video is 2D
    static constexpr float kAlike = 0.8f; //!< halves this alike (and alike nowhere else): a 3D film's
    static constexpr float kElsewhere = 0.75f; //!< elsewhereAlike() below this: alike only as two pictures (films: 0.61 at most; tiles 0.99)
    static constexpr float kUnlike = 0.55f; //!< both pairs of halves less alike: a 2D picture

private:
    PictureKind m_decided = PictureKind::Unknown;
    int m_sideBySide = 0;
    int m_topBottom = 0;
    int m_flat = 0;
    int m_seen = 0;
};

/*!
 * The shift between the eyes' pictures of a 2D picture, from its depth: for each pixel, how far apart the two eyes see
 * it, a share of the picture's width (the depth's size; the GPU enlarges it to the picture's). Each eye takes half of
 * it, one each way. The depth is the model's (larger: nearer), its range followed smoothly from picture to picture so
 * the 3D does not pump. The middle of the depth sits at the window (convergence), nearer things a little in front of
 * it, farther ones behind, strength of the width between the nearest and the farthest (as stereo converters do, 1.5 to
 * 2 %). What is behind a near thing bends around it (the shift changing at most 0.8 of a pixel a pixel): never torn
 * from it (a gap to fill), never folded over it (its edge twice).
 */
class Parallax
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

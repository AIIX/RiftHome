// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QRect>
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
 * Where the film is in a window's picture: between black bars (letterboxing above and below a film wider than its
 * screen, pillarboxing beside a narrower one). The bars are left at the window, without depth: made 3D, bars the model
 * took for near stood out of the window with the frame behind them, and subtitles a player shows in a bar stay flat
 * and readable there. Film content is never left flat. A row (a column) is a bar's when nothing showed in it (it was
 * black: kBlackShare of its pixels at kBlackLuma or darker) for kMemory pictures; a film's dark part (a night scene's
 * edges) shows something in some scene. Bars come in pairs (above and below, or both sides), as players centre a film:
 * one side alone dark (a night sky) is no bar. A shorter side is made as deep as the other only through rows that
 * stayed mostly black (kMostlyBlack of their pixels on average: a bar with a player's subtitles in it, which show
 * something now and then); else both take the shorter one's size. The whole picture until kKnown pictures came, or
 * when the film would be less than kSmallest of it.
 */
class FilmArea
{
public:
    static constexpr int kKnown = 45; //!< pictures before the bars are believed (about 3 s)
    static constexpr int kMemory = 900; //!< pictures a row or column with nothing in it must have had nothing (about 60 s)
    static constexpr int kBlackLuma = 24; //!< luma (0..255) at or below: black
    static constexpr float kBlackShare = 0.97f; //!< a row (column) this much black has nothing in it
    static constexpr float kMean = 1.0f / 150.0f; //!< the running mean's step (about 10 s of pictures)
    static constexpr float kMostlyBlack = 0.6f; //!< a bar's rows with subtitles: this share of their pixels black, on average
    static constexpr float kSmallest = 0.4f; //!< a film less than this share of the picture each way: the whole of it

    //! One more picture (RGBA, 8 bits a channel, rows packed); another size starts again.
    void add(const uint8_t *rgba, int width, int height);
    //! The film's box, in the pictures' pixels (the whole picture as said above; empty before any picture).
    QRect region() const;
    void reset();
    //! Everything it followed so far, to go on from it elsewhere (a recording's replay), and back; false: not a state.
    QByteArray saveState() const;
    bool restoreState(const QByteArray &state);

private:
    int m_width = 0;
    int m_height = 0;
    int m_pictures = 0;
    std::vector<int> m_rowLast; //!< the picture each row last had something in it (-1: none yet)
    std::vector<int> m_columnLast;
    std::vector<float> m_rowShare; //!< each row's running mean of its black pixels' share
    std::vector<float> m_columnShare;
};

/*!
 * The shift between the eyes' pictures of a 2D picture, from its depth: for each pixel, how far apart the two eyes see
 * it, a share of the picture's width (the depth's size; the GPU enlarges it to the picture's). Each eye takes half of
 * it, one each way. The depth is the model's (larger: nearer), its range followed smoothly from picture to picture so
 * the 3D does not pump. The nearest things sit at the window (convergence), everything else behind it, strength of the
 * width between the nearest and the farthest (as stereo converters do, 1.5 to 2 %): the app's own flat things drawn over
 * the video (YouTube's captions, its buttons and menus, a player's controls) are always in front of it, as 3D films keep
 * their subtitles and a TV its menus. Each thing keeps its own depth's shift (the warp keeps the nearer where two land
 * together and fills what a near thing uncovers from what is behind it).
 */
class Parallax
{
public:
    /*!
     * Its film's box in the depth's pixels (FilmArea: between black bars; empty: all of it). Outside it the shift is
     * none (the window's own plane: the bars and a player's subtitles in them); inside, the depth's range is the film's
     * own. With edgesAtWindow the window is seen at the convergence or at the nearness along the film box's edges, whichever
     * is nearer: its edges at the window or behind it, never in front of the frame around them.
     */
    QRect region;
    //! The window no nearer than the film's edges (above). Off (the default): at the convergence, the depth's middle; on,
    //! distant things took the whole strength and bent and tore far more around near ones, text and thin lines.
    bool edgesAtWindow = false;
    float strength = 0.02f; //!< the parallax between the nearest and the farthest things, a share of the picture's width
    /*!
     * The nearness (0 farthest, 1 nearest) seen at the window itself: the nearest. (The middle, 0.5, put near things in
     * front of the window, and in front of the app's captions and buttons drawn flat over them: those doubled, unreadable,
     * the eyes meeting at the video around them.)
     */
    float convergence = 1.0f;
    /*!
     * The rounder look (Settings' 3D setup, "Look"): the depth's own detail inside each thing boosted (an edge-keeping
     * blur's difference: faces round, not cut-outs; its outline's step no larger) and the picture's left and right edges
     * kept at the window (the shift faded out over their outer 3 %: the frame does not bend). Off: classic.
     */
    bool rounder = false;
    /*!
     * A near thing's depth a depth pixel wider (3 x 3, as converters' "edge fix" does). Off (the default): the warp
     * enlarges the depth along the picture's own edges (video3d_warp.comp's guide), and a wider near thing only moved a
     * ring of what is behind it with it (a depth pixel is 4 to 7 of a picture's).
     */
    bool widenNear = false;
    /*!
     * From picture to picture: the share of a small change in a pixel's nearness taken (the model's flicker; a large
     * one, something moving, is taken whole), and of the change in the depth's range (its nearest and farthest).
     */
    float flickerFollow = 0.5f;
    float rangeFollow = 0.2f;
    /*!
     * The nearness smoothed over this many depth pixels around (two box means of this radius: about a Gaussian), before
     * the shift: detail finer than that (a paint splash's strands, a letter's strokes) moves with what is around it,
     * not by a depth of its own that flickers from picture to picture and opens gaps around each. 0: none.
     */
    int smoothing = 0;
    /*!
     * Near detail narrower than (2 relaxThin + 1) depth pixels relaxed to the surface around it (a morphological opening
     * of the nearness: the least over that square, then the most): a thin line or strand covers a fraction of a depth
     * pixel, its depth is diluted and changes as it slides from one depth pixel to the next; it rides with what is
     * around it instead. Larger things keep their depth and their edges exactly. 0: none.
     */
    int relaxThin = 0;
    /*!
     * The model's own scale and offset taken out (a monocular model's depth is relative: from picture to picture its
     * whole range can slide or stretch while nothing moves): each depth fitted, robustly and within bounds, to the
     * picture before's on the pixels that agree (what stays still), then the range set once per shot with headroom
     * (the shot's depth fills three quarters of it, so something coming nearer still comes nearer) and widened only
     * slowly. A cut or too little agreement starts a new shot. Off: the range followed and each depth taken as it is.
     */
    bool alignDepth = false;

    /*!
     * What rightShift worked out on the way, for a recording (none given: not kept; the shift is the same either way):
     * the nearness after following the pictures before (0 farthest, 1 nearest), the nearness the shift is made from
     * (widened, smoothed, the rounder look's), this picture's depth range (its 2nd and 98th percentiles) and the range
     * as followed, the nearness at the window, the film box used.
     */
    struct Stages {
        std::vector<float> followed;
        std::vector<float> shaped;
        float low = 0.0f;
        float high = 0.0f;
        float followedLow = 0.0f;
        float followedHigh = 0.0f;
        float window = 0.0f;
        QRect box;
        float alignScale = 1.0f; //!< alignDepth: the fit (depth times scale plus offset), the share of samples agreeing
        float alignOffset = 0.0f;
        float alignAgreeing = 0.0f;
        bool shotStarted = false; //!< a new shot began with this picture (alignDepth)
    };
    Stages *stages = nullptr;

    void rightShift(const std::vector<float> &depth, QSize size, std::vector<float> &shift);
    //! Everything it followed from the pictures before (its range, its edges', each pixel's nearness), to go on from it
    //! elsewhere (a recording's replay: the same depths then give the same shifts, bit for bit), and back.
    QByteArray saveState() const;
    bool restoreState(const QByteArray &state);
    void reset();

private:
    bool m_started = false;
    float m_low = 0.0f;
    float m_high = 1.0f;
    float m_edge = 0.0f; //!< the nearness along the video's edges, followed smoothly
    bool m_edgeStarted = false;
    QRect m_region; //!< the region of the pictures before (another: its range and edges taken at once)
    std::vector<float> m_near; //!< the nearness, smoothed over pictures
    std::vector<float> m_reference; //!< alignDepth: the picture before's depth, aligned (the shot's common scale)
    std::vector<float> m_aligned; //!< (scratch: this picture's)
    std::vector<float> m_fitDepth, m_fitReference, m_fitResiduals; //!< (scratch: the fit's samples)
    //! alignDepth: this picture's depth fitted to m_reference into m_aligned; true when a new shot starts (none to fit
    //! to, a cut, too little agreement).
    bool align(const std::vector<float> &depth, int w, int h, const QRect &box, bool comparable, Stages *stages);
    std::vector<float> m_sorted; //!< (scratch)
    std::vector<float> m_parallax; //!< (scratch)
    std::vector<float> m_shaped; //!< (scratch: the rounder look's nearness)
    std::vector<float> m_rows, m_sums, m_squares, m_mean, m_meanSquares; //!< (scratch: its guided filter)
};

} // namespace RiftHome::Video3d

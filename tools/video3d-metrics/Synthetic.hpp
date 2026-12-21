// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <vector>

namespace RiftHome::Video3dMetrics
{

/*!
 * Synthetic sequences with everything known: each pixel's colour (rendered from continuous patterns, area-filtered, so a
 * subpixel move is exact), its true nearness (0 far, 1 near), where it was in the picture before, and what kind of
 * region it is. For measuring the 3D pipeline against the truth, and for checking the measurements themselves.
 */
enum class Scene {
    Stripes, //!< vertical stripes (period 12 px) on a depth ramp, moving right 0.37 px a picture
    Noise, //!< a non-repeating texture on a depth ramp, moving right 0.37 px and down 0.11 px a picture
    MovingSquare, //!< a near textured square moving 1.3 px a picture over a still far texture (occlusion, disocclusion)
    ThinLines, //!< near lines 1 and 2 px wide, tilted 5 degrees, moving 0.43 px a picture over a far smooth background
    UniformOffset, //!< a still scene whose model output gains 0.15 every other picture (the review's control)
    Caption, //!< a still near caption (glyph-like strokes with an outline) over a texture moving 0.8 px a picture
    Cut, //!< a texture on a ramp left to right, then from picture 10 another on a ramp right to left
    Approach, //!< a still square coming nearer (nearness 0.4 to 0.9 over 24 pictures) before a still far texture
};

enum Region : uint8_t {
    Still = 0, //!< not moving, not near a boundary
    Moving = 1, //!< moving, inside a surface
    Boundary = 2, //!< within 3 pixels of a depth boundary
    CaptionText = 3, //!< a caption's strokes and outline
    ThinLine = 4, //!< a thin line's pixels and 1 pixel each side
    Exposed = 5, //!< newly uncovered (hidden in the picture before): no correspondence
    AfterCut = 6, //!< the first picture after a cut: no correspondence
};

struct Frame {
    int width = 0;
    int height = 0;
    std::vector<float> rgba; //!< linear light, premultiplied, alpha 1
    std::vector<float> nearness; //!< the truth (0 far, 1 near)
    std::vector<float> modelOutput; //!< what a perfect model would give (the nearness, plus the scene's offset if any)
    std::vector<float> fromX; //!< where the pixel was in the picture before (its x there); NaN: nowhere (exposed, a cut)
    std::vector<float> fromY;
    std::vector<uint8_t> region;
};

//! Picture @p index of @p scene at @p width x @p height.
Frame makeFrame(Scene scene, int index, int width, int height);

//! ThinLines: line @p k's centre at row @p y (a pixel position, centres at i + 0.5) in picture @p index, and its width.
float lineCentre(int k, float y, int index, int width);
float lineWidthOf(int k);

//! @p values (width x height) area-averaged to @p outWidth x @p outHeight (as a model's input or output is smaller).
std::vector<float> areaResize(const std::vector<float> &values, int width, int height, int outWidth, int outHeight);

//! A scene's name (for reports) and the scene for one ("stripes", "noise", ...); false: none such.
const char *sceneName(Scene scene);
bool sceneFromName(const char *name, Scene &scene);

} // namespace RiftHome::Video3dMetrics

// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <utility>

namespace RiftHome::Spatial
{

/*!
 * A window's 3D: a 3D film's two pictures in one, each eye shown its own. Side by side: the left eye's picture on the
 * left, the right eye's on the right; top and bottom: the left eye's on top. Pure.
 */
enum class Stereo {
    Off,
    SideBySide,
    TopBottom,
};

//! A part of a picture, its pixels.
struct PixelRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool operator==(const PixelRect &) const = default;
};

//! The part of the picture @p shown one eye sees (@p eye 0: the left one, 1: the right one): its half, or all of it off.
constexpr PixelRect eyeRect(Stereo mode, int eye, PixelRect shown)
{
    if (mode == Stereo::SideBySide) {
        const int half = shown.width / 2;
        return {shown.x + (eye == 0 ? 0 : half), shown.y, half, shown.height};
    }
    if (mode == Stereo::TopBottom) {
        const int half = shown.height / 2;
        return {shown.x, shown.y + (eye == 0 ? 0 : half), shown.width, half};
    }
    return shown;
}

/*!
 * How much of the window each eye's picture fills (width, height): a half picture each (a film's own shape, each eye's
 * picture squeezed into half of it: most 3D films) fills it; a full one each (the frame twice as wide as a film, side by
 * side: 2.5:1 or wider; twice as high, top and bottom: 1.25:1 or narrower) half of it, at the film's own shape.
 */
constexpr std::pair<float, float> eyeScale(Stereo mode, int pixelWidth, int pixelHeight)
{
    if (pixelWidth <= 0 || pixelHeight <= 0) {
        return {1.0f, 1.0f};
    }
    const float aspect = float(pixelWidth) / float(pixelHeight);
    if (mode == Stereo::SideBySide && aspect >= 2.5f) {
        return {0.5f, 1.0f};
    }
    if (mode == Stereo::TopBottom && aspect <= 1.25f) {
        return {1.0f, 0.5f};
    }
    return {1.0f, 1.0f};
}

/*!
 * How much larger than its pixels a window shows while a 3D film fills it (width, height). A full picture each eye
 * (eyeScale below one): as wide and twice as high (side by side) or as high and twice as wide (top and bottom), each
 * eye's picture filling it at the film's own shape, as large as the window was (at half its width, a 2.4:1 film side by
 * side was a thin strip). A half picture each: as it is.
 */
constexpr std::pair<float, float> windowStretch(Stereo mode, int pixelWidth, int pixelHeight)
{
    const auto [sx, sy] = eyeScale(mode, pixelWidth, pixelHeight);
    return sx < 1.0f || sy < 1.0f ? std::pair{2.0f * sx, 2.0f * sy} : std::pair{1.0f, 1.0f};
}

//! Its name, for the menu and the log.
constexpr const char *stereoName(Stereo mode)
{
    return mode == Stereo::SideBySide ? "side by side" : mode == Stereo::TopBottom ? "top and bottom" : "off";
}

} // namespace RiftHome::Spatial

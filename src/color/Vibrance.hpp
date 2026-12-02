// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>

namespace RiftHome::Color
{

/*!
 * A film's colours made vibrant (the cinema screen's Vibrant button, mpv): blues and cyans, greens and hazel's
 * green-gold more vivid, the duller the more; reds and oranges a little, only those more vivid than skin ever is; skin,
 * lips, sand, greys and purples left as they are. In OKLab (Björn Ottosson,
 * 2020): its chroma raised at the same lightness and hue, so a blue stays blue (in RGB it drifts toward purple).
 * Kept where the headset shows colours: BT.709's for an SDR film (RiftLinux shows its values on the panel's own
 * primaries), the panel's for an HDR one (past them RiftLinux squeezes colours back, which made rings before).
 *
 * The reference for window.comp's vibrant(), which does the same step for step (its numbers are these).
 */
using Rgb = std::array<float, 3>;

constexpr float kVibrantAmount = 0.6f; //!< the chroma's increase where every weight is 1 (x1.6)
constexpr float kVibrantWarm = 0.35f; //!< reds and oranges: this share of it (at most x1.21), a slight lift

//! The hues raised (OKLab degrees): from hazel's green-gold (100) through greens and cyans to blue (270); skin (20-65),
//! desert sand (72) and hazel's brown (75) are below 80, purples and reds past 295.
float vibrantHueWeight(float hueDegrees);
//! Dull colours raised most, vivid ones less, the most vivid not at all (chroma over lightness). Greys and faint tints
//! not: grey mountains, slate, mist (up to 0.055), and brighter ones need more before they count (a cloud's bluish
//! shading, up to 0.09 near white), or a grey scene turns blue and its clouds lose their shapes.
float vibrantSaturationWeight(float chromaOverLightness, float lightness);
//! Reds and oranges (OKLab degrees): from crimson (355, through 0) to orange (65); not pinks and purples (below 340)
//! nor yellows (past 80).
float vibrantWarmHueWeight(float hueDegrees);
//! Only reds and oranges more vivid than skin ever is (skin in any light up to 0.195, lips 0.203; red cloth 0.28 and
//! more, orange and fire 0.23): from 0.21, all from 0.25; the most vivid less.
float vibrantWarmSaturationWeight(float chromaOverLightness);
//! Not in near-black (a dark scene's coloured noise).
float vibrantLightnessWeight(float lightness);

/*!
 * @p rgb: linear light in BT.709 (@p bt2020 false) or BT.2020 primaries, 1.0 = the reference white. @p sdr: an SDR
 * film's (kept within 0..1, BT.709). @p amount: kVibrantAmount. A colour already past where it is kept stays as it is.
 */
Rgb vibrant(const Rgb &rgb, bool bt2020, bool sdr, float amount = kVibrantAmount);

//! OKLab (L, a, b) of linear BT.709, and back.
Rgb oklabFromLinear709(const Rgb &rgb);
Rgb linear709FromOklab(const Rgb &lab);

} // namespace RiftHome::Color

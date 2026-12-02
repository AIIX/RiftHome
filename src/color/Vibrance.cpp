// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "color/Vibrance.hpp"

#include <algorithm>
#include <cmath>

namespace RiftHome::Color
{

namespace
{

using Rows = std::array<float, 9>; // rows

Rgb mul(const Rows &m, const Rgb &v)
{
    return {m[0] * v[0] + m[1] * v[1] + m[2] * v[2], m[3] * v[0] + m[4] * v[1] + m[5] * v[2], m[6] * v[0] + m[7] * v[1] + m[8] * v[2]};
}

// The same numbers as window.comp's (rows there too).
constexpr Rows kBt2020To709{1.6604910f, -0.5876411f, -0.0728499f, -0.1245505f, 1.1328999f, -0.0083494f, -0.0181508f, -0.1005789f, 1.1187297f};
constexpr Rows k709ToBt2020{0.6274039f, 0.3292830f, 0.0433131f, 0.0690973f, 0.9195404f, 0.0113623f, 0.0163914f, 0.0880133f, 0.8955953f};
//! BT.709 onto the CV1 panel's primaries (its EDID's: red 0.665 0.334, green 0.250 0.711, blue 0.139 0.050; D65).
constexpr Rows k709ToPanel{0.7587128f, 0.2122001f, 0.0290871f, 0.0108714f, 0.9804495f, 0.0086791f, 0.0174210f, 0.0791179f, 0.9034610f};
constexpr Rows k709ToLms{0.4122214708f, 0.5363325363f, 0.0514459929f, 0.2119034982f, 0.6806995451f, 0.1073969566f, 0.0883024619f, 0.2817188376f, 0.6299787005f};
constexpr Rows kLmsTo709{4.0767416621f, -3.3077115913f, 0.2309699292f, -1.2684380046f, 2.6097574011f, -0.3413193965f, -0.0041960863f, -0.7034186147f, 1.7076147010f};
constexpr Rows kLmsToLab{0.2104542553f, 0.7936177850f, -0.0040720468f, 1.9779984951f, -2.4285922050f, 0.4505937099f, 0.0259040371f, 0.7827717662f, -0.8086757660f};
constexpr Rows kLabToLms{1.0f, 0.3963377774f, 0.2158037573f, 1.0f, -0.1055613458f, -0.0638541728f, 1.0f, -0.0894841775f, -1.2914855480f};

float smoothstep(float edge0, float edge1, float x)
{
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

//! Where the headset shows it: within the panel's primaries (HDR), BT.709's (SDR: also at most its white).
bool shown(const Rgb &rgb709, bool bt2020, bool sdr)
{
    const Rgb g = bt2020 ? mul(k709ToPanel, rgb709) : rgb709;
    const bool above = g[0] >= -1e-4f && g[1] >= -1e-4f && g[2] >= -1e-4f;
    return above && (!sdr || (rgb709[0] <= 1.0f + 1e-4f && rgb709[1] <= 1.0f + 1e-4f && rgb709[2] <= 1.0f + 1e-4f));
}

Rgb withChroma(const Rgb &lab, float k)
{
    return linear709FromOklab({lab[0], lab[1] * k, lab[2] * k});
}

} // namespace

float vibrantHueWeight(float h)
{
    return smoothstep(80.0f, 100.0f, h) * (1.0f - smoothstep(270.0f, 295.0f, h));
}

float vibrantSaturationWeight(float s, float l)
{
    const float faint = 0.055f + 0.035f * smoothstep(0.70f, 0.90f, l); // as much as a tint may have and stay as it is
    return smoothstep(faint, faint + 0.045f, s) * (1.0f - smoothstep(0.08f, 0.5f, s));
}

float vibrantWarmHueWeight(float h)
{
    return h >= 180.0f ? smoothstep(340.0f, 355.0f, h) : 1.0f - smoothstep(65.0f, 80.0f, h);
}

float vibrantWarmSaturationWeight(float s)
{
    return smoothstep(0.21f, 0.25f, s) * (1.0f - smoothstep(0.32f, 0.65f, s));
}

float vibrantLightnessWeight(float l)
{
    return smoothstep(0.08f, 0.25f, l);
}

Rgb oklabFromLinear709(const Rgb &rgb)
{
    const Rgb lms = mul(k709ToLms, rgb);
    return mul(kLmsToLab, {std::cbrt(lms[0]), std::cbrt(lms[1]), std::cbrt(lms[2])});
}

Rgb linear709FromOklab(const Rgb &lab)
{
    const Rgb l = mul(kLabToLms, lab);
    return mul(kLmsTo709, {l[0] * l[0] * l[0], l[1] * l[1] * l[1], l[2] * l[2] * l[2]});
}

Rgb vibrant(const Rgb &rgb, bool bt2020, bool sdr, float amount)
{
    const Rgb rgb709 = bt2020 ? mul(kBt2020To709, rgb) : rgb;
    if (amount <= 0.0f || !shown(rgb709, bt2020, sdr)) {
        return rgb;
    }
    const Rgb lab = oklabFromLinear709(rgb709);
    const float chroma = std::hypot(lab[1], lab[2]);
    if (chroma < 1e-6f || lab[0] <= 1e-6f) {
        return rgb;
    }
    const float hue = std::fmod(std::atan2(lab[2], lab[1]) * 57.29577951f + 360.0f, 360.0f);
    const float s = chroma / lab[0];
    const float k = 1.0f
        + amount * vibrantLightnessWeight(lab[0])
            * (vibrantHueWeight(hue) * vibrantSaturationWeight(s, lab[0]) + kVibrantWarm * vibrantWarmHueWeight(hue) * vibrantWarmSaturationWeight(s));
    if (k <= 1.0001f) {
        return rgb;
    }
    Rgb out = withChroma(lab, k);
    if (!shown(out, bt2020, sdr)) {
        // As far as it is shown: halved six times between none and all of it.
        float lo = 1.0f;
        float hi = k;
        for (int i = 0; i < 6; ++i) {
            const float mid = 0.5f * (lo + hi);
            (shown(withChroma(lab, mid), bt2020, sdr) ? lo : hi) = mid;
        }
        out = withChroma(lab, lo);
    }
    return bt2020 ? mul(k709ToBt2020, out) : out;
}

} // namespace RiftHome::Color

// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "color/Vibrance.hpp"

#include <QTest>

#include <cmath>
#include <random>

using namespace RiftHome::Color;

namespace
{

Rgb fromSrgb(int r, int g, int b)
{
    const auto lin = [](int v) {
        const float c = float(v) / 255.0f;
        return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    };
    return {lin(r), lin(g), lin(b)};
}

struct Lch {
    float l;
    float c;
    float h;
};

Lch lch(const Rgb &rgb709)
{
    const Rgb lab = oklabFromLinear709(rgb709);
    return {lab[0], std::hypot(lab[1], lab[2]), std::fmod(std::atan2(lab[2], lab[1]) * 57.29578f + 360.0f, 360.0f)};
}

float distance(const Rgb &a, const Rgb &b)
{
    const Rgb la = oklabFromLinear709(a);
    const Rgb lb = oklabFromLinear709(b);
    return std::sqrt((la[0] - lb[0]) * (la[0] - lb[0]) + (la[1] - lb[1]) * (la[1] - lb[1]) + (la[2] - lb[2]) * (la[2] - lb[2]));
}

float hueDifference(float a, float b)
{
    const float d = std::fabs(a - b);
    return std::min(d, 360.0f - d);
}

// BT.709 linear to BT.2020 linear and back (the test's own numbers, from the primaries).
Rgb to2020(const Rgb &c)
{
    return {0.6274039f * c[0] + 0.3292830f * c[1] + 0.0433131f * c[2], 0.0690973f * c[0] + 0.9195404f * c[1] + 0.0113623f * c[2],
            0.0163914f * c[0] + 0.0880133f * c[1] + 0.8955953f * c[2]};
}
Rgb from2020(const Rgb &c)
{
    return {1.6604910f * c[0] - 0.5876411f * c[1] - 0.0728499f * c[2], -0.1245505f * c[0] + 1.1328999f * c[1] - 0.0083494f * c[2],
            -0.0181508f * c[0] - 0.1005789f * c[1] + 1.1187297f * c[2]};
}

} // namespace

class TestVibrance : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! Greys and white stay exactly as they are (no tint), and black.
    void greysStay()
    {
        for (const float v : {0.0f, 0.01f, 0.18f, 0.5f, 1.0f, 4.0f}) {
            const Rgb grey{v, v, v};
            QCOMPARE(vibrant(grey, false, v <= 1.0f), grey);
            QCOMPARE(vibrant(grey, true, false), grey);
        }
    }

    //! Skin, from fair to dark and in warm light (sunset, a lamp, tanned), lips, a face in shade, desert sand and hazel's
    //! brown: not changed (also by the reds' and oranges' lift).
    void skinAndSandStay()
    {
        const int swatches[][3] = {{255, 224, 196}, {241, 194, 167}, {224, 172, 140}, {198, 154, 112}, {176, 128, 88}, {141, 85, 36},
                                   {92, 56, 38},    {232, 190, 150}, {230, 170, 160}, {120, 90, 75},   {180, 90, 90},  {210, 170, 120},
                                   {150, 110, 50},  {100, 60, 30},   {230, 150, 100}, {200, 120, 70},  {190, 110, 60}, {220, 130, 120},
                                   {110, 60, 35},   {240, 140, 90}};
        for (const auto &s : swatches) {
            const Rgb c = fromSrgb(s[0], s[1], s[2]);
            QVERIFY2(distance(vibrant(c, false, true), c) < 1e-4f, qPrintable(QStringLiteral("%1 %2 %3").arg(s[0]).arg(s[1]).arg(s[2])));
            QVERIFY(distance(from2020(vibrant(to2020(c), true, false)), c) < 1e-4f);
        }
    }

    //! Reds and oranges more vivid than skin: a slight lift (at most x1.21), the same hue and lightness.
    void redsAndOrangesLiftSlightly()
    {
        const int swatches[][3] = {{170, 40, 40}, {120, 30, 30}, {160, 20, 50}, {140, 50, 40}, {170, 80, 40}, {180, 90, 40}, {200, 60, 120}};
        for (const auto &s : swatches) {
            const Rgb c = fromSrgb(s[0], s[1], s[2]);
            for (const bool hdr : {false, true}) {
                const Rgb v = hdr ? from2020(vibrant(to2020(c), true, false)) : vibrant(c, false, true);
                const Lch before = lch(c);
                const Lch after = lch(v);
                const QString name = QStringLiteral("%1 %2 %3 %4: chroma x%5").arg(s[0]).arg(s[1]).arg(s[2]).arg(hdr ? "HDR" : "SDR").arg(after.c / before.c);
                QVERIFY2(after.c >= before.c * 1.03f && after.c <= before.c * (1.0f + kVibrantAmount * kVibrantWarm) + 1e-4f, qPrintable(name));
                QVERIFY2(hueDifference(after.h, before.h) < 0.5f && std::fabs(after.l - before.l) < 2e-3f, qPrintable(name));
            }
        }
    }

    //! A grey scene stays grey: mountains and slate with a faint blue, mist, a cloud's bluish shading and shadow, a
    //! sea-green grey. (Raised, a grey film turned blue and its clouds lost their shapes.)
    void faintTintsStay()
    {
        const int swatches[][3] = {{118, 124, 130}, {110, 120, 135}, {90, 100, 115}, {150, 160, 175}, {205, 212, 225}, {180, 190, 205},
                                   {110, 130, 120}, {235, 240, 248}};
        for (const auto &s : swatches) {
            const Rgb c = fromSrgb(s[0], s[1], s[2]);
            QVERIFY2(distance(vibrant(c, false, true), c) < 1e-4f, qPrintable(QStringLiteral("%1 %2 %3").arg(s[0]).arg(s[1]).arg(s[2])));
            QVERIFY(distance(from2020(vibrant(to2020(c), true, false)), c) < 1e-4f);
        }
        // Near white a tint needs more to count than in the middle: the same tint raised less in a bright cloud.
        const Rgb mid = fromSrgb(100, 125, 150);
        const Rgb bright = fromSrgb(200, 225, 250);
        const float midGain = lch(vibrant(mid, false, true)).c / lch(mid).c;
        const float brightGain = lch(vibrant(bright, false, true)).c / lch(bright).c;
        QVERIFY2(brightGain < midGain, qPrintable(QStringLiteral("bright %1, middle %2").arg(brightGain).arg(midGain)));
    }

    //! Blue, green and hazel's green-gold eyes, a sky, foliage: more chroma, the same hue and lightness; the duller the
    //! more (a grey-blue iris gains more than a vivid blue one).
    void eyesBecomeVivid()
    {
        struct Swatch {
            int r, g, b;
            float least; // its chroma at least this many times (hazel: as far as SDR's colours reach)
        };
        const Swatch swatches[] = {{100, 130, 160, 1.5f}, {60, 120, 190, 1.3f}, {90, 130, 70, 1.4f}, {140, 130, 60, 1.3f},
                                   {120, 170, 230, 1.4f}, {60, 110, 40, 1.25f}, {0, 160, 255, 1.0f}}; // the last on SDR's edge already: as it is
        float previousGain = 10.0f;
        for (const Swatch &s : swatches) {
            const Rgb c = fromSrgb(s.r, s.g, s.b);
            const Rgb v = vibrant(c, false, true);
            const Lch before = lch(c);
            const Lch after = lch(v);
            const QString name = QStringLiteral("%1 %2 %3: chroma %4 -> %5").arg(s.r).arg(s.g).arg(s.b).arg(before.c).arg(after.c);
            QVERIFY2(after.c >= before.c * s.least, qPrintable(name));
            QVERIFY2(after.c <= before.c * (1.0f + kVibrantAmount) + 1e-4f, qPrintable(name));
            QVERIFY2(hueDifference(after.h, before.h) < 0.5f, qPrintable(name));
            QVERIFY2(std::fabs(after.l - before.l) < 2e-3f, qPrintable(name));
            if (s.r == 60 && s.g == 120) {
                QVERIFY2(after.c / before.c < previousGain, "the grey-blue iris gains more than the blue one");
            }
            previousGain = after.c / before.c;
        }
    }

    //! The most vivid colours (sRGB's own blue, red, magenta: SDR's edge), pinks, magentas and purples: not changed.
    void vividAndPurplesStay()
    {
        for (const Rgb &c : {fromSrgb(0, 0, 255), fromSrgb(255, 0, 0), fromSrgb(255, 0, 255), fromSrgb(150, 90, 200), fromSrgb(180, 60, 200),
                             fromSrgb(230, 150, 220)}) {
            QVERIFY(distance(vibrant(c, false, true), c) < 1e-4f);
        }
    }

    //! Never past what the headset shows: an SDR film's colours stay within BT.709 0..1; an HDR film's within the panel's
    //! primaries (BT.2020's own extremes, already past them, stay as they are). Hue kept everywhere.
    void staysShown()
    {
        std::mt19937 random(7);
        std::uniform_real_distribution<float> unit(0.0f, 1.0f);
        int raised = 0;
        for (int i = 0; i < 20000; ++i) {
            const Rgb c{unit(random), unit(random), unit(random)};
            const Rgb v = vibrant(c, false, true);
            for (const float x : v) {
                QVERIFY2(x >= -1e-4f && x <= 1.0f + 1e-4f, "within BT.709 and its white");
            }
            if (lch(c).c > 0.01f) {
                QVERIFY(hueDifference(lch(v).h, lch(c).h) < 0.5f);
            }
            raised += distance(v, c) > 1e-3f ? 1 : 0;
            // HDR: up to 10 times the reference white, BT.2020 values.
            const Rgb h{unit(random) * 10.0f, unit(random) * 10.0f, unit(random) * 10.0f};
            const Rgb hv = vibrant(h, true, false);
            const Rgb on709 = from2020(hv);
            const Rgb panel{0.7587128f * on709[0] + 0.2122001f * on709[1] + 0.0290871f * on709[2],
                            0.0108714f * on709[0] + 0.9804495f * on709[1] + 0.0086791f * on709[2],
                            0.0174210f * on709[0] + 0.0791179f * on709[1] + 0.9034610f * on709[2]};
            const bool changed = std::fabs(hv[0] - h[0]) + std::fabs(hv[1] - h[1]) + std::fabs(hv[2] - h[2]) > 1e-4f;
            if (changed) {
                QVERIFY2(panel[0] >= -2e-4f && panel[1] >= -2e-4f && panel[2] >= -2e-4f, "within the panel's primaries");
            }
        }
        QVERIFY2(raised > 2000, "a good part of all colours is raised"); // not a filter that does nothing
        const Rgb pure2020Green{0.0f, 1.0f, 0.0f};
        QCOMPARE(vibrant(pure2020Green, true, false), pure2020Green);
    }
};

QTEST_GUILESS_MAIN(TestVibrance)
#include "tst_vibrance.moc"

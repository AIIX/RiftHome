// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// The measurements of the 3D pipeline checked against known answers before they are trusted: the synthetic scenes'
// truth (a pixel's colour is where the truth says it was), a known move found along a row, a line's centre found to a
// fraction of a pixel, a change in a field seen, and the whole sequence run through the real shaders.
#include "Measures.hpp"
#include "Sequence.hpp"
#include "Synthetic.hpp"
#include "WarpRunner.hpp"

#include <QTest>

#include <cmath>

using namespace RiftHome::Video3dMetrics;

namespace
{

//! A smooth texture that does not repeat within a patch's reach, sampled exactly at any position.
float pattern(float x, float y)
{
    return 0.5f + 0.15f * std::sin(0.71f * x + 0.29f * y) + 0.12f * std::sin(1.37f * x - 0.53f * y) + 0.1f * std::sin(0.23f * x + 1.13f * y)
        + 0.08f * std::sin(2.09f * x + 0.17f * y);
}

Gray grayOf(int width, int height, float (*f)(float, float), float shift)
{
    Gray g;
    g.width = width;
    g.height = height;
    g.values.resize(size_t(width) * height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            g.values[size_t(y) * width + x] = f(float(x) + 0.5f - shift, float(y) + 0.5f);
        }
    }
    return g;
}

//! A row with lines of @p widths centred at @p centres (area coverage: exact at any position), bright on 0.1.
Gray linesRow(int width, const std::vector<float> &centres, const std::vector<float> &widths)
{
    Gray g;
    g.width = width;
    g.height = 1;
    g.values.assign(size_t(width), 0.1f);
    for (size_t l = 0; l < centres.size(); ++l) {
        const float a = centres[l] - widths[l] / 2.0f, b = centres[l] + widths[l] / 2.0f;
        for (int x = 0; x < width; ++x) {
            const float cover = std::max(0.0f, std::min(b, float(x + 1)) - std::max(a, float(x)));
            g.values[size_t(x)] += 0.8f * cover;
        }
    }
    return g;
}

} // namespace

class TestMetrics : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! Each pixel's colour is the colour the picture before had where the truth says it was; uncovered pixels have no
    //! correspondence and are marked.
    void theTruthIsTrue()
    {
        for (Scene scene : {Scene::Noise, Scene::MovingSquare, Scene::Caption, Scene::ThinLines}) {
            const int w = 240, h = 136;
            const Frame before = makeFrame(scene, 4, w, h), now = makeFrame(scene, 5, w, h);
            const Gray a = grayFromFloats(before.rgba.data(), w, h, Encoding::Linear), b = grayFromFloats(now.rgba.data(), w, h, Encoding::Linear);
            std::vector<double> differences;
            size_t exposed = 0;
            for (int y = 2; y < h - 2; ++y) {
                for (int x = 2; x < w - 2; ++x) {
                    const size_t i = size_t(y) * w + x;
                    if (!std::isfinite(now.fromX[i])) {
                        QCOMPARE(int(now.region[i]), int(Exposed));
                        ++exposed;
                        continue;
                    }
                    if (now.region[i] == Boundary || now.region[i] == ThinLine || now.region[i] == CaptionText) {
                        continue; // (mixed pixels: bilinear across an edge is not the edge moved)
                    }
                    differences.push_back(std::abs(double(b.at(x, y)) - double(a.bilinear(now.fromX[i], now.fromY[i]))));
                }
            }
            const Spread s = spreadOf(differences);
            QVERIFY2(s.p50 < 0.004 && s.p99 < 0.03, qPrintable(QStringLiteral("%1: p50 %2 p99 %3").arg(QLatin1String(sceneName(scene))).arg(s.p50).arg(s.p99)));
            if (scene == Scene::MovingSquare) {
                // The strip the square left: 1.3 pixels of its height (one or two columns of pixels' centres).
                const float size = float(std::min(w, h)) * 0.35f;
                QVERIFY(exposed >= size_t(size) - 2 && exposed <= size_t(2.0f * size) + 2);
            }
        }
    }

    //! A texture moved a fraction of a pixel or several along its rows is found that far along, to a fiftieth of a pixel
    //! whatever the fraction; a repeating one is marked ambiguous.
    void aKnownMoveIsFound()
    {
        const Gray source = grayOf(200, 40, pattern, 0.0f);
        for (float move : {-3.1f, 0.5f, 1.75f, 2.3f}) {
            const Gray moved = grayOf(200, 40, pattern, move);
            for (float x = 30.5f; x < 170.0f; x += 7.3f) {
                for (float y = 10.5f; y < 30.0f; y += 6.0f) {
                    const RowMatch m = matchAlongRow(source, moved, x, y, 5, 12);
                    QVERIFY2(m.score > 0.9f, qPrintable(QString::number(m.score)));
                    QVERIFY(!m.ambiguous);
                    QVERIFY2(std::abs(m.x - x - move) < 0.02f, qPrintable(QStringLiteral("move %1 at %2: %3").arg(move).arg(x).arg(m.x - x)));
                }
            }
        }
        const auto stripes = [](float x, float) {
            return 0.5f + 0.4f * std::sin(2.0f * 3.14159265f * x / 6.0f);
        };
        const Gray a = grayOf(200, 40, stripes, 0.0f), b = grayOf(200, 40, stripes, 1.0f);
        QVERIFY(matchAlongRow(a, b, 100.5f, 20.5f, 5, 12).ambiguous);
    }

    //! A line 1 or 2 pixels wide anywhere between pixels: its centre to a twentieth of a pixel; two lines 5 pixels
    //! apart: two peaks.
    void aLineCentreIsFound()
    {
        for (float width : {1.0f, 2.0f}) {
            for (float centre = 20.0f; centre < 21.0f; centre += 0.1f) {
                const Crossing c = ridgeCrossing(linesRow(48, {centre}, {width}), 0, 20.0f, 6, true);
                QCOMPARE(c.peaks, 1);
                QVERIFY2(std::abs(c.x - centre) < 0.05f, qPrintable(QStringLiteral("width %1 at %2: %3").arg(width).arg(centre).arg(c.x)));
            }
        }
        QCOMPARE(ridgeCrossing(linesRow(48, {18.3f, 23.3f}, {1.0f, 1.0f}), 0, 20.0f, 8, true).peaks, 2);
    }

    //! A field moving with its content has no residual along the true motion; the same field with 0.15 added every other
    //! picture has 0.15 everywhere.
    void aChangeIsSeen()
    {
        const int w = 120, h = 60;
        std::vector<float> before(size_t(w) * h), now(before.size()), offset(before.size()), fromX(before.size()), fromY(before.size());
        std::vector<uint8_t> region(before.size(), Moving);
        const auto field = [](float x, float y) {
            return 0.5f + 0.3f * std::sin(x / 9.0f) * std::cos(y / 11.0f);
        };
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * w + x;
                const float cx = float(x) + 0.5f, cy = float(y) + 0.5f;
                before[i] = field(cx, cy);
                now[i] = field(cx - 0.7f, cy - 0.2f);
                offset[i] = now[i] + 0.15f;
                fromX[i] = cx - 0.7f;
                fromY[i] = cy - 0.2f;
            }
        }
        const RegionSpreads still = temporalResidual(before, now, w, h, fromX, fromY, region, 100.0);
        QVERIFY2(still.region[Moving].p99 < 0.1, qPrintable(QString::number(still.region[Moving].p99))); // bilinear's own error (in thousandths of the field)
        QVERIFY(still.covered[Moving] > size_t(w * h * 9 / 10));
        const RegionSpreads changed = temporalResidual(before, offset, w, h, fromX, fromY, region, 100.0);
        QVERIFY(std::abs(changed.region[Moving].p50 - 15.0) < 0.05);
    }

    //! A scene through the pipeline's own stages and the real shaders: measured, every kind of measurement with values.
    void aSequenceRuns()
    {
        RiftHome::Video3dReplay::WarpRunner runner;
        if (!runner.ready()) {
            QSKIP("no Vulkan device here");
        }
        SequenceSettings s;
        s.width = 256;
        s.height = 144;
        s.depthWidth = 128;
        s.depthHeight = 72;
        s.shownWidth = 192;
        s.shownHeight = 108;
        s.pictures = 4;
        const SequenceReport noise = runSequence(Scene::Noise, s, runner);
        QVERIFY2(noise.ran, qPrintable(noise.notes.join(QLatin1String("; "))));
        QVERIFY(noise.shiftResidual.covered[Moving] > 0);
        QVERIFY(noise.eyeChange[0].covered[Moving] > noise.eyeChange[0].total[Moving] / 2);
        QVERIFY(noise.eyeChange[1].covered[Moving] > noise.eyeChange[1].total[Moving] / 2);
        QVERIFY(noise.fill[0][0] > 0.5 && noise.fill[1][0] > 0.5);
        const SequenceReport lines = runSequence(Scene::ThinLines, s, runner);
        QVERIFY(lines.ran);
        QVERIFY(lines.lines[0].crossings > 0 && lines.lines[1].crossings > 0);
    }
};

QTEST_MAIN(TestMetrics)
#include "tst_metrics.moc"

// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// The 3D video warp (src/xr/shaders/video3d_warp.comp) run on a Vulkan device (lavapipe where there is no GPU): both
// eyes' pictures from a picture and a shift map, checked against what a correct warp must give. A known fault is marked
// as an expected failure until the warp is corrected.
#include <QFloat16>
#include <QtTest>

#include "WarpRunner.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{

using RiftHome::Video3dReplay::WarpRunner;
using Rgb = std::array<float, 3>;

//! Both eyes' pictures, @p w x @p h each (the left eye first), and the shader's diagnostics for each (when asked).
struct Eyes {
    std::vector<Rgb> left;
    std::vector<Rgb> right;
    std::vector<std::array<float, 4>> debug[2];
};

//! What else the warp is given: the shift's own size (none: the picture's), the picture as a part of a larger one,
//! diagnostics (over the whole picture).
struct Options {
    int shiftWidth = 0;
    int shiftHeight = 0;
    int view[4] = {0, 0, 0, 0};
    bool debug = false;
};

/*!
 * The warp (WarpRunner: as XrCompositor records it) on @p picture (@p w x @p h, values as stored, 16-bit floats) and
 * @p shift (a share of the width; the film box all of it).
 */
Eyes warp(WarpRunner &runner, const std::vector<Rgb> &picture, int w, int h, const std::vector<float> &shift, const Options &options = {})
{
    WarpRunner::Input in;
    in.width = w;
    in.height = h;
    in.half = true;
    in.pixels.resize(w * h * 8);
    auto *halves = reinterpret_cast<qfloat16 *>(in.pixels.data());
    for (size_t i = 0; i < picture.size(); ++i) {
        for (int c = 0; c < 3; ++c) {
            halves[i * 4 + c] = qfloat16(picture[i][c]);
        }
        halves[i * 4 + 3] = qfloat16(1.0f);
    }
    in.shiftWidth = options.shiftWidth > 0 ? options.shiftWidth : w;
    in.shiftHeight = options.shiftHeight > 0 ? options.shiftHeight : h;
    in.shift = shift;
    in.film[2] = in.shiftWidth - 1;
    in.film[3] = in.shiftHeight - 1;
    std::copy(std::begin(options.view), std::end(options.view), std::begin(in.view));
    in.debugRect = options.debug ? QRect(0, 0, w, h) : QRect();
    WarpRunner::Output out;
    Eyes eyes;
    if (!runner.run(in, out)) {
        return eyes;
    }
    for (int e = 0; e < 2; ++e) {
        const auto *values = reinterpret_cast<const qfloat16 *>((e == 0 ? out.left : out.right).constData());
        std::vector<Rgb> &eye = e == 0 ? eyes.left : eyes.right;
        eye.resize(picture.size());
        for (size_t i = 0; i < picture.size(); ++i) {
            for (int c = 0; c < 3; ++c) {
                eye[i][c] = float(values[i * 4 + c]);
            }
        }
        eyes.debug[e] = out.decisions[e];
    }
    return eyes;
}

//! A picture whose green channel says which column each value came from (column / width), red 0.2, blue 0.8.
std::vector<Rgb> columnRamp(int w, int h)
{
    std::vector<Rgb> picture(size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            picture[size_t(y) * w + x] = {0.2f, float(x) / float(w), 0.8f};
        }
    }
    return picture;
}

} // namespace

class TestVideo3dWarp : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        m_runner = std::make_unique<WarpRunner>();
        if (m_runner->ready()) {
            qInfo().noquote() << "on" << m_runner->deviceName();
        }
    }

    //! No shift: both eyes are the picture, every pixel (the conversion path adds nothing of its own).
    void zeroShiftCopiesThePicture()
    {
        if (!m_runner->ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 64, h = 8;
        const std::vector<Rgb> picture = columnRamp(w, h);
        const Eyes eyes = warp(*m_runner, picture, w, h, std::vector<float>(size_t(w) * h, 0.0f));
        for (size_t i = 0; i < picture.size(); ++i) {
            for (int c = 0; c < 3; ++c) {
                QVERIFY2(std::abs(eyes.left[i][c] - picture[i][c]) < 1e-3f && std::abs(eyes.right[i][c] - picture[i][c]) < 1e-3f,
                         qPrintable(QStringLiteral("pixel %1 channel %2: %3 / %4, not %5").arg(i).arg(c).arg(eyes.left[i][c]).arg(eyes.right[i][c]).arg(picture[i][c])));
            }
        }
    }

    //! One plane behind the window: each eye is the picture moved by half the shift, one each way, whole numbers of
    //! pixels or not (the colour between pixels exact on a ramp).
    void aPlaneMovesWhole_data()
    {
        QTest::addColumn<float>("pixels");
        QTest::newRow("4 pixels between the eyes") << 4.0f;
        QTest::newRow("3 pixels (1.5 each eye)") << 3.0f;
        QTest::newRow("2.5 pixels (1.25 each eye)") << 2.5f;
    }
    void aPlaneMovesWhole()
    {
        if (!m_runner->ready()) {
            QSKIP("no Vulkan device here");
        }
        QFETCH(float, pixels);
        const int w = 64, h = 8;
        const Eyes eyes = warp(*m_runner, columnRamp(w, h), w, h, std::vector<float>(size_t(w) * h, pixels / float(w)));
        const float half = pixels / 2.0f;
        for (int y = 0; y < h; ++y) {
            for (int x = 6; x < w - 6; ++x) {
                // The left eye's pixel x shows the picture at x + half (each pixel moved left by half), the right eye's at x - half.
                const float left = eyes.left[size_t(y) * w + x][1] * float(w);
                const float right = eyes.right[size_t(y) * w + x][1] * float(w);
                QVERIFY2(std::abs(left - (float(x) + half)) < 0.05f && std::abs(right - (float(x) - half)) < 0.05f,
                         qPrintable(QStringLiteral("column %1: the left eye from %2, the right from %3 (expected %4 and %5)")
                                        .arg(x).arg(left).arg(right).arg(float(x) + half).arg(float(x) - half)));
            }
        }
    }

    /*!
     * A near surface at the window (no shift) left of column 32, a far one behind it right of it. In the left eye the far
     * surface moves left under the near one: eye column 32, just right of the near surface's last pixel (31, at a whole
     * column: it covers 31 only), must show the far pixel that lands there (from column 32 + half the shift), its depth
     * and its colour from the same pixel. The scatter gives the near pixel column 32 too, at full priority, and the
     * resolve then takes the colour at the near pixel's shift: the far surface's colour from the wrong column, with the
     * near one's depth. Expected to fail until the scatter writes by coverage and the colour comes from the winning pixel.
     */
    void aStepTakesColourAndDepthFromOnePixel()
    {
        if (!m_runner->ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 64, h = 8, step = 32;
        const float pixels = 6.0f; // between the eyes: 3 each
        std::vector<Rgb> picture = columnRamp(w, h);
        std::vector<float> shift(size_t(w) * h, 0.0f);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (x < step) {
                    picture[size_t(y) * w + x] = {1.0f, 0.0f, 0.0f}; // near: red
                } else {
                    shift[size_t(y) * w + x] = pixels / float(w);
                }
            }
        }
        const Eyes eyes = warp(*m_runner, picture, w, h, shift);
        const int y = h / 2;
        const Rgb nearSide = eyes.left[size_t(y) * w + step - 1];
        QVERIFY2(nearSide[0] > 0.9f, "the near surface's last pixel in the left eye: still the near surface");
        const Rgb beside = eyes.left[size_t(y) * w + step];
        const float from = beside[1] * float(w);
        qInfo().noquote() << QStringLiteral("left eye column %1: red %2, from column %3 (the far pixel landing there is from %4)")
                                 .arg(step).arg(beside[0]).arg(from, 0, 'f', 2).arg(float(step) + pixels / 2.0f);
        QVERIFY2(beside[0] < 0.5f && std::abs(from - (float(step) + pixels / 2.0f)) < 0.5f,
                 qPrintable(QStringLiteral("left eye column %1 shows the far surface from column %2 (red %3), not from %4")
                                .arg(step).arg(from).arg(beside[0]).arg(float(step) + pixels / 2.0f)));
    }

    /*!
     * The shader's diagnostics change nothing it makes: the step's eyes with them on are the eyes with them off, bit for
     * bit. And they say what happened: left eye column 32 was won by the near surface's pixel 31 and sampled column 32
     * (the fault above); in the right eye the same second write narrows the uncovered gap to a stretched crack.
     */
    void diagnosticsLeaveTheEyesAlone()
    {
        if (!m_runner->ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 64, h = 8, step = 32;
        std::vector<Rgb> picture = columnRamp(w, h);
        std::vector<float> shift(size_t(w) * h, 0.0f);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                if (x < step) {
                    picture[size_t(y) * w + x] = {1.0f, 0.0f, 0.0f};
                } else {
                    shift[size_t(y) * w + x] = 6.0f / float(w);
                }
            }
        }
        const Eyes plain = warp(*m_runner, picture, w, h, shift);
        Options options;
        options.debug = true;
        const Eyes diagnosed = warp(*m_runner, picture, w, h, shift, options);
        QVERIFY(plain.left == diagnosed.left);
        QVERIFY(plain.right == diagnosed.right);
        const size_t pixels = size_t(w) * h;
        const int y = h / 2;
        const auto resolved = [&](int eye, int x) {
            return diagnosed.debug[eye][pixels + size_t(y) * w + x];
        };
        const auto scattered = [&](int eye, int x) {
            return diagnosed.debug[eye][size_t(y) * w + x];
        };
        QCOMPARE(scattered(0, 10)[1], 1.0f); // inside the near surface: bilinear
        QCOMPARE(scattered(0, 50)[1], 1.0f); // inside the far one
        QVERIFY(scattered(0, step)[1] >= 2.0f); // at the step: guided
        QCOMPARE(resolved(0, step)[0], 0.0f); // a pixel landed
        QVERIFY(resolved(0, step)[1] >= float(step + 2)); // the far surface's pixel won (the near one covers only up to 32)
        QVERIFY(std::abs(resolved(0, step)[3] - float(step + 3)) < 0.5f); // and its own column was sampled (35)
        // The right eye: the far surface moved right by 3, opening columns 32 to 34 beside the near surface. The near
        // pixel stays in its own column, and the 3-pixel gap is filled from behind (class 2), not stretched across the
        // step between the two surfaces.
        QCOMPARE(resolved(1, step - 1)[0], 0.0f);
        QCOMPARE(resolved(1, step - 1)[1], float(step - 1));
        for (int x = step; x < step + 3; ++x) {
            QCOMPARE(resolved(1, x)[0], 2.0f);
        }
    }

    /*!
     * A replay of a recorded crop: the picture's part warped with its place in the whole (view) makes, away from the
     * crop's edges, every decision warping the whole picture makes there, and the same colours, bit for bit. The shift at a quarter of the picture's size, as
     * in use (518 x 294 for a 4K picture), so the guided enlargement takes part.
     */
    void aCropWarpsAsTheWholeDoes()
    {
        if (!m_runner->ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 128, h = 32, sw = 32, sh = 8;
        std::vector<Rgb> picture(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float v = 0.5f + 0.4f * std::sin(0.37f * float(x) + 0.71f * float(y));
                picture[size_t(y) * w + x] = (x / 9 + y / 7) % 3 == 0 ? Rgb{v, 0.1f, 0.9f - 0.5f * v} : Rgb{0.2f, v, 0.4f};
            }
        }
        std::vector<float> shift(size_t(sw) * sh);
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                shift[size_t(y) * sw + x] = ((x / 5 + y / 3) % 2 == 0 ? 3.0f : 7.5f) / float(w); // near and far patches
            }
        }
        const Eyes whole = warp(*m_runner, picture, w, h, shift, [&] {
            Options o;
            o.shiftWidth = sw;
            o.shiftHeight = sh;
            o.debug = true;
            return o;
        }());
        const int x0 = 32, cw = 64; // the crop: columns 32..95, every row
        std::vector<Rgb> crop(size_t(cw) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < cw; ++x) {
                crop[size_t(y) * cw + x] = picture[size_t(y) * w + x0 + x];
            }
        }
        Options o;
        o.shiftWidth = sw;
        o.shiftHeight = sh;
        o.view[0] = x0;
        o.view[1] = 0;
        o.view[2] = w;
        o.view[3] = h;
        o.debug = true;
        const Eyes part = warp(*m_runner, crop, cw, h, shift, o);
        const int margin = 16; // the largest move (3.75 px), the guide's footprint, the colour's taps, a gap's search
        // Every decision the same (how the shift was enlarged and the shift itself, where each pixel landed, how each eye
        // pixel was made, the winning pixel's column (less the crop's origin) and nearness, the column sampled), and the
        // same colours, bit for bit: the shader works out places in the whole picture's columns, so a crop does the same
        // float arithmetic as the whole.
        const size_t wholePixels = size_t(w) * h, partPixels = size_t(cw) * h;
        int compared = 0;
        for (int eye = 0; eye < 2; ++eye) {
            const std::vector<Rgb> &wholeEye = eye == 0 ? whole.left : whole.right;
            const std::vector<Rgb> &partEye = eye == 0 ? part.left : part.right;
            for (int y = 0; y < h; ++y) {
                for (int x = margin; x < cw - margin; ++x) {
                    const size_t i = size_t(y) * w + x0 + x, j = size_t(y) * cw + x;
                    const auto &ws = whole.debug[eye][i], &ps = part.debug[eye][j];
                    const auto &wr = whole.debug[eye][wholePixels + i], &pr = part.debug[eye][partPixels + j];
                    const QString at = QStringLiteral("eye %1 column %2 row %3").arg(eye).arg(x0 + x).arg(y);
                    QVERIFY2(ws[0] == ps[0] && ws[1] == ps[1] && ws[2] == ps[2] && ws[3] == ps[3],
                             qPrintable(at + QStringLiteral(": the scatter's shift, its enlargement or where it landed")));
                    QVERIFY2(wr[0] == pr[0], qPrintable(at + QStringLiteral(": how the eye pixel was made")));
                    if (wr[0] == 0.0f) {
                        QVERIFY2(wr[1] == pr[1] + float(x0) && wr[2] == pr[2], qPrintable(at + QStringLiteral(": the winning pixel")));
                    }
                    QVERIFY2(wr[3] == pr[3], qPrintable(at + QStringLiteral(": the column sampled %1 against %2").arg(pr[3]).arg(wr[3])));
                    QVERIFY2(wholeEye[i] == partEye[j], qPrintable(at + QStringLiteral(": the colour")));
                    ++compared;
                }
            }
        }
        QCOMPARE(compared, 2 * (cw - 2 * margin) * h);
    }

private:
    std::unique_ptr<WarpRunner> m_runner;
};

QTEST_MAIN(TestVideo3dWarp)
#include "tst_video3dwarp.moc"

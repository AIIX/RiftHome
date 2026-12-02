// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthWorker.hpp"
#include "video3d/Stereo3d.hpp"
#include "video3d/Video3d.hpp"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <algorithm>
#include <cmath>

using namespace RiftHome::Video3d;

namespace
{

//! A picture of detail as a photo has: soft blobs (value noise on a 12-pixel grid, from @p seed) with a little grain,
//! over a sky-to-ground gradient.
std::vector<uint8_t> texture(int width, int height, uint32_t seed)
{
    const auto random = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 24);
    };
    constexpr int cell = 12;
    const int gw = width / cell + 2;
    const int gh = height / cell + 2;
    std::vector<float> grid(size_t(gw) * gh);
    for (float &v : grid) {
        v = random();
    }
    std::vector<uint8_t> rgba(size_t(width) * height * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const float fx = float(x) / cell;
            const float fy = float(y) / cell;
            const int ix = int(fx);
            const int iy = int(fy);
            const float tx = fx - ix;
            const float ty = fy - iy;
            const auto g = [&](int gx, int gy) {
                return grid[size_t(gy) * gw + gx];
            };
            const float top = g(ix, iy) + (g(ix + 1, iy) - g(ix, iy)) * tx;
            const float bottom = g(ix, iy + 1) + (g(ix + 1, iy + 1) - g(ix, iy + 1)) * tx;
            const float blob = top + (bottom - top) * ty;
            const float gradient = 40.0f + 120.0f * float(y) / float(height);
            const uint8_t v = uint8_t(std::clamp(gradient * 0.5f + blob * 0.45f + random() * 0.03f, 0.0f, 255.0f));
            uint8_t *p = &rgba[(size_t(y) * width + x) * 4];
            p[0] = p[1] = p[2] = v;
            p[3] = 255;
        }
    }
    return rgba;
}

//! @p a and @p b (each width x height) side by side (or one over the other), @p b moved @p shift pixels sideways.
std::vector<uint8_t> twoInOne(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, int width, int height, bool sideBySide, int shift)
{
    const int w = sideBySide ? 2 * width : width;
    const int h = sideBySide ? height : 2 * height;
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int bx = std::clamp(x - shift, 0, width - 1);
            std::copy_n(&a[(size_t(y) * width + x) * 4], 4, &rgba[(size_t(y) * w + x) * 4]);
            const size_t to = sideBySide ? (size_t(y) * w + width + x) * 4 : (size_t(y + height) * w + x) * 4;
            std::copy_n(&b[(size_t(y) * width + bx) * 4], 4, &rgba[to]);
        }
    }
    return rgba;
}

} // namespace

class TestVideo3d : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! The models offered: each downloadable from one pinned revision, its checksum and size known, its licence named.
    void modelsAreComplete()
    {
        QVERIFY(!depthModels().empty());
        for (const DepthModel &model : depthModels()) {
            QVERIFY(!model.id.isEmpty() && !model.name.isEmpty());
            QVERIFY(!model.files.empty());
            QVERIFY(model.files.front().name.endsWith(QLatin1String(".onnx")));
            for (const ModelFile &file : model.files) {
                QVERIFY2(file.url.startsWith(QLatin1String("https://")) && file.url.contains(QLatin1String("/resolve/")), qPrintable(file.url));
                QVERIFY2(!file.url.contains(QLatin1String("/resolve/main/")), "pinned to a revision, not a branch");
                QCOMPARE(file.sha256.size(), 64);
                QVERIFY(file.bytes > 0);
            }
            QCOMPARE(depthModelAt(modelPath(model)), &model);
            QVERIFY(!model.license.isEmpty() && !model.source.isEmpty());
            QCOMPARE(depthModel(model.id), &model);
        }
        QVERIFY(!depthModel(QStringLiteral("no-such-model")));
    }

    void runtimesByName()
    {
        QCOMPARE(runtimeFromId(QStringLiteral("tensorrt")), std::optional(Runtime::TensorRt));
        QCOMPARE(runtimeFromId(QStringLiteral("onnxruntime")), std::optional(Runtime::OnnxRuntime));
        QVERIFY(!runtimeFromId(QStringLiteral("cpu")));
        QCOMPARE(runtimeId(Runtime::TensorRt), QStringLiteral("tensorrt"));
        QCOMPARE(runtimeId(Runtime::OnnxRuntime), QStringLiteral("onnxruntime"));
        // TensorRT without an NVIDIA card: never offered.
        if (!nvidiaGpu()) {
            QVERIFY(!tensorRtStatus().available);
            QVERIFY(tensorRtStatus().reason.contains(QLatin1String("NVIDIA")));
        }
        // Unavailable: always a reason; available: none.
        for (const Runtime r : {Runtime::TensorRt, Runtime::OnnxRuntime}) {
            const RuntimeStatus s = runtimeStatus(r);
            QCOMPARE(s.available, s.reason.isEmpty());
        }
    }

    //! Ready only with a known runtime that is available and a model downloaded whole (a partial file is not).
    void readyNeedsARuntimeAndADownloadedModel()
    {
        QTemporaryDir home;
        qputenv("XDG_DATA_HOME", home.path().toLocal8Bit());
        const DepthModel &model = depthModels().front();
        QCOMPARE(modelsDir(), home.path() + QStringLiteral("/rift-home/models"));
        QVERIFY(!modelDownloaded(model));
        QVERIFY(QDir().mkpath(modelDir(model)));
        QFile file(modelPath(model));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(1000, '\0'));
        file.close();
        QVERIFY(!modelDownloaded(model)); // part of it
        QVERIFY(file.resize(model.files.front().bytes));
        QVERIFY(modelDownloaded(model));
        // A model of two files (an ONNX file with its weights beside it): downloaded only with both.
        DepthModel two;
        two.id = QStringLiteral("two-files");
        two.files = {{QStringLiteral("model.onnx"), QString(), QString(), 100}, {QStringLiteral("model.onnx_data"), QString(), QString(), 200}};
        const DepthModel *twoFiles = &two;
        QVERIFY(QDir().mkpath(modelDir(*twoFiles)));
        QFile first(modelPath(*twoFiles));
        QVERIFY(first.open(QIODevice::WriteOnly) && first.resize(twoFiles->files.front().bytes));
        first.close();
        QVERIFY(!modelDownloaded(*twoFiles));
        QFile second(modelDir(*twoFiles) + QLatin1Char('/') + twoFiles->files[1].name);
        QVERIFY(second.open(QIODevice::WriteOnly) && second.resize(twoFiles->files[1].bytes));
        second.close();
        QVERIFY(modelDownloaded(*twoFiles));
        QVERIFY(!ready({}));
        QVERIFY(!ready({{QStringLiteral("runtime"), QStringLiteral("cpu")}, {QStringLiteral("model"), model.id}}));
        QVERIFY(!ready({{QStringLiteral("runtime"), QStringLiteral("onnxruntime")}, {QStringLiteral("model"), QStringLiteral("none")}}));
        for (const Runtime r : {Runtime::TensorRt, Runtime::OnnxRuntime}) {
            QCOMPARE(ready({{QStringLiteral("runtime"), runtimeId(r)}, {QStringLiteral("model"), model.id}}), runtimeStatus(r).available);
        }
        qunsetenv("XDG_DATA_HOME");
    }

    //! The model's picture: the video's shape, the longer side 518, the sides multiples of 14 (at least 140).
    void inputSizeKeepsTheShape()
    {
        QCOMPARE(modelInputSize(1920, 1080), QSize(518, 294));
        QCOMPARE(modelInputSize(3840, 2160), QSize(518, 294));
        QCOMPARE(modelInputSize(3840, 1606), QSize(518, 210)); // 2.39:1
        QCOMPARE(modelInputSize(1080, 1920), QSize(294, 518)); // upright
        QCOMPARE(modelInputSize(1440, 1080), QSize(518, 392)); // 4:3
        QCOMPARE(modelInputSize(100, 100), QSize(518, 518));
        QCOMPARE(modelInputSize(4000, 500), QSize(518, 140)); // very wide: no thinner than 140
        QCOMPARE(modelInputSize(0, 0), QSize(518, 518));
    }

    //! The picture as the model takes it: three planes, each (v / 255 - mean) / deviation; resized between pixel centres.
    void inputIsPlanesNormalised()
    {
        const uint8_t pink[4 * 2 * 2] = {255, 0, 128, 255, 255, 0, 128, 255, 255, 0, 128, 255, 255, 0, 128, 255};
        std::vector<float> planes;
        prepareInput(pink, 2, 2, 8, QSize(3, 2), planes);
        QCOMPARE(planes.size(), size_t(3 * 3 * 2));
        const auto near = [](float a, float b) {
            return std::abs(a - b) < 1e-4f;
        };
        QVERIFY(near(planes[0], (1.0f - 0.485f) / 0.229f));
        QVERIFY(near(planes[6], (0.0f - 0.456f) / 0.224f));
        QVERIFY(near(planes[12 + 5], (128.0f / 255.0f - 0.406f) / 0.225f));
        // Black then white, two pixels made four: black, a quarter, three quarters, white.
        const uint8_t blackWhite[4 * 2] = {0, 0, 0, 255, 255, 255, 255, 255};
        prepareInput(blackWhite, 2, 1, 8, QSize(4, 1), planes);
        const float black = -0.485f / 0.229f;
        const float white = (1.0f - 0.485f) / 0.229f;
        QVERIFY(near(planes[0], black));
        QVERIFY(near(planes[1], black + 0.25f * (white - black)));
        QVERIFY(near(planes[2], black + 0.75f * (white - black)));
        QVERIFY(near(planes[3], white));
    }

    //! A 3D film's two pictures are alike (a little parallax apart); a 2D picture's halves are not, even under one sky.
    void halvesOfA3dFilmAreAlike()
    {
        const auto left = texture(259, 294, 1);
        const auto other = texture(259, 294, 2);
        const auto sbs = twoInOne(left, left, 259, 294, true, 4);
        QVERIFY(halvesAlike(sbs.data(), 518, 294, true) > 0.9f);
        QVERIFY(halvesAlike(sbs.data(), 518, 294, false) < 0.3f);
        const auto tb = twoInOne(left, left, 259, 294, false, -3);
        QVERIFY(halvesAlike(tb.data(), 259, 588, false) > 0.9f);
        QVERIFY(halvesAlike(tb.data(), 259, 588, true) < 0.3f);
        // A 2D picture: two different textures under the same sky-to-ground light, which alone would look alike.
        const auto flat = twoInOne(left, other, 259, 294, true, 0);
        QVERIFY(halvesAlike(flat.data(), 518, 294, true) < 0.3f);
        // Nothing to tell by: a plain gradient.
        std::vector<uint8_t> plain(size_t(518) * 294 * 4);
        for (int y = 0; y < 294; ++y) {
            for (int x = 0; x < 518; ++x) {
                uint8_t *p = &plain[(size_t(y) * 518 + x) * 4];
                p[0] = p[1] = p[2] = uint8_t(20 + y / 2);
                p[3] = 255;
            }
        }
        QVERIFY(std::isnan(halvesAlike(plain.data(), 518, 294, true)));
    }

    //! A kind once enough pictures agree; plain pictures are no vote either way.
    void aFilmsKindFromSeveralPictures()
    {
        const auto left = texture(259, 294, 7);
        const auto sbs = twoInOne(left, left, 259, 294, true, 3);
        PictureKindVote vote;
        std::vector<uint8_t> plain(size_t(518) * 294 * 4, 0);
        QVERIFY(elsewhereAlike(sbs.data(), 518, 294, true) < PictureKindVote::kElsewhere);
        for (int i = 0; i < PictureKindVote::kFilmVotes - 1; ++i) {
            QCOMPARE(vote.add(sbs.data(), 518, 294), PictureKind::Unknown);
            QCOMPARE(vote.add(plain.data(), 518, 294), PictureKind::Unknown);
        }
        QCOMPARE(vote.add(sbs.data(), 518, 294), PictureKind::SideBySide);
        QCOMPARE(vote.add(twoInOne(left, texture(259, 294, 8), 259, 294, true, 0).data(), 518, 294), PictureKind::SideBySide); // kept
        vote.reset();
        const auto flat = twoInOne(left, texture(259, 294, 9), 259, 294, true, 0);
        PictureKind kind = PictureKind::Unknown;
        for (int i = 0; i < PictureKindVote::kVotes; ++i) {
            kind = vote.add(flat.data(), 518, 294);
        }
        QCOMPARE(kind, PictureKind::Flat);
        vote.reset();
        const auto tb = twoInOne(left, left, 259, 294, false, 2);
        for (int i = 0; i < PictureKindVote::kFilmVotes; ++i) {
            kind = vote.add(tb.data(), 259, 588);
        }
        QCOMPARE(kind, PictureKind::TopBottom);
        // A 2D picture whose halves look alike (a pattern repeating across it, as tiles): alike at other places too,
        // so it is never a 3D film; undecided, in time 2D.
        vote.reset();
        std::vector<uint8_t> tiles(size_t(518) * 294 * 4);
        for (int y = 0; y < 294; ++y) {
            for (int x = 0; x < 518; ++x) {
                uint8_t *p = &tiles[(size_t(y) * 518 + x) * 4];
                p[0] = p[1] = p[2] = uint8_t(128 + 100 * std::sin(x * 2.0 * M_PI / 37.0) * std::sin(y * 2.0 * M_PI / 29.0));
                p[3] = 255;
            }
        }
        QVERIFY(halvesAlike(tiles.data(), 518, 294, true) > PictureKindVote::kAlike); // alike...
        QVERIFY(elsewhereAlike(tiles.data(), 518, 294, true) >= PictureKindVote::kElsewhere); // ...and elsewhere too
        for (int i = 0; i < PictureKindVote::kMostPictures - 1; ++i) {
            QCOMPARE(vote.add(tiles.data(), 518, 294), PictureKind::Unknown);
        }
        QCOMPARE(vote.add(tiles.data(), 518, 294), PictureKind::Flat);
    }

    /*!
     * Real films (only with RIFT_HOME_TEST_FILM_FRAMES: a folder of a film's pictures at the probe's size, in order;
     * RIFT_HOME_TEST_FILM_KIND: side, top or flat): the kind decided is the film's. Each picture's numbers printed.
     */
    void realFilmsAreRecognised()
    {
        const QString dir = qEnvironmentVariable("RIFT_HOME_TEST_FILM_FRAMES");
        if (dir.isEmpty()) {
            QSKIP("no film (RIFT_HOME_TEST_FILM_FRAMES)");
        }
        const QString kindName = qEnvironmentVariable("RIFT_HOME_TEST_FILM_KIND");
        const PictureKind expected = kindName == QLatin1String("side") ? PictureKind::SideBySide
            : kindName == QLatin1String("top")                         ? PictureKind::TopBottom
                                                                       : PictureKind::Flat;
        const QStringList files = QDir(dir).entryList({QStringLiteral("*.png")}, QDir::Files, QDir::Name);
        QVERIFY(!files.isEmpty());
        PictureKindVote vote;
        int decidedAt = -1;
        float lowestAlike = 2.0f;
        float highestElsewhere = -2.0f;
        for (int i = 0; i < files.size(); ++i) {
            const QImage image = QImage(QDir(dir).filePath(files[i])).convertToFormat(QImage::Format_RGBA8888);
            std::vector<uint8_t> rgba(size_t(image.width()) * image.height() * 4);
            for (int y = 0; y < image.height(); ++y) {
                std::copy_n(image.constScanLine(y), image.width() * 4, &rgba[size_t(y) * image.width() * 4]);
            }
            const float sbs = halvesAlike(rgba.data(), image.width(), image.height(), true);
            const float tb = halvesAlike(rgba.data(), image.width(), image.height(), false);
            const float elsewhere = elsewhereAlike(rgba.data(), image.width(), image.height(), expected != PictureKind::TopBottom);
            if (!std::isnan(expected == PictureKind::TopBottom ? tb : sbs)) {
                lowestAlike = std::min(lowestAlike, expected == PictureKind::TopBottom ? tb : sbs);
                if (!std::isnan(elsewhere)) {
                    highestElsewhere = std::max(highestElsewhere, elsewhere);
                }
            }
            if (qEnvironmentVariableIsSet("RIFT_HOME_TEST_FILM_VERBOSE")) {
                qInfo().noquote() << files[i] << "side by side" << sbs << "top and bottom" << tb << "elsewhere" << elsewhere;
            }
            if (vote.add(rgba.data(), image.width(), image.height()) != PictureKind::Unknown && decidedAt < 0) {
                decidedAt = i + 1;
            }
        }
        qInfo().noquote() << files.size() << "pictures: decided after" << decidedAt << "| lowest alike" << lowestAlike << "highest elsewhere" << highestElsewhere;
        QCOMPARE(vote.decided(), expected);
    }

    /*!
     * The right eye's picture: a near square in front of a far wall. The wall is behind the window (its pixels taken
     * from the left by its parallax), the square at about the window, keeping its shape; beside it the wall bends
     * (its parallax changing gradually). Each row takes the left picture's pixels once and in order: nothing of the
     * square twice (a copy of its edge), no gap.
     */
    //! Nothing set up (no runtime, no model): a 3D film is still recognised and shown, its model never needed; a 2D
    //! picture fails with what to set up, and stays 2D.
    void filmsNeedNoSetup()
    {
        const auto left = texture(259, 294, 7);
        const auto feed = [](DepthWorker &worker, const std::vector<uint8_t> &rgba, auto done) {
            QElapsedTimer waited;
            waited.start();
            uint64_t id = 0;
            while (!done() && waited.elapsed() < 5000) {
                worker.submit({rgba, 518, 294, ++id});
                QThread::msleep(5);
            }
        };
        DepthWorker film(Runtime::OnnxRuntime, QString(), QString());
        feed(film, twoInOne(left, left, 259, 294, true, 3), [&film] {
            return film.kind() == PictureKind::SideBySide;
        });
        QCOMPARE(film.kind(), PictureKind::SideBySide);
        QThread::msleep(50);
        QCOMPARE(film.model(), DepthWorker::Model::Waiting); // no model asked for
        DepthWorker flat(Runtime::OnnxRuntime, QString(), QString());
        feed(flat, twoInOne(left, texture(259, 294, 9), 259, 294, true, 0), [&flat] {
            return flat.model() == DepthWorker::Model::Failed;
        });
        QCOMPARE(flat.kind(), PictureKind::Flat);
        QCOMPARE(flat.model(), DepthWorker::Model::Failed);
        QVERIFY2(flat.error().contains(QStringLiteral("3D setup")), qPrintable(flat.error()));
    }

    void depthChoicesScaleTheShift()
    {
        // Settings' depth: low, moderate (the default, also for anything else), high.
        QCOMPARE(depthStrength(QStringLiteral("low")), 0.0125f);
        QCOMPARE(depthStrength(QStringLiteral("moderate")), 0.02f);
        QCOMPARE(depthStrength(QStringLiteral("high")), 0.03f);
        QCOMPARE(depthStrength(QString()), 0.02f);
        QCOMPARE(depthStrength(QStringLiteral("deeper")), 0.02f);
        // The nearest and the farthest things' shift apart: that share of the picture's width.
        const QSize size(200, 40);
        std::vector<float> depth(size_t(size.width()) * size.height(), 0.0f);
        for (int y = 10; y < 30; ++y) {
            for (int x = 80; x < 120; ++x) {
                depth[size_t(y) * size.width() + x] = 10.0f;
            }
        }
        for (const char *choice : {"low", "moderate", "high"}) {
            Parallax parallax;
            parallax.strength = depthStrength(QLatin1String(choice));
            std::vector<float> shift;
            parallax.rightShift(depth, size, shift);
            const float apart = shift[size_t(2) * size.width() + 20] - shift[size_t(20) * size.width() + 100]; // wall - square
            QVERIFY2(std::abs(apart - parallax.strength) < 1e-4f, qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(choice)).arg(apart)));
        }
    }

    void theRounderLookKeepsEdgesStill()
    {
        // A near square left of the middle, a wall behind: the rounder look's shift.
        const QSize size(518, 294);
        std::vector<float> depth(size_t(size.width()) * size.height(), 0.0f);
        for (int y = 80; y < 220; ++y) {
            for (int x = 100; x < 260; ++x) {
                depth[size_t(y) * size.width() + x] = 10.0f + 0.01f * float(x - 100); // with a little slope of its own
            }
        }
        Parallax parallax;
        parallax.strength = depthStrength(QStringLiteral("high"));
        parallax.rounder = true;
        std::vector<float> shift;
        QElapsedTimer timer;
        timer.start();
        parallax.rightShift(depth, size, shift);
        const qint64 ms = timer.elapsed();
        const auto at = [&](int x, int y) {
            return shift[size_t(y) * size.width() + x];
        };
        // The picture's left and right edges at the window: no shift there.
        for (int y = 0; y < size.height(); ++y) {
            QVERIFY2(std::abs(at(0, y)) < 0.01f * parallax.strength && std::abs(at(size.width() - 1, y)) < 0.01f * parallax.strength,
                     qPrintable(QStringLiteral("row %1: %2, %3").arg(y).arg(at(0, y)).arg(at(size.width() - 1, y))));
        }
        // The square in front, the wall behind, still the depth's whole range apart in the middle.
        QVERIFY2(at(180, 150) < 0.0f && at(400, 150) > 0.0f, "near in front, far behind");
        QVERIFY2(at(400, 150) - at(180, 150) > 0.9f * parallax.strength, qPrintable(QString::number(at(400, 150) - at(180, 150))));
        // Never folded: along each row, the right eye's picture takes the left one's pixels in order.
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 1; x < size.width(); ++x) {
                const float before = float(x - 1) - at(x - 1, y) * float(size.width());
                const float now = float(x) - at(x, y) * float(size.width());
                QVERIFY2(now > before, qPrintable(QStringLiteral("folded at %1,%2").arg(x).arg(y)));
            }
        }
        qInfo() << "the rounder look's shift at 518 x 294:" << ms << "ms (an optimised build: about 3, the classic 1.5)";
    }

    void theRightEyeBendsAroundNearThings()
    {
        const QSize size(200, 40);
        std::vector<float> depth(size_t(size.width()) * size.height(), 0.0f);
        for (int y = 10; y < 30; ++y) {
            for (int x = 80; x < 120; ++x) {
                depth[size_t(y) * size.width() + x] = 10.0f;
            }
        }
        Parallax parallax;
        std::vector<float> shift;
        parallax.rightShift(depth, size, shift);
        QCOMPARE(shift.size(), depth.size());
        const auto at = [&](int x, int y) {
            return shift[size_t(y) * size.width() + x];
        };
        const float wall = parallax.strength * parallax.convergence; // nearness 0
        const float square = parallax.strength * (parallax.convergence - 1.0f); // nearness 1
        const auto near = [](float a, float b) {
            return std::abs(a - b) < 1e-4f;
        };
        QVERIFY2(near(at(20, 20), wall), qPrintable(QString::number(at(20, 20))));
        QVERIFY2(near(at(20, 2), wall), "far above and beside the square: the wall");
        for (int x = 80; x < 120; ++x) {
            QVERIFY2(near(at(x, 20), square), qPrintable(QStringLiteral("the square keeps its own parallax at %1").arg(x)));
        }
        QVERIFY2(at(122, 20) > square && at(122, 20) < wall, "beside it the wall bends towards the square's parallax");
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 1; x < size.width(); ++x) {
                const float before = float(x - 1) - at(x - 1, y) * float(size.width());
                const float now = float(x) - at(x, y) * float(size.width());
                QVERIFY2(now > before, qPrintable(QStringLiteral("row %1: x %2 takes %3 after %4").arg(y).arg(x).arg(now).arg(before)));
                QVERIFY2(now - before < 2.0f, qPrintable(QStringLiteral("row %1: a gap at x %2").arg(y).arg(x)));
            }
        }
    }

    //! Something moving: its depth goes with it from one picture to the next (no trail behind it).
    void depthFollowsWhatMoves()
    {
        const QSize size(200, 20);
        const auto picture = [&](int from, float wall) {
            std::vector<float> depth(size_t(size.width()) * size.height(), wall);
            for (int y = 0; y < size.height(); ++y) {
                for (int x = from; x < from + 40; ++x) {
                    depth[size_t(y) * size.width() + x] = 10.0f;
                }
            }
            return depth;
        };
        Parallax parallax;
        std::vector<float> first;
        std::vector<float> second;
        parallax.rightShift(picture(40, 0.0f), size, first);
        parallax.rightShift(picture(120, 0.0f), size, second); // the square moved 80 pixels right
        const auto at = [&](const std::vector<float> &shift, int x) {
            return shift[size_t(10) * size.width() + x];
        };
        const float square = parallax.strength * (parallax.convergence - 1.0f);
        const float wall = parallax.strength * parallax.convergence;
        QVERIFY2(std::abs(at(second, 140) - square) < 1e-4f, "where the square is now: the square's");
        QVERIFY2(std::abs(at(second, 60) - wall) < 1e-4f, "where it was: the wall's (no trail)");
    }

    //! The CPU's part of a picture's depth, timed (printed): the picture made ready for the model, and the shift.
    void cpuWorkTimed()
    {
        const int w = 518;
        const int h = 294;
        std::vector<uint8_t> rgba = texture(w, h, 3);
        std::vector<float> planes;
        std::vector<float> depth(size_t(w) * h);
        for (size_t i = 0; i < depth.size(); ++i) {
            depth[i] = float((i * 7919) % 1000) / 100.0f;
        }
        Parallax parallax;
        std::vector<float> shift;
        // As a video: each picture's depth a little different (the farthest pinned at 0, their nearness halved towards 0
        // picture after picture: denormals, unless kept from it), 300 pictures first.
        for (int i = 0; i < 300; ++i) {
            depth[size_t(i) % depth.size()] += 0.001f;
            parallax.rightShift(depth, QSize(w, h), shift);
        }
        QElapsedTimer timer;
        timer.start();
        for (int i = 0; i < 50; ++i) {
            prepareInput(rgba.data(), w, h, w * 4, QSize(w, h), planes);
        }
        const double prepare = timer.nsecsElapsed() / 50.0 / 1e6;
        timer.restart();
        for (int i = 0; i < 50; ++i) {
            parallax.rightShift(depth, QSize(w, h), shift);
        }
        const double shiftMs = timer.nsecsElapsed() / 50.0 / 1e6;
        qInfo().noquote() << "the picture made ready" << prepare << "ms, the shift" << shiftMs << "ms";
    }

    /*!
     * The model at work (only with RIFT_HOME_TEST_DEPTH_MODEL: a downloaded model's path; RIFT_HOME_TEST_DEPTH_RUNTIME:
     * tensorrt or onnxruntime, the default): a checkered floor to the horizon under a sky. The floor at the picture's
     * bottom is the nearest: its depth larger than at the horizon's. Its times printed; the depth saved as a picture
     * to RIFT_HOME_ART_DIR.
     */
    void theModelSeesTheFloorNearer()
    {
        const QString model = qEnvironmentVariable("RIFT_HOME_TEST_DEPTH_MODEL");
        if (model.isEmpty()) {
            QSKIP("no model (RIFT_HOME_TEST_DEPTH_MODEL)");
        }
        const Runtime runtime = runtimeFromId(qEnvironmentVariable("RIFT_HOME_TEST_DEPTH_RUNTIME")).value_or(Runtime::OnnxRuntime);
        QTemporaryDir cache;
        const QString cacheDir = qEnvironmentVariable("RIFT_HOME_TEST_DEPTH_CACHE", cache.path());
        // The picture: 960 x 540, the horizon a third down; the floor's squares a metre, the eye 1.6 m above it.
        DepthWorker::Picture picture;
        picture.width = 960;
        picture.height = 540;
        picture.rgba.resize(size_t(4) * picture.width * picture.height);
        const float horizon = picture.height / 3.0f;
        const float focal = 700.0f;
        for (int y = 0; y < picture.height; ++y) {
            for (int x = 0; x < picture.width; ++x) {
                uint8_t *p = &picture.rgba[(size_t(y) * picture.width + x) * 4];
                if (y + 0.5f <= horizon + 1.0f) {
                    const float up = 1.0f - (y + 0.5f) / horizon;
                    p[0] = uint8_t(150 - 60 * up);
                    p[1] = uint8_t(190 - 50 * up);
                    p[2] = 235;
                } else {
                    const float z = 1.6f * focal / (y + 0.5f - horizon);
                    const float side = (x + 0.5f - picture.width / 2.0f) * z / focal;
                    const bool light = (int(std::floor(side)) + int(std::floor(z))) % 2 == 0;
                    const float fog = std::clamp(z / 60.0f, 0.0f, 1.0f);
                    const float shade = (light ? 220.0f : 60.0f) * (1.0f - fog) + 170.0f * fog;
                    p[0] = uint8_t(shade);
                    p[1] = uint8_t(shade * 0.95f);
                    p[2] = uint8_t(shade * 0.85f);
                }
                p[3] = 255;
            }
        }
        // A real picture instead (RIFT_HOME_TEST_DEPTH_PICTURE: a PNG or JPEG): its depth saved, no floor to check.
        const QString pictureFile = qEnvironmentVariable("RIFT_HOME_TEST_DEPTH_PICTURE");
        if (!pictureFile.isEmpty()) {
            const QImage real = QImage(pictureFile).convertToFormat(QImage::Format_RGBA8888);
            QVERIFY2(!real.isNull(), qPrintable(pictureFile));
            picture.width = real.width();
            picture.height = real.height();
            picture.rgba.resize(size_t(4) * real.width() * real.height());
            for (int y = 0; y < real.height(); ++y) {
                std::copy_n(real.constScanLine(y), real.width() * 4, &picture.rgba[size_t(y) * real.width() * 4]);
            }
        }
        DepthWorker worker(runtime, model, cacheDir, false); // 2D: no kind decided first
        QCOMPARE(worker.kind(), PictureKind::Flat);
        QElapsedTimer loading;
        loading.start();
        worker.submit(picture); // the model loads with the first picture
        while ((worker.model() == DepthWorker::Model::Waiting || worker.model() == DepthWorker::Model::Loading) && loading.elapsed() < 600000) {
            QThread::msleep(20);
        }
        QVERIFY2(worker.model() == DepthWorker::Model::Ready, qPrintable(worker.error()));
        qInfo().noquote() << "runs on" << worker.runnerName() << "loaded in" << loading.elapsed() << "ms";
        std::vector<float> times;
        std::optional<DepthWorker::Depth> depth;
        for (int i = 0; i < 12; ++i) {
            picture.id = uint64_t(i);
            worker.submit(picture);
            QElapsedTimer waited;
            waited.start();
            std::optional<DepthWorker::Depth> done;
            while (!(done = worker.take()) && worker.model() == DepthWorker::Model::Ready && waited.elapsed() < 60000) {
                QThread::usleep(200);
            }
            QVERIFY2(done, qPrintable(worker.error()));
            QCOMPARE(done->id, uint64_t(i));
            times.push_back(done->milliseconds);
            depth = std::move(done);
        }
        std::sort(times.begin() + 2, times.end()); // the first two warm it up
        qInfo().noquote() << "a picture's depth:" << times[2 + (times.size() - 2) / 2] << "ms (median), the first" << times[0] << "ms";
        const QSize size = depth->size;
        QCOMPARE(size, modelInputSize(picture.width, picture.height));
        QCOMPARE(depth->values.size(), size_t(size.width()) * size.height());
        QCOMPARE(depth->shift.size(), depth->values.size());
        QVERIFY(std::all_of(depth->values.begin(), depth->values.end(), [](float v) {
            return std::isfinite(v);
        }));
        const auto rows = [&](float from, float to) {
            double sum = 0.0;
            int count = 0;
            for (int y = int(from * size.height()); y < int(to * size.height()); ++y) {
                for (int x = size.width() / 4; x < size.width() * 3 / 4; ++x) {
                    sum += depth->values[size_t(y) * size.width() + x];
                    ++count;
                }
            }
            return sum / std::max(count, 1);
        };
        const double bottom = rows(0.9f, 1.0f);
        const double atHorizon = rows(0.36f, 0.42f);
        qInfo() << "depth at the bottom" << bottom << "at the horizon" << atHorizon;
        if (pictureFile.isEmpty()) {
            QVERIFY2(bottom > atHorizon * 1.5 && bottom > atHorizon + 0.1 * std::abs(bottom), "the floor at the bottom is nearer");
        }
        if (const QString dir = qEnvironmentVariable("RIFT_HOME_ART_DIR"); !dir.isEmpty()) {
            const auto [lo, hi] = std::minmax_element(depth->values.begin(), depth->values.end());
            QImage image(size, QImage::Format_Grayscale8);
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    const float v = (depth->values[size_t(y) * size.width() + x] - *lo) / std::max(*hi - *lo, 1e-6f);
                    image.scanLine(y)[x] = uchar(std::clamp(v * 255.0f, 0.0f, 255.0f));
                }
            }
            image.save(dir + QStringLiteral("/depth-%1-%2.png").arg(runtimeId(runtime), QFileInfo(model).absoluteDir().dirName()));
            QImage(picture.rgba.data(), picture.width, picture.height, QImage::Format_RGBA8888).save(dir + QStringLiteral("/depth-picture.png"));
        }
    }
};

QTEST_GUILESS_MAIN(TestVideo3d)
#include "tst_video3d.moc"

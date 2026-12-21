// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/Classic3d.hpp"
#include "video3d/DepthWorker.hpp"
#include "video3d/Recorder.hpp"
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
#include <cstring>

using namespace RiftHome::Video3d;

namespace
{

//! A model of the tests' own: @p ms on "the card" (asleep), then a depth growing down the picture (nearer below).
class SleepingRunner : public DepthRunner
{
public:
    explicit SleepingRunner(int ms)
        : m_ms(ms)
    {
    }
    bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *error) override
    {
        Q_UNUSED(planes);
        Q_UNUSED(error);
        QThread::msleep(m_ms);
        depth.resize(size_t(size.width()) * size.height());
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                depth[size_t(y) * size.width() + x] = float(y) / float(size.height()) + 0.001f * float(x);
            }
        }
        return true;
    }
    QString name() const override
    {
        return QStringLiteral("a sleeping model");
    }

private:
    int m_ms;
};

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
        QCOMPARE(runtimeFromId(QStringLiteral("openvino")), std::optional(Runtime::OpenVino));
        QVERIFY(!runtimeFromId(QStringLiteral("cpu")));
        QCOMPARE(runtimeId(Runtime::TensorRt), QStringLiteral("tensorrt"));
        QCOMPARE(runtimeId(Runtime::OnnxRuntime), QStringLiteral("onnxruntime"));
        QCOMPARE(runtimeId(Runtime::OpenVino), QStringLiteral("openvino"));
        // TensorRT without an NVIDIA card: never offered.
        if (!nvidiaGpu()) {
            QVERIFY(!tensorRtStatus().available);
            QVERIFY(tensorRtStatus().reason.contains(QLatin1String("NVIDIA")));
        }
        // Unavailable: always a reason; available: none.
        for (const Runtime r : {Runtime::TensorRt, Runtime::OnnxRuntime, Runtime::OpenVino}) {
            const RuntimeStatus s = runtimeStatus(r);
            QCOMPARE(s.available, s.reason.isEmpty());
        }
    }

    //! The card the depth model runs on (settings' "video3d.device"): the headset's unless a second card is chosen.
    void depthCardsByName()
    {
        QCOMPARE(depthCardFromId(QStringLiteral("second")), DepthCard::Second);
        QCOMPARE(depthCardFromId(QStringLiteral("headset")), DepthCard::Headset);
        QCOMPARE(depthCardFromId(QString()), DepthCard::Headset);
        QCOMPARE(depthCardFromId(QStringLiteral("igpu")), DepthCard::Headset);
        QCOMPARE(depthCardId(DepthCard::Second), QStringLiteral("second"));
        QCOMPARE(depthCardId(DepthCard::Headset), QStringLiteral("headset"));
    }

    //! The runtime on a card: the one chosen when it runs there, else the card's own (OpenVINO on Intel's, ONNX Runtime on
    //! AMD's and NVIDIA's).
    void eachCardItsRuntime()
    {
        constexpr uint32_t nvidia = 0x10de, amd = 0x1002, intel = 0x8086;
        const QStringList cuda{QStringLiteral("CUDA")};
        const QStringList rocm{QStringLiteral("ROCm"), QStringLiteral("MIGraphX")};
        const QStringList openvino{QStringLiteral("OpenVINO")};
        // This box: TensorRT chosen, the second card an Intel Arc: OpenVINO there.
        QCOMPARE(runtimeForCard(Runtime::TensorRt, intel, cuda), Runtime::OpenVino);
        QCOMPARE(runtimeForCard(Runtime::TensorRt, nvidia, cuda), Runtime::TensorRt);
        QCOMPARE(runtimeForCard(Runtime::TensorRt, amd, rocm), Runtime::OnnxRuntime);
        // ONNX Runtime where its build has the card's provider, else the card's own.
        QCOMPARE(runtimeForCard(Runtime::OnnxRuntime, nvidia, cuda), Runtime::OnnxRuntime);
        QCOMPARE(runtimeForCard(Runtime::OnnxRuntime, amd, rocm), Runtime::OnnxRuntime);
        QCOMPARE(runtimeForCard(Runtime::OnnxRuntime, intel, openvino), Runtime::OnnxRuntime);
        QCOMPARE(runtimeForCard(Runtime::OnnxRuntime, intel, cuda), Runtime::OpenVino);
        // OpenVINO only on Intel's.
        QCOMPARE(runtimeForCard(Runtime::OpenVino, intel, {}), Runtime::OpenVino);
        QCOMPARE(runtimeForCard(Runtime::OpenVino, nvidia, cuda), Runtime::OnnxRuntime);
        // Back on an NVIDIA card with OpenVINO left chosen (for an Intel second card): TensorRT when installed.
        QCOMPARE(runtimeForCard(Runtime::OpenVino, nvidia, cuda, true), Runtime::TensorRt);
        QCOMPARE(runtimeForCard(Runtime::OpenVino, intel, {}, true), Runtime::OpenVino);
        QVERIFY(runsOnCard(Runtime::TensorRt, nvidia, {}) && !runsOnCard(Runtime::TensorRt, intel, cuda));
        QVERIFY(runsOnCard(Runtime::OnnxRuntime, amd, rocm) && !runsOnCard(Runtime::OnnxRuntime, amd, cuda));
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

    //! Not set up: what is missing named for the user (the 3D button's notice, the setup's own line), each case its own
    //! words: no runtime installed; no runtime and no model selected; no model selected (none downloaded: download one;
    //! one downloaded: Use on it); the model chosen not downloaded; the runtime chosen not available. Set up: nothing.
    void setupNeedNamesWhatIsMissing()
    {
        QTemporaryDir home;
        qputenv("XDG_DATA_HOME", home.path().toLocal8Bit());
        const DepthModel &model = depthModels().front();
        const auto need = [](const QJsonObject &video3d) {
            return setupNeed(video3d);
        };
        std::optional<Runtime> available;
        std::optional<Runtime> missing;
        for (const Runtime r : {Runtime::TensorRt, Runtime::OnnxRuntime, Runtime::OpenVino}) {
            (runtimeStatus(r).available ? available : missing) = r;
        }
        const QJsonObject withModel{{QStringLiteral("model"), model.id}};
        if (!available) {
            QCOMPARE(need({}).title, QStringLiteral("No 3D runtime installed"));
            QVERIFY(need(withModel).headset.contains(QStringLiteral("Settings, Display & Room, 3D setup")));
            qunsetenv("XDG_DATA_HOME");
            return;
        }
        QCOMPARE(need({}).title, QStringLiteral("No runtime or depth model selected"));
        QVERIFY(need({}).headset.contains(QStringLiteral("choose a runtime, then download a depth model and press Use")));
        const QString id = runtimeId(*available);
        QCOMPARE(need({{QStringLiteral("runtime"), id}}).title, QStringLiteral("No depth model selected"));
        QCOMPARE(need({{QStringLiteral("runtime"), id}}).headset, QStringLiteral("Open Settings, Display & Room, 3D setup and download a depth model and press Use."));
        QCOMPARE(need({{QStringLiteral("runtime"), id}, {QStringLiteral("model"), model.id}}).title, model.name + QStringLiteral(" is not downloaded"));
        if (missing) {
            const SetupNeed off = need({{QStringLiteral("runtime"), runtimeId(*missing)}, {QStringLiteral("model"), model.id}});
            QVERIFY2(off.title.endsWith(QStringLiteral(" is not available")), qPrintable(off.title));
            QVERIFY(off.setup.contains(QStringLiteral("Choose another runtime")));
        }
        // Downloaded: no model chosen says Use on it; chosen, nothing is missing.
        QVERIFY(QDir().mkpath(modelDir(model)));
        QFile file(modelPath(model));
        QVERIFY(file.open(QIODevice::WriteOnly) && file.resize(model.files.front().bytes));
        file.close();
        for (size_t i = 1; i < model.files.size(); ++i) {
            QFile more(modelDir(model) + QLatin1Char('/') + model.files[i].name);
            QVERIFY(more.open(QIODevice::WriteOnly) && more.resize(model.files[i].bytes));
        }
        QCOMPARE(need({{QStringLiteral("runtime"), id}}).setup, QStringLiteral("Press Use on a downloaded depth model."));
        QCOMPARE(need(withModel).title, QStringLiteral("No runtime selected"));
        const SetupNeed none = need({{QStringLiteral("runtime"), id}, {QStringLiteral("model"), model.id}});
        QVERIFY(none.title.isEmpty() && none.headset.isEmpty() && none.setup.isEmpty());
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
        // Smaller when the model cannot keep up (DepthWorker::frameLate): the shape kept, multiples of 14.
        QCOMPARE(modelInputSize(518, 294, 392), QSize(392, 224));
        QCOMPARE(modelInputSize(518, 294, 280), QSize(280, 154));
        QCOMPARE(modelInputSize(294, 518, 336), QSize(196, 336)); // upright
        QCOMPARE(modelInputSize(518, 294, 100), QSize(140, 140)); // never below 140
        QCOMPARE(modelInputSize(518, 294, 900), QSize(518, 294)); // never above 518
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
    //! The model on the next picture while the last one's shift is worked out (two threads): every picture's depth
    //! comes, in the pictures' order, each with its own id and its shift, and with the CPU time it took.
    void depthsComeInOrderWithTheirIds()
    {
        DepthWorker worker(
            [](QString *) {
                return std::make_unique<SleepingRunner>(4);
            },
            false);
        const auto picture = texture(160, 90, 5);
        worker.submit({picture, 160, 90, 1}); // the model loads with the first picture
        QElapsedTimer waited;
        waited.start();
        while (worker.model() != DepthWorker::Model::Ready && waited.elapsed() < 5000) {
            QThread::msleep(2);
        }
        QCOMPARE(worker.model(), DepthWorker::Model::Ready);
        QCOMPARE(worker.runnerName(), QStringLiteral("a sleeping model"));
        std::vector<uint64_t> ids;
        const auto takeAll = [&] {
            while (std::optional<DepthWorker::Depth> depth = worker.take()) {
                ids.push_back(depth->id);
                QCOMPARE(depth->size, modelInputSize(160, 90));
                QCOMPARE(depth->values.size(), size_t(depth->size.width()) * depth->size.height());
                QCOMPARE(depth->shift.size(), depth->values.size());
                QVERIFY(depth->modelMilliseconds >= 3.5f && depth->milliseconds >= depth->modelMilliseconds);
                QVERIFY(depth->cpuMilliseconds >= 0.0f);
            }
        };
        // Two at a time (the model takes the second while the first's shift is worked out; none dropped: three wait at
        // most), each pair's depths waited for (an unoptimised build's shift takes many milliseconds).
        for (uint64_t id = 10; id < 50; id += 2) {
            worker.submit({picture, 160, 90, id});
            worker.submit({picture, 160, 90, id + 1});
            waited.restart();
            while ((ids.empty() || ids.back() < id + 1) && waited.elapsed() < 5000) {
                takeAll();
                QThread::msleep(1);
            }
        }
        QCOMPARE(ids.size(), size_t(40));
        QVERIFY2(std::is_sorted(ids.begin(), ids.end()) && std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "in order, each once");
        QCOMPARE(ids.front(), uint64_t(10));
        QCOMPARE(ids.back(), uint64_t(49));
    }

    //! The recording names every picture at every stage, in order, and says why any went no further: each picture the
    //! model ran on has worker-in, model-start, model-end, its film box and shift-end with its own id and stream; a picture pushed out of
    //! the waiting queue and the pictures on their way at a restart are recorded as dropped, with the queue.
    void recordingFollowsEveryPicture()
    {
        QTemporaryDir dir;
        auto recorder = std::make_shared<Recorder>(dir.path() + QStringLiteral("/run"), 1 << 24);
        DepthWorker worker(
            [](QString *) {
                return std::make_unique<SleepingRunner>(30);
            },
            false);
        worker.setRecorder(recorder);
        const StreamId stream{5, 2};
        const auto picture = texture(160, 90, 7);
        worker.submit({picture, 160, 90, 1, stream}); // loads the model
        QElapsedTimer waited;
        waited.start();
        while (worker.model() != DepthWorker::Model::Ready && waited.elapsed() < 5000) {
            QThread::msleep(2);
        }
        QCOMPARE(worker.model(), DepthWorker::Model::Ready);
        // Six at once: the model takes the first, three wait, the oldest waiting ones are pushed out.
        for (uint64_t id = 10; id < 16; ++id) {
            worker.submit({picture, 160, 90, id, stream});
        }
        waited.restart();
        std::vector<uint64_t> done;
        while (waited.elapsed() < 3000 && (done.empty() || done.back() != 15)) {
            while (std::optional<DepthWorker::Depth> depth = worker.take()) {
                QCOMPARE(depth->stream, stream);
                done.push_back(depth->id);
            }
            QThread::msleep(2);
        }
        worker.submit({picture, 160, 90, 20, stream});
        worker.submit({picture, 160, 90, 21, stream});
        worker.restart(); // 21 (and 20 if not started) on their way: dropped as restarted
        QThread::msleep(100);
        recorder->flush();
        QFile file(recorder->directory() + QStringLiteral("/events.csv"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        std::map<uint64_t, QStringList> stages;
        std::map<uint64_t, QString> dropped;
        const QList<QByteArray> lines = file.readAll().split('\n');
        for (const QByteArray &line : lines.mid(1)) {
            const QList<QByteArray> f = line.split(',');
            if (f.size() < 6) {
                continue;
            }
            QCOMPARE(f[2].toInt(), stream.window);
            QCOMPARE(f[3].toUInt(), stream.generation);
            const uint64_t id = f[4].toULongLong();
            stages[id] << QString::fromLatin1(f[1]);
            if (f[1] == "drop") {
                dropped[id] = QString::fromLatin1(f[5]);
            }
        }
        for (uint64_t id : done) {
            const QStringList expected{QStringLiteral("worker-in"), QStringLiteral("model-start"), QStringLiteral("model-end"), QStringLiteral("film"),
                                       QStringLiteral("shift-end")};
            QVERIFY2(stages[id] == expected, qPrintable(QStringLiteral("picture %1: %2").arg(id).arg(stages[id].join(QLatin1Char(' ')))));
        }
        // Every picture given is accounted for: a depth, or a drop with its queue.
        for (uint64_t id = 10; id < 16; ++id) {
            const bool hasDepth = std::find(done.begin(), done.end(), id) != done.end();
            QVERIFY2(hasDepth != dropped.count(id), qPrintable(QStringLiteral("picture %1: depth %2, dropped %3").arg(id).arg(hasDepth).arg(dropped[id])));
            if (!hasDepth) {
                QCOMPARE(dropped[id], QStringLiteral("queue=%1").arg(int(DepthWorker::DropWaiting)));
            }
        }
        QVERIFY2(dropped.count(21) && dropped[21] == QStringLiteral("queue=%1").arg(int(DepthWorker::DropRestarted)), qPrintable(dropped[21]));
        QCOMPARE(recorder->counts().droppedEvents, uint64_t(0));
    }

    //! The recording's data replays the shift exactly: from the recorded parallax state, each recorded depth and its
    //! settings give the recorded shift, bit for bit (the CPU stages' replay checked against the live run itself).
    void recordedDataReplaysTheShift()
    {
        QTemporaryDir dir;
        auto recorder = std::make_shared<Recorder>(dir.path() + QStringLiteral("/run"), 1 << 26);
        recorder->setDataWindow(0.0, 1e6);
        DepthWorker worker(
            [](QString *) {
                return std::make_unique<SleepingRunner>(2);
            },
            false);
        worker.setRecorder(recorder);
        worker.setStrength(0.03f);
        worker.setRounder(true);
        const StreamId stream{3, 1};
        worker.submit({texture(160, 90, 1), 160, 90, 1, stream});
        QElapsedTimer waited;
        waited.start();
        while (worker.model() != DepthWorker::Model::Ready && waited.elapsed() < 5000) {
            QThread::msleep(2);
        }
        std::vector<uint64_t> ids;
        for (uint64_t id = 2; id < 10; ++id) {
            worker.submit({texture(160, 90, uint32_t(id)), 160, 90, id, stream});
            waited.restart();
            while ((ids.empty() || ids.back() != id) && waited.elapsed() < 5000) {
                while (std::optional<DepthWorker::Depth> depth = worker.take()) {
                    ids.push_back(depth->id);
                }
                QThread::msleep(1);
            }
        }
        QCOMPARE(ids.size(), size_t(8));
        recorder->flush();
        const QString folder = recorder->directory() + QStringLiteral("/stream-3-1/");
        const auto read = [&](uint64_t id, const char *name) {
            QFile file(folder + QStringLiteral("%1-%2.bin").arg(id).arg(QLatin1String(name)));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        ClassicParallax replay; // (the worker's shift: Rift Home 0.1.2's)
        QVERIFY2(replay.restoreState(read(ids.front(), "classic-state")), "the state where the data starts");
        replay.strength = 0.03f;
        replay.rounder = true;
        for (uint64_t id : ids) {
            Recorder::GridHeader header;
            QByteArray values;
            QVERIFY(Recorder::readGrid(read(id, "probe"), header, values));
            QCOMPARE(header.type, Recorder::GridType::U8);
            QCOMPARE(header.channels, 4);
            QVERIFY(Recorder::readGrid(read(id, "depth"), header, values));
            QCOMPARE(header.type, Recorder::GridType::F32);
            const QSize size(header.width, header.height);
            std::vector<float> depth(size_t(size.width()) * size.height());
            std::memcpy(depth.data(), values.constData(), depth.size() * sizeof(float));
            QVERIFY(Recorder::readGrid(read(id, "shift"), header, values));
            std::vector<float> shift;
            replay.rightShift(depth, size, shift);
            QVERIFY2(values.size() == int(shift.size() * sizeof(float)) && std::memcmp(values.constData(), shift.data(), size_t(values.size())) == 0,
                     qPrintable(QStringLiteral("picture %1: the replayed shift differs from the recorded one").arg(id)));
        }
    }

    //! Another video (restart): no depth of a picture from before comes after it, whichever thread had it.
    void restartDropsWhatCameBefore()
    {
        DepthWorker worker(
            [](QString *) {
                return std::make_unique<SleepingRunner>(20);
            },
            false);
        const auto picture = texture(160, 90, 6);
        worker.submit({picture, 160, 90, 1});
        QElapsedTimer waited;
        waited.start();
        while (worker.model() != DepthWorker::Model::Ready && waited.elapsed() < 5000) {
            QThread::msleep(2);
        }
        QCOMPARE(worker.model(), DepthWorker::Model::Ready);
        for (uint64_t id = 2; id < 5; ++id) {
            worker.submit({picture, 160, 90, id});
        }
        QThread::msleep(10); // the model on picture 2
        worker.restart();
        for (uint64_t id = 100; id < 103; ++id) {
            worker.submit({picture, 160, 90, id});
            QThread::msleep(30);
        }
        waited.restart();
        std::vector<uint64_t> ids;
        while (waited.elapsed() < 300) {
            while (std::optional<DepthWorker::Depth> depth = worker.take()) {
                ids.push_back(depth->id);
            }
            QThread::msleep(5);
        }
        QVERIFY2(!ids.empty(), "the pictures after it get their depth");
        QVERIFY2(std::all_of(ids.begin(), ids.end(),
                             [](uint64_t id) {
                                 return id >= 100;
                             }),
                 "none from before");
    }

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
        // The square at the window (never in front of it: an app's captions and buttons drawn over it stay in front), the
        // wall behind, still the depth's whole range apart in the middle.
        QVERIFY2(at(180, 150) > -0.02f * parallax.strength && at(400, 150) > 0.0f, "near at the window, far behind");
        QVERIFY2(at(400, 150) - at(180, 150) > 0.9f * parallax.strength, qPrintable(QString::number(at(400, 150) - at(180, 150))));
        // (Where a near thing's shift folds over what is behind it, the warp keeps the nearer: video3d_warp.comp.)
        qInfo() << "the rounder look's shift at 518 x 294:" << ms << "ms (an optimised build: about 1, the classic 0.2)";
    }

    //! A replay from a recording: the parallax's state saved part way through a video, restored into another, gives the
    //! same shifts for the same depths after it, bit for bit; keeping its stages changes nothing; FilmArea the same.
    void stateGoesOnElsewhereExactly()
    {
        const QSize size(96, 54);
        const auto depthAt = [&](int t) {
            std::vector<float> depth(size_t(size.width()) * size.height());
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    // A slope, a near square moving across it and a little flicker of its own each picture.
                    const bool square = x >= 20 + 2 * t && x < 40 + 2 * t && y >= 15 && y < 35;
                    depth[size_t(y) * size.width() + x] = (square ? 8.0f : 1.0f + 0.03f * float(y)) + 0.05f * std::sin(0.7f * float(x * 31 + y * 17 + t * 13));
                }
            }
            return depth;
        };
        for (const bool rounder : {false, true}) {
            Parallax live;
            live.strength = 0.03f;
            live.rounder = rounder;
            live.region = QRect(0, 4, size.width(), size.height() - 8);
            std::vector<float> shift;
            for (int t = 0; t < 6; ++t) {
                live.rightShift(depthAt(t), size, shift);
            }
            const QByteArray state = live.saveState();
            Parallax replay;
            replay.strength = live.strength;
            replay.rounder = live.rounder;
            replay.region = live.region;
            QVERIFY(replay.restoreState(state));
            Parallax::Stages stages;
            replay.stages = &stages;
            for (int t = 6; t < 12; ++t) {
                std::vector<float> a, b;
                live.rightShift(depthAt(t), size, a);
                replay.rightShift(depthAt(t), size, b);
                QVERIFY2(a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0,
                         qPrintable(QStringLiteral("picture %1, rounder %2: the replay's shift differs").arg(t).arg(rounder)));
                QCOMPARE(stages.followed.size(), a.size());
                QCOMPARE(stages.shaped.size(), a.size());
                QCOMPARE(stages.box, live.region);
            }
        }
        QVERIFY(!Parallax().restoreState(QByteArray("not a state")));
        // FilmArea: half-way through, saved and restored, the same box after.
        const int w = 64, h = 36;
        std::vector<uint8_t> picture(size_t(w) * h * 4, 0);
        for (int y = 6; y < h - 6; ++y) {
            for (int x = 0; x < w; ++x) {
                uint8_t *p = &picture[(size_t(y) * w + x) * 4];
                p[0] = p[1] = p[2] = uint8_t(60 + (x * 7 + y * 3) % 150);
                p[3] = 255;
            }
        }
        FilmArea film;
        for (int t = 0; t < 30; ++t) {
            film.add(picture.data(), w, h);
        }
        FilmArea copy;
        QVERIFY(copy.restoreState(film.saveState()));
        for (int t = 0; t < 30; ++t) {
            film.add(picture.data(), w, h);
            copy.add(picture.data(), w, h);
            QCOMPARE(copy.region(), film.region());
        }
        QCOMPARE(film.region(), QRect(0, 6, w, h - 12));
    }

    //! From one picture to the next, a small change in nearness (the model's flicker) is halved; a large one (something
    //! moving) and one too small to see are taken whole.
    void flickerHalvedMovementWhole()
    {
        const QSize size(200, 40);
        const auto picture = [&](float a, float b, float c) {
            std::vector<float> depth(size_t(size.width()) * size.height());
            for (int y = 0; y < size.height(); ++y) {
                for (int x = 0; x < size.width(); ++x) {
                    // The farthest (0) and the nearest (10) a third each: the range stays 0..10.
                    depth[size_t(y) * size.width() + x] = x < 60 ? 0.0f : x >= 140 ? 10.0f : x < 80 ? a : x < 100 ? b : x < 120 ? c : 5.0f;
                }
            }
            return depth;
        };
        Parallax parallax;
        std::vector<float> shift;
        parallax.rightShift(picture(5.0f, 5.0f, 5.0f), size, shift);
        parallax.rightShift(picture(5.4f, 7.0f, 5.005f), size, shift);
        const auto nearness = [&](int x) {
            return parallax.convergence - shift[size_t(20) * size.width() + x] / parallax.strength;
        };
        QVERIFY2(std::abs(nearness(70) - 0.52f) < 1e-4f, qPrintable(QStringLiteral("0.5 to 0.54: halved, %1").arg(nearness(70))));
        QVERIFY2(std::abs(nearness(90) - 0.7f) < 1e-4f, qPrintable(QStringLiteral("0.5 to 0.7: whole, %1").arg(nearness(90))));
        QVERIFY2(std::abs(nearness(110) - 0.5005f) < 2e-5f, qPrintable(QStringLiteral("0.5 to 0.5005: whole, %1").arg(nearness(110))));
        QVERIFY2(std::abs(nearness(130) - 0.5f) < 1e-5f, "unchanged");
    }

    //! Each thing keeps its own depth's shift, right beside a near one (nothing bent around it: the warp keeps the
    //! nearer where two land together and fills what is uncovered from what is behind). The depth's edge as it is: the
    //! warp puts it on the picture's own edge (its guide), so nothing behind a near thing moves with it.
    void eachThingKeepsItsOwnShift()
    {
        const QSize size(200, 40);
        std::vector<float> depth(size_t(size.width()) * size.height(), 0.0f);
        for (int y = 10; y < 30; ++y) {
            for (int x = 80; x < 120; ++x) {
                depth[size_t(y) * size.width() + x] = 10.0f;
            }
        }
        const auto near = [](float a, float b) {
            return std::abs(a - b) < 1e-4f;
        };
        {
            Parallax parallax;
            std::vector<float> shift;
            parallax.rightShift(depth, size, shift);
            QCOMPARE(shift.size(), depth.size());
            const auto at = [&](int x, int y) {
                return shift[size_t(y) * size.width() + x];
            };
            const float wall = parallax.strength * parallax.convergence; // nearness 0
            const float square = parallax.strength * (parallax.convergence - 1.0f); // nearness 1
            for (int x = 80; x < 120; ++x) {
                QVERIFY2(near(at(x, 20), square), qPrintable(QStringLiteral("the square at %1: %2").arg(x).arg(at(x, 20))));
            }
            QVERIFY2(near(at(79, 20), wall) && near(at(120, 20), wall), "right beside it: the wall's own (no ring moved with it)");
            QVERIFY2(near(at(100, 9), wall) && near(at(100, 30), wall), "right above and below it: the wall's own (nothing dragged)");
            QVERIFY2(near(at(100, 10), square) && near(at(100, 29), square), "its own edge rows: the square's");
        }
        {
            // widenNear (converters' edge fix): the square a depth pixel wider all round.
            Parallax parallax;
            parallax.widenNear = true;
            std::vector<float> shift;
            parallax.rightShift(depth, size, shift);
            const auto at = [&](int x, int y) {
                return shift[size_t(y) * size.width() + x];
            };
            const float wall = parallax.strength * parallax.convergence;
            const float square = parallax.strength * (parallax.convergence - 1.0f);
            for (int x = 79; x <= 120; ++x) {
                QVERIFY2(near(at(x, 20), square), qPrintable(QStringLiteral("the wider square at %1: %2").arg(x).arg(at(x, 20))));
            }
            QVERIFY2(near(at(78, 20), wall) && near(at(121, 20), wall), "beside the wider square: the wall's own");
            QVERIFY2(near(at(100, 9), square) && near(at(100, 30), square), "a pixel above and below: the square's (wider)");
            QVERIFY2(near(at(100, 8), wall) && near(at(100, 31), wall), "beyond that: the wall's own");
        }
    }

    //! With edgesAtWindow, a film whose nearest things touch its edge (a floor at the bottom): the window at their
    //! nearness, its edges at the window or behind it, never in front of the frame.
    void aFilmsEdgesStayAtTheWindowOrBehind()
    {
        const QSize size(200, 100);
        std::vector<float> depth(size_t(size.width()) * size.height(), 0.0f);
        for (int y = 70; y < 100; ++y) {
            for (int x = 0; x < 200; ++x) {
                depth[size_t(y) * size.width() + x] = 10.0f; // the floor, near
            }
        }
        for (const bool rounder : {false, true}) {
            Parallax parallax;
            parallax.edgesAtWindow = true; // (an option, off by default)
            parallax.rounder = rounder;
            std::vector<float> shift;
            parallax.rightShift(depth, size, shift);
            const auto at = [&](int x, int y) {
                return shift[size_t(y) * size.width() + x];
            };
            for (int x = 0; x < size.width(); ++x) {
                for (int y : {0, size.height() - 1}) {
                    QVERIFY2(at(x, y) > -1e-5f, qPrintable(QStringLiteral("%1 %2,%3: %4").arg(rounder).arg(x).arg(y).arg(at(x, y))));
                }
            }
            for (int y = 0; y < size.height(); ++y) {
                QVERIFY2(at(0, y) > -1e-5f && at(size.width() - 1, y) > -1e-5f, qPrintable(QStringLiteral("%1 row %2").arg(rounder).arg(y)));
            }
            // The floor at the window, the wall behind it by the depth's whole range.
            QVERIFY2(std::abs(at(100, 90)) < 1e-4f, qPrintable(QString::number(at(100, 90))));
            QVERIFY2(std::abs(at(100, 20) - parallax.strength) < 1e-4f, qPrintable(QString::number(at(100, 20))));
        }
    }

    //! Outside its video's box (a player's controls, black bars): no shift; inside, its own range.
    void noShiftOutsideTheVideo()
    {
        const QSize size(200, 100);
        std::vector<float> depth(size_t(size.width()) * size.height(), 5.0f); // the controls and bars: flat
        for (int y = 20; y < 80; ++y) {
            for (int x = 40; x < 160; ++x) {
                depth[size_t(y) * size.width() + x] = x >= 90 && x < 110 && y >= 40 && y < 60 ? 9.0f : 1.0f; // a near thing in a far room
            }
        }
        Parallax parallax;
        parallax.region = QRect(40, 20, 120, 60);
        std::vector<float> shift;
        parallax.rightShift(depth, size, shift);
        const auto at = [&](int x, int y) {
            return shift[size_t(y) * size.width() + x];
        };
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                if (!parallax.region.contains(x, y)) {
                    QVERIFY2(at(x, y) == 0.0f, qPrintable(QStringLiteral("%1,%2: %3").arg(x).arg(y).arg(at(x, y))));
                }
            }
        }
        // Its own range: the near thing at the window, the room behind it by the whole strength.
        QVERIFY2(std::abs(at(100, 50)) < 1e-4f && at(60, 30) > 0.0f, qPrintable(QStringLiteral("%1 %2").arg(at(100, 50)).arg(at(60, 30))));
        QVERIFY2(std::abs(at(60, 30) - at(100, 50) - parallax.strength) < 1e-4f, qPrintable(QString::number(at(60, 30) - at(100, 50))));
    }

    //! The film between black bars (letterboxing, with a player's subtitles in the lower bar now and then): the bars are
    //! the film's outside; content never is, not even a part that stays dark (a night sky), nor one side's bar alone.
    void theFilmIsBetweenBlackBars()
    {
        const int w = 200, h = 120;
        const auto picture = [&](int n, bool subtitle, bool darkSky) {
            std::vector<uint8_t> rgba(size_t(w) * h * 4, 0);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
                    uint8_t v = 0;
                    if (y >= 20 && y < 100) {
                        v = darkSky && y < 50 ? 4 : uint8_t(60 + (x * 7 + y * 3 + n) % 150); // the film (a dark sky above)
                    } else if (subtitle && y >= 104 && y < 112 && x >= 60 && x < 140 && (x / 3) % 2 == 0) {
                        v = 235; // a subtitle's letters in the lower bar
                    }
                    p[0] = p[1] = p[2] = v;
                    p[3] = 255;
                }
            }
            return rgba;
        };
        FilmArea area;
        QCOMPARE(area.region(), QRect());
        for (int n = 0; n < 20; ++n) {
            const auto rgba = picture(n, false, false);
            area.add(rgba.data(), w, h);
        }
        QCOMPARE(area.region(), QRect(0, 0, w, h)); // not known yet
        for (int n = 20; n < 200; ++n) {
            const auto rgba = picture(n, n % 10 < 7, false); // a subtitle 70 % of the time
            area.add(rgba.data(), w, h);
        }
        QCOMPARE(area.region(), QRect(0, 20, w, 80));
        // A dark sky above the film, long: the film still, bars only where both sides are black.
        for (int n = 0; n < 400; ++n) {
            const auto rgba = picture(n, false, true);
            area.add(rgba.data(), w, h);
        }
        QCOMPARE(area.region(), QRect(0, 20, w, 80));
        // No bars (a film filling the picture) with a dark top: the whole picture.
        FilmArea full;
        for (int n = 0; n < 300; ++n) {
            std::vector<uint8_t> rgba(size_t(w) * h * 4, 255);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
                    p[0] = p[1] = p[2] = y < 30 ? 2 : uint8_t(80 + (x + n) % 100);
                }
            }
            full.add(rgba.data(), w, h);
        }
        QCOMPARE(full.region(), QRect(0, 0, w, h));
        // Another size: the whole picture until it is known again.
        std::vector<uint8_t> other(size_t(100) * 60 * 4, 60);
        area.add(other.data(), 100, 60);
        QCOMPARE(area.region(), QRect(0, 0, 100, 60));
    }

    //! Something moving: its depth goes with it from one picture to the next (no trail behind it).
    void depthFollowsWhatMoves()
    {
        const QSize size(200, 20);
        const auto picture = [&](int from, float wall) {
            std::vector<float> depth(size_t(size.width()) * size.height(), wall);
            for (int y = 5; y < 15; ++y) { // (off the picture's edges: one touching them would set the window's depth)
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
    // alignDepth (the model's own scale and offset taken out, the range once per shot with headroom), as physical facts.
    static std::vector<float> stillDepth(int w, int h, uint32_t seed)
    {
        std::vector<float> d(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const uint32_t n = (uint32_t(x) * 73856093u) ^ (uint32_t(y) * 19349663u) ^ (seed * 83492791u);
                d[size_t(y) * w + x] = 1.0f + 2.0f * float(x) / float(w) + 0.05f * float(n % 1000) / 1000.0f; // a ramp, a little texture
            }
        }
        return d;
    }
    static double regionMean(const std::vector<float> &v, int w, const QRect &r)
    {
        double sum = 0.0;
        for (int y = r.top(); y <= r.bottom(); ++y) {
            for (int x = r.left(); x <= r.right(); ++x) {
                sum += v[size_t(y) * w + x];
            }
        }
        return sum / double(r.width() * r.height());
    }
    static float largestOf(const std::vector<float> &v)
    {
        float m = 0.0f;
        for (float x : v) {
            m = std::max(m, std::abs(x));
        }
        return m;
    }

    //! A still scene whose model output gains an offset, a scale, or both, picture after picture: the shift stays.
    void alignedDepthStaysStillUnderUniformChanges()
    {
        const int w = 96, h = 54;
        const std::vector<float> d = stillDepth(w, h, 1);
        Parallax p;
        p.alignDepth = true;
        std::vector<float> first, shift;
        p.rightShift(d, QSize(w, h), first);
        const std::pair<float, float> changes[] = {{1.0f, 0.15f}, {1.2f, 0.0f}, {0.9f, -0.1f}, {1.0f, 0.0f}, {1.3f, 0.2f}, {0.8f, 0.05f}};
        const float largest = largestOf(first);
        for (const auto &[scale, offset] : changes) {
            std::vector<float> changed(d.size());
            for (size_t i = 0; i < d.size(); ++i) {
                changed[i] = scale * d[i] + offset;
            }
            p.rightShift(changed, QSize(w, h), shift);
            for (size_t i = 0; i < shift.size(); ++i) {
                QVERIFY2(std::abs(shift[i] - first[i]) <= 1e-3f * largest,
                         qPrintable(QStringLiteral("scale %1 offset %2: %3 against %4").arg(scale).arg(offset).arg(shift[i]).arg(first[i])));
            }
        }
    }

    //! A thing coming nearer before a still background: its depth against the background's grows.
    void somethingComingNearerComesNearer()
    {
        const int w = 96, h = 54;
        const QRect square(36, 18, 20, 18), background(2, 2, 20, 12);
        Parallax p;
        p.alignDepth = true;
        std::vector<double> separation;
        for (int t = 0; t < 12; ++t) {
            std::vector<float> d = stillDepth(w, h, 2);
            for (int y = square.top(); y <= square.bottom(); ++y) {
                for (int x = square.left(); x <= square.right(); ++x) {
                    d[size_t(y) * w + x] = 3.2f + 0.15f * float(t); // nearer each picture (larger: nearer)
                }
            }
            std::vector<float> shift;
            p.rightShift(d, QSize(w, h), shift);
            separation.push_back(std::abs(regionMean(shift, w, square) - regionMean(shift, w, background)));
        }
        QVERIFY2(separation.back() > separation.front() * 1.1, qPrintable(QStringLiteral("%1 then %2").arg(separation.front()).arg(separation.back())));
        for (size_t t = 1; t < separation.size(); ++t) {
            QVERIFY(separation[t] >= separation[t - 1] - 1e-6);
        }
    }

    //! A near thing moving across a still background: the background's shift does not move.
    void aMovingThingLeavesTheStillPartStill()
    {
        const int w = 96, h = 54;
        const QRect untouched(2, 40, 90, 12); // never crossed
        Parallax p;
        p.alignDepth = true;
        std::vector<float> shift;
        double before = 0.0;
        for (int t = 0; t < 10; ++t) {
            std::vector<float> d = stillDepth(w, h, 3);
            for (int y = 10; y < 30; ++y) {
                for (int x = 10 + 6 * t; x < 26 + 6 * t && x < w; ++x) {
                    d[size_t(y) * w + x] = 3.5f;
                }
            }
            p.rightShift(d, QSize(w, h), shift);
            const double now = regionMean(shift, w, untouched);
            if (t > 0) {
                QVERIFY2(std::abs(now - before) < 1e-4, qPrintable(QStringLiteral("picture %1: %2 then %3").arg(t).arg(before).arg(now)));
            }
            before = now;
        }
    }

    //! A cut starts a new shot: the shift is a fresh one's.
    void aCutStartsAShot()
    {
        const int w = 96, h = 54;
        Parallax p, fresh;
        p.alignDepth = true;
        fresh.alignDepth = true;
        Parallax::Stages stages;
        p.stages = &stages;
        std::vector<float> shift, freshShift;
        p.rightShift(stillDepth(w, h, 4), QSize(w, h), shift);
        p.rightShift(stillDepth(w, h, 4), QSize(w, h), shift);
        QVERIFY(!stages.shotStarted);
        std::vector<float> other(size_t(w) * h);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                other[size_t(y) * w + x] = 3.0f - 2.0f * float(x) / float(w) + float((x * 31 + y * 17) % 13) * 0.3f; // another scene
            }
        }
        p.rightShift(other, QSize(w, h), shift);
        QVERIFY(stages.shotStarted);
        fresh.rightShift(other, QSize(w, h), freshShift);
        for (size_t i = 0; i < shift.size(); ++i) {
            QVERIFY(std::isfinite(shift[i]));
            QCOMPARE(shift[i], freshShift[i]);
        }
    }

    //! Thirty pictures of the model's own drift, then the first depth again: the shift comes back (no drift kept).
    void aLongReturnComesBack()
    {
        const int w = 96, h = 54;
        const std::vector<float> d = stillDepth(w, h, 5);
        Parallax p;
        p.alignDepth = true;
        std::vector<float> first, shift;
        p.rightShift(d, QSize(w, h), first);
        for (int t = 0; t < 30; ++t) {
            const float scale = 1.0f + 0.1f * std::sin(float(t)), offset = 0.2f * std::cos(0.7f * float(t));
            std::vector<float> changed(d.size());
            for (size_t i = 0; i < d.size(); ++i) {
                changed[i] = scale * d[i] + offset;
            }
            p.rightShift(changed, QSize(w, h), shift);
        }
        p.rightShift(d, QSize(w, h), shift);
        const float largest = largestOf(first);
        for (size_t i = 0; i < shift.size(); ++i) {
            QVERIFY(std::abs(shift[i] - first[i]) <= 2e-3f * largest);
        }
    }
    //! relaxThin: a near line one or two depth pixels wide takes the depth around it; a near square many pixels wide
    //! keeps its depth and its edges exactly where they were.
    void thinNearDetailRidesWithItsSurroundings()
    {
        const int w = 96, h = 54;
        std::vector<float> d(size_t(w) * h, 1.0f);
        for (int y = 0; y < h; ++y) {
            d[size_t(y) * w + 20] = 3.0f; // a thin line, one depth pixel wide
            d[size_t(y) * w + 40] = 3.0f; // and one two wide
            d[size_t(y) * w + 41] = 3.0f;
        }
        for (int y = 10; y < 40; ++y) {
            for (int x = 60; x < 80; ++x) {
                d[size_t(y) * w + x] = 3.0f; // a square, 20 wide
            }
        }
        Parallax plain, relaxed;
        plain.rounder = relaxed.rounder = false;
        relaxed.relaxThin = 1;
        std::vector<float> a, b;
        plain.rightShift(d, QSize(w, h), a);
        relaxed.rightShift(d, QSize(w, h), b);
        const int y = 25;
        QVERIFY(std::abs(a[size_t(y) * w + 20] - a[size_t(y) * w + 10]) > 1e-4f); // the line stands out without it
        QCOMPARE(b[size_t(y) * w + 20], b[size_t(y) * w + 10]); // and rides with the ground with it
        QCOMPARE(b[size_t(y) * w + 40], b[size_t(y) * w + 10]);
        QCOMPARE(b[size_t(y) * w + 41], b[size_t(y) * w + 10]);
        for (int x = 55; x < 85; ++x) {
            QCOMPARE(b[size_t(y) * w + x], a[size_t(y) * w + x]); // the square: its depth and edges unchanged
        }
    }
};

QTEST_GUILESS_MAIN(TestVideo3d)
#include "tst_video3d.moc"

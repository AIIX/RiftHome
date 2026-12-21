// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "Replay.hpp"
#include "WarpRunner.hpp"
#include "video3d/DepthWorker.hpp"
#include "video3d/Recorder.hpp"

#include <QElapsedTimer>
#include <QFloat16>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <cmath>
#include <cstring>

using namespace RiftHome::Video3d;
using namespace RiftHome::Video3dReplay;

namespace
{

//! A model of the tests' own: a depth growing down the picture and across it, a little different each picture.
class GradientRunner : public DepthRunner
{
public:
    bool run(const std::vector<float> &planes, QSize size, std::vector<float> &depth, QString *) override
    {
        depth.resize(size_t(size.width()) * size.height());
        const float seed = planes.empty() ? 0.0f : planes[planes.size() / 2];
        for (int y = 0; y < size.height(); ++y) {
            for (int x = 0; x < size.width(); ++x) {
                depth[size_t(y) * size.width() + x] = float(y) / float(size.height()) + 0.002f * float(x) + 0.01f * std::sin(seed + 0.3f * float(x + y));
            }
        }
        return true;
    }
    QString name() const override
    {
        return QStringLiteral("a gradient");
    }
};

std::vector<uint8_t> picture(int w, int h, int seed)
{
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t *p = &rgba[(size_t(y) * w + x) * 4];
            p[0] = uint8_t((x * 3 + seed * 7) & 255);
            p[1] = uint8_t((y * 5 + seed) & 255);
            p[2] = uint8_t((x + y + seed * 3) & 255);
            p[3] = 255;
        }
    }
    return rgba;
}

} // namespace

namespace
{
enum class Fault { None, MissingCopy, MissingEye, WrongId, ColourCode, LostData };

//! A recording of three consecutive bursts (sources 10 to 12) as Rift Home writes them, each from the whole picture's
//! warp on @p runner, with the copies, the CPU's shift of their depth and the shift the card read; @p fault breaks one
//! thing.
bool writeBurstRecording(const QString &directory, WarpRunner &runner, Fault fault)
{
    const int w = 400, h = 48, sw = 100, sh = 12;
    WarpRunner::Input whole;
    whole.width = w;
    whole.height = h;
    whole.half = false;
    whole.pixels.resize(w * h * 4);
    for (int i = 0; i < w * h * 4; ++i) {
        whole.pixels[i] = char(uint8_t((i * 37 + (i / (w * 4)) * 11) & 0xff));
    }
    whole.shiftWidth = sw;
    whole.shiftHeight = sh;
    whole.shift.resize(size_t(sw) * sh);
    for (size_t i = 0; i < whole.shift.size(); ++i) {
        whole.shift[i] = float((i / 4) % 2 ? 2.0 : 6.5) / float(w);
    }
    whole.film[2] = sw - 1;
    whole.film[3] = sh - 1;
    const QRect crop(176, 8, 48, 32);
    const int around = int(std::ceil(0.05f * float(w))) + 96 + 16;
    const QRect margin = crop.adjusted(-around, -16, around, 16).intersected(QRect(0, 0, w, h));
    whole.debugRect = crop;
    WarpRunner::Output out;
    if (!runner.run(whole, out)) {
        return false;
    }
    const StreamId s{3, 1};
    Recorder r(directory, 1 << 26);
    r.grid(s, 10, "shift", Recorder::GridType::F32, sw, sh, 1, whole.shift.data());
    for (uint64_t source = 10; source <= 12; ++source) {
        if (!(fault == Fault::MissingCopy && source == 11)) {
            r.event("copy", s, source, {});
        }
        QByteArray part(margin.width() * margin.height() * 4, Qt::Uninitialized);
        for (int y = 0; y < margin.height(); ++y) {
            std::memcpy(part.data() + size_t(y) * margin.width() * 4, whole.pixels.constData() + (size_t(margin.y() + y) * w + margin.x()) * 4,
                        size_t(margin.width()) * 4);
        }
        r.grid(s, source, "picture", Recorder::GridType::U8, margin.width(), margin.height(), 4, part.constData());
        r.grid(s, source, "shift-gpu", Recorder::GridType::F32, sw, sh, 1, whole.shift.data());
        for (int eye = 0; eye < 2; ++eye) {
            if (fault == Fault::MissingEye && source == 12 && eye == 1) {
                continue;
            }
            r.grid(s, source, eye == 0 ? "left-decisions" : "right-decisions", Recorder::GridType::F32, crop.width(), crop.height() * 2, 4,
                   out.decisions[eye].data());
            const QByteArray &eyeBytes = eye == 0 ? out.left : out.right;
            QByteArray eyeCrop(crop.width() * crop.height() * 4, Qt::Uninitialized);
            for (int y = 0; y < crop.height(); ++y) {
                std::memcpy(eyeCrop.data() + size_t(y) * crop.width() * 4, eyeBytes.constData() + (size_t(crop.y() + y) * w + crop.x()) * 4,
                            size_t(crop.width()) * 4);
            }
            if (fault == Fault::ColourCode && source == 11 && eye == 0) {
                eyeCrop[100] = char(uint8_t(eyeCrop[100]) ^ 0x01); // one code
            }
            r.grid(s, source, eye == 0 ? "left-warp" : "right-warp", Recorder::GridType::U8, crop.width(), crop.height(), 4, eyeCrop.constData());
        }
        r.event("burst", s, source,
                {{"depth", fault == Fault::WrongId && source == 12 ? 99.0 : 10.0}, {"cropX", crop.x()}, {"cropY", crop.y()}, {"cropWidth", crop.width()},
                 {"cropHeight", crop.height()}, {"marginX", margin.x()}, {"marginY", margin.y()}, {"marginWidth", margin.width()},
                 {"marginHeight", margin.height()}, {"warpWidth", w}, {"warpHeight", h}, {"filmLeft", 0}, {"filmTop", 0}, {"filmRight", sw - 1},
                 {"filmBottom", sh - 1}});
    }
    return true;
}

StrictRequest burstRequest()
{
    StrictRequest q;
    q.stream = {3, 1};
    q.from = 10;
    q.to = 12;
    q.shiftGpu = true;
    q.warp = true;
    return q;
}
} // namespace

class TestReplay : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! Every source's fate counted; an id never copied and a source with no fate are reported.
    //! Strict validation accepts a whole recording and rejects each kind of missing or wrong evidence, with its reason:
    //! an empty recording, a single event, a source never copied in the interval, one eye missing, a burst naming a depth
    //! that was never recorded, one colour code changed, and data the writer lost.
    void strictValidationRejectsMissingEvidence()
    {
        WarpRunner runner;
        if (!runner.ready()) {
            QSKIP("no Vulkan device here");
        }
        const auto run = [&](Fault fault) {
            QTemporaryDir dir;
            const QString path = dir.path() + QStringLiteral("/run");
            if (!writeBurstRecording(path, runner, fault)) {
                return StrictResult();
            }
            if (fault == Fault::LostData) {
                QFile summary(path + QStringLiteral("/summary.json"));
                summary.open(QIODevice::ReadOnly);
                QJsonObject o = QJsonDocument::fromJson(summary.readAll()).object();
                summary.close();
                o.insert(QStringLiteral("droppedData"), 1);
                summary.open(QIODevice::WriteOnly | QIODevice::Truncate);
                summary.write(QJsonDocument(o).toJson());
            }
            Recording recording;
            recording.open(path, nullptr);
            return validate(recording, burstRequest(), &runner);
        };
        const StrictResult valid = run(Fault::None);
        QVERIFY2(valid.ok, qPrintable(valid.lines.join(QLatin1String("; "))));
        for (Fault fault : {Fault::MissingCopy, Fault::MissingEye, Fault::WrongId, Fault::ColourCode, Fault::LostData}) {
            const StrictResult bad = run(fault);
            QVERIFY2(!bad.ok, qPrintable(QStringLiteral("fault %1 accepted: %2").arg(int(fault)).arg(bad.lines.join(QLatin1String("; ")))));
        }
        // An empty recording and a single event.
        QTemporaryDir empty;
        {
            Recorder r(empty.path() + QStringLiteral("/run"), 1 << 20);
            Q_UNUSED(r);
        }
        Recording nothing;
        QVERIFY(nothing.open(empty.path() + QStringLiteral("/run"), nullptr));
        QVERIFY(!validate(nothing, burstRequest(), &runner).ok);
        QTemporaryDir single;
        {
            Recorder r(single.path() + QStringLiteral("/run"), 1 << 20);
            r.event("shift-end", {3, 1}, 10, {{"x", 0.0}});
        }
        Recording one;
        QVERIFY(one.open(single.path() + QStringLiteral("/run"), nullptr));
        StrictRequest depthOnly;
        depthOnly.stream = {3, 1};
        depthOnly.from = 10;
        depthOnly.to = 10;
        depthOnly.depth = true;
        QVERIFY(!validate(one, depthOnly, &runner).ok);
    }

    void integrityAccountsForEverySource()
    {
        QTemporaryDir dir;
        const StreamId s{2, 1};
        {
            Recorder r(dir.path() + QStringLiteral("/run"), 1 << 20);
            for (uint64_t id = 1; id <= 30; ++id) {
                if (id != 5) {
                    r.eventAt(int64_t(id), "copy", s, id);
                }
            }
            for (uint64_t id = 1; id <= 30; ++id) {
                if (id == 7) {
                    r.event("skip", s, id);
                } else if (id == 8) {
                    r.event("drop", s, id, {{"queue", 4}});
                } else if (id == 9) {
                    r.event("no-depth", s, id, {{"reason", 1}});
                } else if (id == 10) {
                    // copied, then nothing: unexplained
                } else if (id != 5) {
                    r.event("eyes", s, id, {{"ok", 1}});
                }
            }
        }
        Recording recording;
        QVERIFY(recording.open(dir.path() + QStringLiteral("/run"), nullptr));
        const Integrity i = checkIntegrity(recording, s);
        QCOMPARE(i.sources, uint64_t(29));
        QCOMPARE(i.missingIds, uint64_t(1));
        QCOMPARE(i.skipped, uint64_t(1));
        QCOMPARE(i.dropped, uint64_t(1));
        QCOMPARE(i.withoutDepth, uint64_t(1));
        QCOMPARE(i.unexplained, uint64_t(1));
        QCOMPARE(i.withEyes, uint64_t(25));
    }

    //! A worker's recording replays exactly: the shift's three stages and FilmArea's boxes, from the recorded states.
    void depthStagesReplayExactly()
    {
        QTemporaryDir dir;
        auto recorder = std::make_shared<Recorder>(dir.path() + QStringLiteral("/run"), 1 << 26);
        recorder->setDataWindow(0.0, 1e6);
        const StreamId s{3, 1};
        {
            DepthWorker worker([](QString *) { return std::make_unique<GradientRunner>(); }, false);
            worker.setRecorder(recorder);
            worker.setStrength(0.03f);
            worker.setRounder(true);
            worker.submit({picture(160, 90, 0), 160, 90, 1, s});
            QElapsedTimer waited;
            waited.start();
            while (worker.model() != DepthWorker::Model::Ready && waited.elapsed() < 5000) {
                QThread::msleep(2);
            }
            uint64_t last = 0;
            for (uint64_t id = 2; id < 14; ++id) {
                worker.submit({picture(160, 90, int(id)), 160, 90, id, s});
                waited.restart();
                while (last != id && waited.elapsed() < 5000) {
                    while (std::optional<DepthWorker::Depth> d = worker.take()) {
                        last = d->id;
                    }
                    QThread::msleep(1);
                }
            }
            QCOMPARE(last, uint64_t(13));
        }
        recorder->flush();
        Recording recording;
        QVERIFY(recording.open(recorder->directory(), nullptr));
        const DepthReplay r = replayDepthStages(recording, s);
        QVERIFY2(r.notes.isEmpty(), qPrintable(r.notes.join(QLatin1String("; "))));
        QCOMPARE(r.pictures, 12);
        QCOMPARE(r.shift.exact, 12);
        QCOMPARE(r.followed.exact, 12);
        QCOMPARE(r.shaped.exact, 12);
        QCOMPARE(r.film.exact, r.film.pictures);
        QVERIFY(r.film.pictures >= 12);
    }

    //! A burst written as Rift Home writes one (from a whole picture's warp: its crop with a margin, the decisions and the
    //! eyes over the crop) replays through the crop with every decision the same and colours within the tolerance.
    void warpReplaysABurst_data()
    {
        QTest::addColumn<bool>("half");
        QTest::newRow("float pictures") << true;
        QTest::newRow("8-bit pictures") << false;
    }

    void warpReplaysABurst()
    {
        QFETCH(bool, half);
        WarpRunner runner;
        if (!runner.ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 400, h = 48, sw = 100, sh = 12;
        const int bytesPerPixel = half ? 8 : 4;
        const Recorder::GridType type = half ? Recorder::GridType::F16 : Recorder::GridType::U8;
        WarpRunner::Input whole;
        whole.width = w;
        whole.height = h;
        whole.half = half;
        whole.pixels.resize(w * h * bytesPerPixel);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float v = 0.5f + 0.4f * std::sin(0.41f * float(x) + 0.63f * float(y));
                const float values[4] = {v, (x / 7 + y / 5) % 2 ? 0.8f : 0.2f, 1.0f - v, 1.0f};
                for (int ch = 0; ch < 4; ++ch) {
                    const size_t i = (size_t(y) * w + x) * 4 + ch;
                    if (half) {
                        reinterpret_cast<qfloat16 *>(whole.pixels.data())[i] = qfloat16(values[ch]);
                    } else {
                        whole.pixels[qsizetype(i)] = char(uint8_t(std::lround(values[ch] * 255.0f)));
                    }
                }
            }
        }
        whole.shiftWidth = sw;
        whole.shiftHeight = sh;
        whole.shift.resize(size_t(sw) * sh);
        for (int y = 0; y < sh; ++y) {
            for (int x = 0; x < sw; ++x) {
                whole.shift[size_t(y) * sw + x] = ((x / 4 + y / 3) % 2 ? 2.0f : 6.5f) / float(w);
            }
        }
        whole.film[2] = sw - 1;
        whole.film[3] = sh - 1;
        // The crop, and its margin as Rift Home takes it (the largest move, a gap's search, the guide's and colours'
        // footprints: 5 % of the width, 96 and 16 pixels each side).
        const QRect crop(176, 8, 48, 32);
        const int around = int(std::ceil(0.05f * float(w))) + 96 + 16;
        const QRect margin = crop.adjusted(-around, -16, around, 16).intersected(QRect(0, 0, w, h));
        QVERIFY(margin.left() > 0 && margin.right() < w - 1); // a real offset on both sides
        whole.debugRect = crop;
        WarpRunner::Output wholeOut;
        QVERIFY(runner.run(whole, wholeOut));
        QTemporaryDir dir;
        const StreamId s{4, 1};
        const uint64_t source = 77;
        {
            Recorder r(dir.path() + QStringLiteral("/run"), 1 << 26);
            QByteArray part(margin.width() * margin.height() * bytesPerPixel, Qt::Uninitialized);
            for (int y = 0; y < margin.height(); ++y) {
                std::memcpy(part.data() + size_t(y) * margin.width() * bytesPerPixel,
                            whole.pixels.constData() + (size_t(margin.y() + y) * w + margin.x()) * bytesPerPixel, size_t(margin.width()) * bytesPerPixel);
            }
            r.grid(s, source, "picture", type, margin.width(), margin.height(), 4, part.constData());
            r.grid(s, source, "shift-gpu", Recorder::GridType::F32, sw, sh, 1, whole.shift.data());
            for (int eye = 0; eye < 2; ++eye) {
                r.grid(s, source, eye == 0 ? "left-decisions" : "right-decisions", Recorder::GridType::F32, crop.width(), crop.height() * 2, 4,
                       wholeOut.decisions[eye].data());
                const QByteArray &eyeBytes = eye == 0 ? wholeOut.left : wholeOut.right;
                QByteArray eyeCrop(crop.width() * crop.height() * bytesPerPixel, Qt::Uninitialized);
                for (int y = 0; y < crop.height(); ++y) {
                    std::memcpy(eyeCrop.data() + size_t(y) * crop.width() * bytesPerPixel,
                                eyeBytes.constData() + (size_t(crop.y() + y) * w + crop.x()) * bytesPerPixel, size_t(crop.width()) * bytesPerPixel);
                }
                r.grid(s, source, eye == 0 ? "left-warp" : "right-warp", type, crop.width(), crop.height(), 4, eyeCrop.constData());
            }
            r.event("burst", s, source,
                    {{"cropX", crop.x()}, {"cropY", crop.y()}, {"cropWidth", crop.width()}, {"cropHeight", crop.height()}, {"marginX", margin.x()},
                     {"marginY", margin.y()}, {"marginWidth", margin.width()}, {"marginHeight", margin.height()}, {"warpWidth", w}, {"warpHeight", h},
                     {"filmLeft", 0}, {"filmTop", 0}, {"filmRight", sw - 1}, {"filmBottom", sh - 1}});
        }
        Recording recording;
        QVERIFY(recording.open(dir.path() + QStringLiteral("/run"), nullptr));
        const WarpReplay r = replayWarp(recording, s, runner);
        QVERIFY2(r.notes.isEmpty(), qPrintable(r.notes.join(QLatin1String("; "))));
        QCOMPARE(r.replayed, 1);
        QCOMPARE(r.decisions, uint64_t(crop.width()) * crop.height() * 2 * 2);
        QCOMPARE(r.decisionsDiffering, uint64_t(0));
        QCOMPARE(r.coloursOver, uint64_t(0));
        QCOMPARE(r.coloursExact, r.colours); // (the same device)
        QCOMPARE(r.colours, uint64_t(crop.width()) * crop.height() * 4 * 2);
    }

    //! The layers as they went out, counted: both eyes' video, one eye's only, other surfaces over the video in its plane,
    //! under it, in front of it.
    void compositionCountsWhatWentOut()
    {
        QTemporaryDir dir;
        const StreamId s{6, 1};
        {
            Recorder r(dir.path() + QStringLiteral("/run"), 1 << 20);
            // A window 2 m ahead turned 30 degrees about Y: its plane's normal (sin 30, 0, cos 30).
            const double qy = std::sin(M_PI / 12.0), qw = std::cos(M_PI / 12.0);
            const auto layer = [&](int frame, uint64_t surface, int eye, int order, bool converted, double x, double y, double z) {
                r.event("layer", s, converted ? 40 + frame : 0,
                        {{"frame", frame}, {"surface", double(surface)}, {"eye", eye}, {"order", order}, {"kind", 0}, {"x", x}, {"y", y}, {"z", z},
                         {"qx", 0.0}, {"qy", qy}, {"qz", 0.0}, {"qw", qw}, {"a", 1.6}, {"b", 0.9}, {"c", 0.0}, {"rectX", 0}, {"rectY", 0},
                         {"rectWidth", 1920}, {"rectHeight", 1080}, {"converted", converted ? 1 : 0}});
            };
            const double along = 0.3; // in the plane: along its X axis (cos 30, 0, -sin 30)
            const double px = along * std::cos(M_PI / 6.0), pz = -2.0 - along * std::sin(M_PI / 6.0);
            // Frame 1: both eyes, captions over them in the plane. Frame 2: one eye. Frame 3: captions under the video.
            // Frame 4: captions 1 cm in front of the plane.
            layer(1, 9, 0, 0, true, 0.0, 0.0, -2.0);
            layer(1, 9, 1, 1, true, 0.0, 0.0, -2.0);
            layer(1, 12, 2, 2, false, px, -0.3, pz);
            layer(2, 9, 0, 0, true, 0.0, 0.0, -2.0);
            layer(2, 12, 2, 1, false, px, -0.3, pz);
            layer(3, 12, 2, 0, false, px, -0.3, pz);
            layer(3, 9, 0, 1, true, 0.0, 0.0, -2.0);
            layer(3, 9, 1, 2, true, 0.0, 0.0, -2.0);
            layer(4, 9, 0, 0, true, 0.0, 0.0, -2.0);
            layer(4, 9, 1, 1, true, 0.0, 0.0, -2.0);
            layer(4, 12, 2, 2, false, px + 0.01 * std::sin(M_PI / 6.0), -0.3, pz + 0.01 * std::cos(M_PI / 6.0));
            r.event("runtime-shot", s, 41, {{"frame", 1}, {"taken", 0}});
        }
        Recording recording;
        QVERIFY(recording.open(dir.path() + QStringLiteral("/run"), nullptr));
        const Composition c = checkComposition(recording, s);
        QCOMPARE(c.frames, 4);
        QCOMPARE(c.videoPairs, 3);
        QCOMPARE(c.videoOneEye, 1);
        QCOMPARE(c.videoEyesUnlike, 0);
        QCOMPARE(c.othersUnder, 1);
        QCOMPARE(c.othersOffPlane, 1);
        QCOMPARE(c.othersOneEye, 0);
        QCOMPARE(c.others.size(), size_t(1));
        QCOMPARE(c.others.at(12), 4);
        QCOMPARE(c.runtimeShots, 1);
        QCOMPARE(c.runtimeShotsTaken, 0);
    }

    void resampleReplaysTheShownEyes_data()
    {
        QTest::addColumn<bool>("half");
        QTest::addColumn<int>("mode");
        QTest::addColumn<int>("encoding");
        QTest::addColumn<int>("shownWidth");
        QTest::addColumn<int>("shownHeight");
        QTest::newRow("float, smaller") << true << 0 << 0 << 200 << 48;
        QTest::newRow("8-bit sRGB, smaller") << false << 0 << 1 << 133 << 35;
        QTest::newRow("float PQ, twice as big") << true << 1 << 2 << 800 << 192;
    }

    //! A burst's whole shown eyes, made by the resample from the whole full-size eyes, replay from the crop alone wherever
    //! a shown pixel's footprint lies in it (here from the picture's left edge, the window's left edge cleared): every
    //! value the same, and a changed value is seen.
    void resampleReplaysTheShownEyes()
    {
        QFETCH(bool, half);
        QFETCH(int, mode);
        QFETCH(int, encoding);
        QFETCH(int, shownWidth);
        QFETCH(int, shownHeight);
        WarpRunner runner;
        if (!runner.ready()) {
            QSKIP("no Vulkan device here");
        }
        const int w = 400, h = 96;
        const size_t bytesPerPixel = half ? 8 : 4;
        const QRect crop(0, 24, 160, 48);
        const uint32_t edges = 1;
        QTemporaryDir dir;
        const StreamId s{5, 2};
        const uint64_t source = 91;
        QByteArray liveShown[2];
        {
            Recorder r(dir.path() + QStringLiteral("/run"), 1 << 26);
            for (int eye = 0; eye < 2; ++eye) {
                WarpRunner::ResampleInput full;
                full.width = w;
                full.height = h;
                full.half = half;
                full.pixels.resize(qsizetype(size_t(w) * h * bytesPerPixel));
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        const float v[4] = {0.5f + 0.45f * std::sin(0.37f * float(x + 3 * eye) + 0.71f * float(y)),
                                            (x / 3 + y / 2) % 2 ? 0.9f : 0.1f, 0.5f + 0.45f * std::cos(0.23f * float(x) - 0.4f * float(y)), 1.0f};
                        for (int ch = 0; ch < 4; ++ch) {
                            const size_t i = (size_t(y) * w + x) * 4 + ch;
                            if (half) {
                                reinterpret_cast<qfloat16 *>(full.pixels.data())[i] = qfloat16(v[ch]);
                            } else {
                                full.pixels[qsizetype(i)] = char(uint8_t(std::lround(v[ch] * 255.0f)));
                            }
                        }
                    }
                }
                full.shownWidth = shownWidth;
                full.shownHeight = shownHeight;
                full.encoding = uint32_t(encoding);
                full.mode = uint32_t(mode);
                full.edges = edges;
                QVERIFY(runner.resample(full, liveShown[eye]));
                QByteArray eyeCrop(qsizetype(size_t(crop.width()) * crop.height() * bytesPerPixel), Qt::Uninitialized);
                for (int y = 0; y < crop.height(); ++y) {
                    std::memcpy(eyeCrop.data() + size_t(y) * crop.width() * bytesPerPixel,
                                full.pixels.constData() + (size_t(crop.y() + y) * w + crop.x()) * bytesPerPixel, size_t(crop.width()) * bytesPerPixel);
                }
                const Recorder::GridType type = half ? Recorder::GridType::F16 : Recorder::GridType::U8;
                r.grid(s, source, eye == 0 ? "left-warp" : "right-warp", type, crop.width(), crop.height(), 4, eyeCrop.constData());
                r.grid(s, source, eye == 0 ? "left-shown" : "right-shown", type, shownWidth, shownHeight, 4, liveShown[eye].constData());
            }
            r.event("burst", s, source,
                    {{"cropX", crop.x()}, {"cropY", crop.y()}, {"cropWidth", crop.width()}, {"cropHeight", crop.height()}, {"warpWidth", w},
                     {"warpHeight", h}, {"shownWidth", shownWidth}, {"shownHeight", shownHeight}, {"scaled", 1}, {"float", half ? 1 : 0},
                     {"encoding", encoding}, {"scaleMode", mode}, {"edges", double(edges)}, {"sharpen", 0.0}});
        }
        Recording recording;
        QVERIFY(recording.open(dir.path() + QStringLiteral("/run"), nullptr));
        const ResampleReplay r = replayResample(recording, s, runner);
        QVERIFY2(r.notes.isEmpty(), qPrintable(r.notes.join(QLatin1String("; "))));
        QCOMPARE(r.replayed, 1);
        QCOMPARE(r.resampled, 1);
        // From the picture's edge (the cleared column included) to where a footprint leaves the crop.
        QCOMPARE(r.shownCompared[0], 0);
        QVERIFY(r.shownCompared[2] > 0 && r.shownCompared[3] > 0);
        const double ratioX = double(w) / shownWidth, ratioY = double(h) / shownHeight;
        QVERIFY(std::ceil((r.shownCompared[2]) * ratioX) + 3 <= crop.right());
        QVERIFY(std::floor(r.shownCompared[1] * ratioY) - 3 >= crop.top());
        QCOMPARE(r.colours, uint64_t(r.shownCompared[2]) * r.shownCompared[3] * 4 * 2);
        QCOMPARE(r.coloursExact, r.colours);
        QCOMPARE(r.coloursOver, uint64_t(0));

        // One live value changed inside the compared pixels: seen.
        QTemporaryDir changedDir;
        {
            Recorder r2(changedDir.path() + QStringLiteral("/run"), 1 << 26);
            for (int eye = 0; eye < 2; ++eye) {
                Recorder::GridHeader header;
                QByteArray values;
                QVERIFY(recording.grid(s, source, eye == 0 ? "left-warp" : "right-warp", header, values));
                r2.grid(s, source, eye == 0 ? "left-warp" : "right-warp", header.type,
                        header.width, header.height, 4, values.constData());
                QByteArray shown = liveShown[eye];
                if (eye == 1) {
                    const size_t at = (size_t(r.shownCompared[1] + 2) * shownWidth + r.shownCompared[0] + 3) * 4;
                    if (half) {
                        reinterpret_cast<qfloat16 *>(shown.data())[at] = qfloat16(2.0f);
                    } else {
                        shown[qsizetype(at)] = char(uint8_t(shown[qsizetype(at)]) ^ 0x40);
                    }
                }
                r2.grid(s, source, eye == 0 ? "left-shown" : "right-shown", half ? Recorder::GridType::F16 : Recorder::GridType::U8, shownWidth,
                        shownHeight, 4, shown.constData());
            }
            r2.event("burst", s, source,
                     {{"cropX", crop.x()}, {"cropY", crop.y()}, {"cropWidth", crop.width()}, {"cropHeight", crop.height()}, {"warpWidth", w},
                      {"warpHeight", h}, {"shownWidth", shownWidth}, {"shownHeight", shownHeight}, {"scaled", 1}, {"float", half ? 1 : 0},
                      {"encoding", encoding}, {"scaleMode", mode}, {"edges", double(edges)}, {"sharpen", 0.0}});
        }
        Recording changed;
        QVERIFY(changed.open(changedDir.path() + QStringLiteral("/run"), nullptr));
        const ResampleReplay c = replayResample(changed, s, runner);
        QCOMPARE(c.coloursOver, uint64_t(1));
        QCOMPARE(c.coloursExact, c.colours - 1);
    }
};

QTEST_MAIN(TestReplay)
#include "tst_replay.moc"

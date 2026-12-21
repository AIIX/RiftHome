// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "Replay.hpp"

#include "WarpRunner.hpp"
#include "video3d/Classic3d.hpp"
#include "video3d/Stereo3d.hpp"

#include <QDir>
#include <QFile>
#include <QFloat16>
#include <QJsonDocument>
#include <QRect>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

#if defined(__SSE__)
#include <xmmintrin.h>
#endif

namespace RiftHome::Video3dReplay
{

using Video3d::Recorder;

bool Recording::open(const QString &directory, QString *error)
{
    m_directory = directory;
    m_events.clear();
    QFile manifest(directory + QStringLiteral("/manifest.json"));
    if (manifest.open(QIODevice::ReadOnly)) {
        m_manifest = QJsonDocument::fromJson(manifest.readAll()).object();
    }
    m_summary = QJsonObject();
    QFile summary(directory + QStringLiteral("/summary.json"));
    if (summary.open(QIODevice::ReadOnly)) {
        m_summary = QJsonDocument::fromJson(summary.readAll()).object();
    }
    m_malformed = 0;
    QFile file(directory + QStringLiteral("/events.csv"));
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("no events.csv in %1").arg(directory);
        }
        return false;
    }
    const QList<QByteArray> lines = file.readAll().split('\n');
    for (int i = 1; i < lines.size(); ++i) {
        const QList<QByteArray> f = lines[i].split(',');
        if (f.size() < 6) {
            m_malformed += lines[i].trimmed().isEmpty() ? 0 : 1;
            continue;
        }
        Event e;
        e.ns = f[0].toLongLong();
        e.stage = f[1];
        e.stream.window = f[2].toInt();
        e.stream.generation = f[3].toUInt();
        e.source = f[4].toULongLong();
        for (const QByteArray &pair : f[5].split(';')) {
            const int eq = pair.indexOf('=');
            if (eq > 0) {
                e.values.insert(pair.left(eq), pair.mid(eq + 1).toDouble());
            }
        }
        m_events.push_back(std::move(e));
    }
    return true;
}

std::vector<StreamId> Recording::streams() const
{
    std::vector<StreamId> found;
    for (const Event &e : m_events) {
        if (e.stream.window != 0 && std::find(found.begin(), found.end(), e.stream) == found.end()) {
            found.push_back(e.stream);
        }
    }
    return found;
}

QByteArray Recording::data(StreamId stream, uint64_t source, const char *name) const
{
    QFile file(QStringLiteral("%1/stream-%2-%3/%4-%5.bin").arg(m_directory).arg(stream.window).arg(stream.generation).arg(source).arg(QLatin1String(name)));
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool Recording::grid(StreamId stream, uint64_t source, const char *name, Recorder::GridHeader &header, QByteArray &values) const
{
    return Recorder::readGrid(data(stream, source, name), header, values);
}

Integrity checkIntegrity(const Recording &recording, StreamId stream)
{
    Integrity report;
    std::set<uint64_t> sources;
    std::map<uint64_t, QByteArray> fate;
    int64_t lastNs = 0;
    for (const Event &e : recording.events()) {
        if (!(e.stream == stream)) {
            continue;
        }
        lastNs = std::max(lastNs, e.ns);
        if (e.stage == "copy" || e.stage == "reshow") {
            sources.insert(e.source);
        } else if (e.stage == "eyes" && e.value("ok") == 1.0) {
            fate[e.source] = "eyes";
        } else if ((e.stage == "skip" || e.stage == "drop" || e.stage == "no-depth") && !fate.count(e.source)) {
            fate[e.source] = e.stage;
        }
    }
    if (sources.empty()) {
        return report;
    }
    report.sources = sources.size();
    report.firstSource = *sources.begin();
    report.lastSource = *sources.rbegin();
    report.missingIds = report.lastSource - report.firstSource + 1 - report.sources;
    // The last copies of a stream may still have been on their way when the recording ended (a few frames' worth).
    const uint64_t tail = 8;
    for (uint64_t id : sources) {
        const auto it = fate.find(id);
        if (it == fate.end()) {
            if (id + tail <= report.lastSource) {
                ++report.unexplained;
                if (report.notes.size() < 20) {
                    report.notes << QStringLiteral("source %1: copied, no fate recorded").arg(id);
                }
            }
        } else if (it->second == "eyes") {
            ++report.withEyes;
        } else if (it->second == "skip") {
            ++report.skipped;
        } else if (it->second == "drop") {
            ++report.dropped;
        } else {
            ++report.withoutDepth;
        }
    }
    if (report.missingIds) {
        report.notes << QStringLiteral("%1 source id(s) between %2 and %3 never copied").arg(report.missingIds).arg(report.firstSource).arg(report.lastSource);
    }
    return report;
}

namespace
{

bool floats(const Recording &recording, StreamId stream, uint64_t source, const char *name, QSize &size, std::vector<float> &values)
{
    Recorder::GridHeader header;
    QByteArray bytes;
    if (!recording.grid(stream, source, name, header, bytes) || header.type != Recorder::GridType::F32 || header.channels != 1) {
        return false;
    }
    size = QSize(header.width, header.height);
    values.resize(size_t(header.width) * header.height);
    std::memcpy(values.data(), bytes.constData(), values.size() * sizeof(float));
    return true;
}

void compare(StageMatch &match, const std::vector<float> &replayed, const std::vector<float> &recorded)
{
    ++match.pictures;
    if (replayed.size() == recorded.size() && std::memcmp(replayed.data(), recorded.data(), replayed.size() * sizeof(float)) == 0) {
        ++match.exact;
        return;
    }
    double largest = replayed.size() == recorded.size() ? 0.0 : INFINITY;
    for (size_t i = 0; i < std::min(replayed.size(), recorded.size()); ++i) {
        largest = std::max(largest, double(std::abs(replayed[i] - recorded[i])));
    }
    match.largestDifference = std::max(match.largestDifference, largest);
}

} // namespace

DepthReplay replayDepthStages(const Recording &recording, StreamId stream)
{
#if defined(__SSE__)
    // As the worker's threads run (DepthWorker: flush to zero, denormals are zero): the same numbers.
    const unsigned csr = _mm_getcsr();
    _mm_setcsr(csr | 0x8040);
#endif
    DepthReplay report;
    // The shift thread's order: its shift-end and shift-params events.
    std::vector<const Event *> shifted;
    std::map<uint64_t, const Event *> params;
    std::vector<const Event *> modelled; // the model thread's order: its film events
    for (const Event &e : recording.events()) {
        if (!(e.stream == stream)) {
            continue;
        }
        if (e.stage == "shift-end") {
            shifted.push_back(&e);
        } else if (e.stage == "shift-params") {
            params[e.source] = &e;
        } else if (e.stage == "film") {
            modelled.push_back(&e);
        }
    }
    // The shift: from its saved state on, every picture the shift thread made in order. Recordings of the classic
    // conversion (0.1.2's, "classic-state") replay with ClassicParallax and record the shift alone (followed and shaped
    // are then the shift's own match).
    Video3d::Parallax parallax;
    Video3d::ClassicParallax classic;
    bool started = false, isClassic = false;
    for (const Event *e : shifted) {
        if (!started) {
            const QByteArray classicState = recording.data(stream, e->source, "classic-state");
            const QByteArray state = classicState.isEmpty() ? recording.data(stream, e->source, "parallax-state") : classicState;
            if (state.isEmpty()) {
                continue;
            }
            isClassic = !classicState.isEmpty();
            if (isClassic ? !classic.restoreState(state) : !parallax.restoreState(state)) {
                report.notes << QStringLiteral("source %1: the shift's state does not read").arg(e->source);
                break;
            }
            started = true;
            report.firstSource = e->source;
        }
        const auto p = params.find(e->source);
        QSize size, shiftSize, followedSize, shapedSize;
        std::vector<float> depth, recordedShift, recordedFollowed, recordedShaped;
        if (p == params.end() || !floats(recording, stream, e->source, "depth", size, depth) || !floats(recording, stream, e->source, "shift", shiftSize, recordedShift)
            || (!isClassic
                && (!floats(recording, stream, e->source, "followed", followedSize, recordedFollowed)
                    || !floats(recording, stream, e->source, "shaped", shapedSize, recordedShaped)))) {
            report.notes << QStringLiteral("source %1: its data is not all recorded: the replay stops (the state cannot go on without it)").arg(e->source);
            break;
        }
        const Event &q = *p->second;
        if (isClassic) {
            classic.strength = float(q.value("strength"));
            classic.rounder = q.value("rounder") == 1.0;
            classic.convergence = float(q.value("convergence"));
            if (q.value("distance") == 1.0) {
                for (float &d : depth) {
                    d = 1.0f / std::max(d, 1e-6f);
                }
            }
            std::vector<float> shift;
            classic.rightShift(depth, size, shift);
            compare(report.shift, shift, recordedShift);
            compare(report.followed, shift, recordedShift);
            compare(report.shaped, shift, recordedShift);
            ++report.pictures;
            report.lastSource = e->source;
            continue;
        }
        parallax.strength = float(q.value("strength"));
        parallax.rounder = q.value("rounder") == 1.0;
        parallax.convergence = float(q.value("convergence"));
        parallax.flickerFollow = float(q.value("flickerFollow"));
        parallax.rangeFollow = float(q.value("rangeFollow"));
        parallax.smoothing = int(q.value("smoothing"));
        parallax.widenNear = q.value("widenNear") == 1.0;
        parallax.edgesAtWindow = q.value("edgesAtWindow") == 1.0;
        parallax.alignDepth = q.value("alignDepth") == 1.0; // (absent in recordings made before it: off)
        parallax.relaxThin = std::isnan(q.value("relaxThin")) ? 0 : int(q.value("relaxThin"));
        parallax.region = QRect(int(q.value("boxX")), int(q.value("boxY")), int(q.value("boxWidth")), int(q.value("boxHeight")));
        if (q.value("distance") == 1.0) {
            for (float &d : depth) {
                d = 1.0f / std::max(d, 1e-6f);
            }
        }
        Video3d::Parallax::Stages stages;
        parallax.stages = &stages;
        std::vector<float> shift;
        parallax.rightShift(depth, size, shift);
        parallax.stages = nullptr;
        compare(report.followed, stages.followed, recordedFollowed);
        compare(report.shaped, stages.shaped, recordedShaped);
        compare(report.shift, shift, recordedShift);
        ++report.pictures;
        report.lastSource = e->source;
    }
    if (!started) {
        report.notes << QStringLiteral("no shift state recorded for this stream: nothing to replay from");
    }
    // FilmArea: its state includes the picture it was saved at; from the next picture on, each probe in the model
    // thread's order gives the recorded box.
    Video3d::FilmArea film;
    bool filmStarted = false;
    for (const Event *e : modelled) {
        const QRect recordedBox(int(e->value("x")), int(e->value("y")), int(e->value("width")), int(e->value("height")));
        if (!filmStarted) {
            const QByteArray state = recording.data(stream, e->source, "film-state");
            if (state.isEmpty()) {
                continue;
            }
            if (!film.restoreState(state)) {
                report.notes << QStringLiteral("source %1: FilmArea's state does not read").arg(e->source);
                break;
            }
            filmStarted = true;
        } else {
            Recorder::GridHeader header;
            QByteArray probe;
            if (!recording.grid(stream, e->source, "probe", header, probe) || header.type != Recorder::GridType::U8 || header.channels != 4) {
                report.notes << QStringLiteral("source %1: no probe recorded: FilmArea's replay stops").arg(e->source);
                break;
            }
            film.add(reinterpret_cast<const uint8_t *>(probe.constData()), header.width, header.height);
        }
        ++report.film.pictures;
        if (film.region() == recordedBox) {
            ++report.film.exact;
        } else {
            report.film.largestDifference = 1.0;
            if (report.notes.size() < 20) {
                report.notes << QStringLiteral("source %1: FilmArea's box differs").arg(e->source);
            }
        }
    }
#if defined(__SSE__)
    _mm_setcsr(csr);
#endif
    return report;
}

namespace
{
//! Whether two stored colour values are at most one representable step apart: adjacent half floats (their bit patterns
//! in order, across zero too) or adjacent 8-bit codes. The declared tolerance for a replay on another device.
bool withinOneStep(const QByteArray &a, size_t ia, const QByteArray &b, size_t ib, bool half)
{
    if (!half) {
        return std::abs(int(uint8_t(a[qsizetype(ia)])) - int(uint8_t(b[qsizetype(ib)]))) <= 1;
    }
    const auto ordered = [](uint16_t bits) {
        return (bits & 0x8000u) ? -int(bits & 0x7fffu) : int(bits);
    };
    const uint16_t x = reinterpret_cast<const uint16_t *>(a.constData())[ia], y = reinterpret_cast<const uint16_t *>(b.constData())[ib];
    return std::abs(ordered(x) - ordered(y)) <= 1;
}
} // namespace

WarpReplay replayWarp(const Recording &recording, StreamId stream, WarpRunner &runner, uint64_t from, uint64_t to)
{
    WarpReplay report;
    report.device = runner.deviceName();
    for (const Event &e : recording.events()) {
        if (!(e.stream == stream) || e.stage != "burst" || e.source < from || e.source > to) {
            continue;
        }
        ++report.bursts;
        const QRect crop(int(e.value("cropX")), int(e.value("cropY")), int(e.value("cropWidth")), int(e.value("cropHeight")));
        const QRect margin(int(e.value("marginX")), int(e.value("marginY")), int(e.value("marginWidth")), int(e.value("marginHeight")));
        Recorder::GridHeader picture, shift;
        QByteArray pixels, shiftBytes;
        if (!recording.grid(stream, e.source, "picture", picture, pixels) || !recording.grid(stream, e.source, "shift-gpu", shift, shiftBytes)
            || picture.width != margin.width() || picture.height != margin.height()) {
            report.notes << QStringLiteral("source %1: the burst's picture or shift is not recorded whole").arg(e.source);
            continue;
        }
        WarpRunner::Input in;
        in.width = picture.width;
        in.height = picture.height;
        in.half = picture.type == Recorder::GridType::F16;
        in.pixels = pixels;
        in.shiftWidth = shift.width;
        in.shiftHeight = shift.height;
        in.shift.resize(size_t(shift.width) * shift.height);
        std::memcpy(in.shift.data(), shiftBytes.constData(), in.shift.size() * sizeof(float));
        in.film[0] = int(e.value("filmLeft"));
        in.film[1] = int(e.value("filmTop"));
        in.film[2] = int(e.value("filmRight"));
        in.film[3] = int(e.value("filmBottom"));
        in.view[0] = margin.x();
        in.view[1] = margin.y();
        in.view[2] = int(e.value("warpWidth"));
        in.view[3] = int(e.value("warpHeight"));
        in.debugRect = crop.translated(-margin.topLeft());
        WarpRunner::Output out;
        if (!runner.run(in, out)) {
            report.notes << QStringLiteral("source %1: the replay did not run").arg(e.source);
            continue;
        }
        ++report.replayed;
        const size_t cropPixels = size_t(crop.width()) * crop.height();
        for (int eye = 0; eye < 2; ++eye) {
            Recorder::GridHeader liveHeader, warpHeader;
            QByteArray liveDecisions, liveWarp;
            if (!recording.grid(stream, e.source, eye == 0 ? "left-decisions" : "right-decisions", liveHeader, liveDecisions)
                || !recording.grid(stream, e.source, eye == 0 ? "left-warp" : "right-warp", warpHeader, liveWarp)
                || size_t(liveDecisions.size()) != cropPixels * 2 * 16) {
                report.notes << QStringLiteral("source %1: eye %2's decisions or crop not recorded").arg(e.source).arg(eye);
                continue;
            }
            const auto *live = reinterpret_cast<const std::array<float, 4> *>(liveDecisions.constData());
            const std::vector<std::array<float, 4>> &replayed = out.decisions[eye];
            for (size_t i = 0; i < cropPixels; ++i) {
                // The scatter: the shift, how it was enlarged and its weight exactly; where it landed, less the origin.
                const auto &a = live[i], &b = replayed[i];
                // (Places are in the whole picture's columns in both: compared as they are.)
                const double landed = std::abs(double(a[3]) - double(b[3]));
                const bool scatterParts[4] = {a[0] == b[0], a[1] == b[1], a[2] == b[2], a[3] == b[3]};
                const auto &c = live[cropPixels + i], &d = replayed[cropPixels + i];
                bool resolveParts[4] = {c[0] == d[0], true, true, true};
                double sampled = 0.0;
                if (resolveParts[0] && c[0] == 0.0f) {
                    sampled = std::abs(double(c[3]) - double(d[3]));
                    resolveParts[1] = c[1] == d[1] + float(margin.x()); // (the key's column is the picture's own)
                    resolveParts[2] = c[2] == d[2];
                    resolveParts[3] = c[3] == d[3];
                } else if (resolveParts[0] && c[0] == 1.0f) {
                    sampled = std::abs(double(c[3]) - double(d[3]));
                    resolveParts[1] = c[1] == d[1];
                    resolveParts[3] = c[3] == d[3];
                }
                report.largestColumnDifference = std::max({report.largestColumnDifference, landed, sampled});
                bool scatterSame = true, resolveSame = true;
                for (int k = 0; k < 4; ++k) {
                    report.differing[k] += scatterParts[k] ? 0 : 1;
                    report.differing[4 + k] += resolveParts[k] ? 0 : 1;
                    scatterSame = scatterSame && scatterParts[k];
                    resolveSame = resolveSame && resolveParts[k];
                }
                report.decisions += 2;
                report.decisionsDiffering += (scatterSame ? 0 : 1) + (resolveSame ? 0 : 1);
            }
            // Colours over the crop: the replayed eye (margin's coordinates) against the live crop.
            const QByteArray &eyeBytes = eye == 0 ? out.left : out.right;
            const QRect at = crop.translated(-margin.topLeft());
            for (int y = 0; y < crop.height(); ++y) {
                for (int x = 0; x < crop.width(); ++x) {
                    for (int ch = 0; ch < 4; ++ch) {
                        double replayedValue, liveValue;
                        const size_t r = (size_t(at.y() + y) * in.width + at.x() + x) * 4 + ch;
                        const size_t l = (size_t(y) * crop.width() + x) * 4 + ch;
                        if (in.half) {
                            replayedValue = double(reinterpret_cast<const qfloat16 *>(eyeBytes.constData())[r]);
                            liveValue = double(reinterpret_cast<const qfloat16 *>(liveWarp.constData())[l]);
                        } else {
                            replayedValue = double(uint8_t(eyeBytes[qsizetype(r)]));
                            liveValue = double(uint8_t(liveWarp[qsizetype(l)]));
                        }
                        const double difference = std::abs(replayedValue - liveValue);
                        ++report.colours;
                        // Bit for bit: the stored values themselves (a half float's sign of zero included).
                        const bool same = in.half ? reinterpret_cast<const uint16_t *>(eyeBytes.constData())[r]
                                == reinterpret_cast<const uint16_t *>(liveWarp.constData())[l]
                                                  : eyeBytes[qsizetype(r)] == liveWarp[qsizetype(l)];
                        report.coloursExact += same ? 1 : 0;
                        report.coloursOver += withinOneStep(eyeBytes, r, liveWarp, l, in.half) ? 0 : 1;
                        report.largestColourDifference = std::max(report.largestColourDifference, difference);
                    }
                }
            }
        }
    }
    return report;
}

namespace
{
//! A colour value of a recorded or replayed picture (16-bit float or 8-bit RGBA), and the declared tolerance for it.
double colourAt(const QByteArray &bytes, size_t index, bool half)
{
    return half ? double(reinterpret_cast<const qfloat16 *>(bytes.constData())[index]) : double(uint8_t(bytes[qsizetype(index)]));
}

//! The shown pixels along one axis whose resample reads only the crop @p start, @p length of a full-size @p full (or the
//! picture's edge, where the crop reaches it): the area filter's footprint, or Lanczos-2's, with their bilinear taps.
std::pair<int, int> footprintInside(int full, int shown, int start, int length)
{
    const double ratio = double(full) / double(shown);
    int first = -1, last = -2;
    for (int c = 0; c < shown; ++c) {
        const int low = std::max(int(std::floor(c * ratio)) - 3, 0);
        const int high = std::min(int(std::ceil((c + 1) * ratio)) + 3, full - 1);
        if (low >= start && high <= start + length - 1) {
            first = first < 0 ? c : first;
            last = c;
        }
    }
    return {first, last};
}
} // namespace

ResampleReplay replayResample(const Recording &recording, StreamId stream, WarpRunner &runner, uint64_t from, uint64_t to)
{
    ResampleReplay report;
    report.device = runner.deviceName();
    for (const Event &e : recording.events()) {
        if (!(e.stream == stream) || e.stage != "burst" || e.source < from || e.source > to) {
            continue;
        }
        // The shown eyes over the crop (every pair), else whole (every so many pairs, and older recordings).
        Recorder::GridHeader shownHeader[2], warpHeader[2];
        QByteArray shown[2], warp[2];
        bool cropped = true, whole = true;
        for (int eye = 0; eye < 2; ++eye) {
            cropped = cropped && recording.grid(stream, e.source, eye == 0 ? "left-shown-crop" : "right-shown-crop", shownHeader[eye], shown[eye]);
        }
        for (int eye = 0; eye < 2 && !cropped; ++eye) {
            whole = whole && recording.grid(stream, e.source, eye == 0 ? "left-shown" : "right-shown", shownHeader[eye], shown[eye]);
        }
        for (int eye = 0; eye < 2; ++eye) {
            whole = whole && recording.grid(stream, e.source, eye == 0 ? "left-warp" : "right-warp", warpHeader[eye], warp[eye]);
        }
        if (!(cropped || whole) || warp[0].isEmpty() || warp[1].isEmpty()) {
            continue; // (no shown eyes with this pair)
        }
        ++report.bursts;
        if (std::isnan(e.value("scaleMode")) || std::isnan(e.value("edges")) || std::isnan(e.value("sharpen"))) {
            report.notes << QStringLiteral("source %1: the burst does not record the resample's settings: not replayed").arg(e.source);
            continue;
        }
        const QRect crop(int(e.value("cropX")), int(e.value("cropY")), int(e.value("cropWidth")), int(e.value("cropHeight")));
        const int fullWidth = int(e.value("warpWidth")), fullHeight = int(e.value("warpHeight"));
        const int shownWidth = int(e.value("shownWidth")), shownHeight = int(e.value("shownHeight"));
        const bool half = warpHeader[0].type == Recorder::GridType::F16;
        const size_t bytesPerPixel = half ? 8 : 4;
        const QRect view = cropped ? QRect(int(e.value("shownCropX")), int(e.value("shownCropY")), int(e.value("shownCropWidth")), int(e.value("shownCropHeight")))
                                   : QRect(0, 0, shownWidth, shownHeight);
        if (int(shownHeader[0].width) != view.width() || int(shownHeader[0].height) != view.height() || int(shownHeader[1].width) != view.width()
            || int(shownHeader[1].height) != view.height() || warpHeader[0].width != crop.width()
            || warpHeader[0].height != crop.height() || shownHeader[0].type != warpHeader[0].type) {
            report.notes << QStringLiteral("source %1: the shown eyes or the crop are not of the burst's sizes and format").arg(e.source);
            continue;
        }
        const bool resampled = e.value("scaled") > 0.5;
        QRect compared;
        if (resampled) {
            const auto [x0, x1] = footprintInside(fullWidth, shownWidth, crop.x(), crop.width());
            const auto [y0, y1] = footprintInside(fullHeight, shownHeight, crop.y(), crop.height());
            compared = QRect(QPoint(x0, y0), QPoint(x1, y1));
        } else {
            compared = crop; // the shown eye is the warp's own
        }
        compared = compared.intersected(view);
        if (compared.isEmpty()) {
            report.notes << QStringLiteral("source %1: no shown pixel reads the crop alone").arg(e.source);
            continue;
        }
        bool ran = true;
        for (int eye = 0; eye < 2 && ran; ++eye) {
            QByteArray replayed;
            if (resampled) {
                WarpRunner::ResampleInput in;
                in.width = fullWidth;
                in.height = fullHeight;
                in.half = half;
                in.pixels = QByteArray(qsizetype(size_t(fullWidth) * fullHeight * bytesPerPixel), '\0');
                for (int y = 0; y < crop.height(); ++y) {
                    std::memcpy(in.pixels.data() + (size_t(crop.y() + y) * fullWidth + crop.x()) * bytesPerPixel,
                                warp[eye].constData() + size_t(y) * crop.width() * bytesPerPixel, size_t(crop.width()) * bytesPerPixel);
                }
                in.shownWidth = shownWidth;
                in.shownHeight = shownHeight;
                in.encoding = uint32_t(e.value("encoding"));
                in.mode = uint32_t(e.value("scaleMode"));
                in.edges = uint32_t(e.value("edges"));
                in.sharpen = float(e.value("sharpen"));
                ran = runner.resample(in, replayed);
                if (!ran) {
                    report.notes << QStringLiteral("source %1: the resample did not run").arg(e.source);
                    break;
                }
            }
            for (int y = compared.top(); y <= compared.bottom(); ++y) {
                for (int x = compared.left(); x <= compared.right(); ++x) {
                    for (int ch = 0; ch < 4; ++ch) {
                        const size_t li = (size_t(y - view.y()) * view.width() + (x - view.x())) * 4 + ch;
                        const QByteArray &otherBytes = resampled ? replayed : warp[eye];
                        const size_t oi = resampled ? (size_t(y) * shownWidth + x) * 4 + ch : (size_t(y - crop.y()) * crop.width() + x - crop.x()) * 4 + ch;
                        const double difference = std::abs(colourAt(otherBytes, oi, half) - colourAt(shown[eye], li, half));
                        ++report.colours;
                        const bool same = half ? reinterpret_cast<const uint16_t *>(otherBytes.constData())[oi]
                                == reinterpret_cast<const uint16_t *>(shown[eye].constData())[li]
                                               : otherBytes[qsizetype(oi)] == shown[eye][qsizetype(li)];
                        report.coloursExact += same ? 1 : 0;
                        report.coloursOver += withinOneStep(otherBytes, oi, shown[eye], li, half) ? 0 : 1;
                        report.largestColourDifference = std::max(report.largestColourDifference, difference);
                    }
                }
            }
        }
        if (!ran) {
            continue;
        }
        ++report.replayed;
        report.resampled += resampled ? 1 : 0;
        report.shownCompared[0] = compared.x();
        report.shownCompared[1] = compared.y();
        report.shownCompared[2] = compared.width();
        report.shownCompared[3] = compared.height();
    }
    return report;
}

Composition checkComposition(const Recording &recording, StreamId stream)
{
    Composition report;
    // Each frame's layers of the window, in the order recorded (the order they went out).
    std::map<int64_t, std::vector<const Event *>> frames;
    for (const Event &e : recording.events()) {
        if (!(e.stream == stream)) {
            continue;
        }
        if (e.stage == "layer") {
            frames[int64_t(e.value("frame"))].push_back(&e);
        } else if (e.stage == "runtime-shot") {
            ++report.runtimeShots;
            if (e.value("taken") > 0.5) {
                ++report.runtimeShotsTaken;
                report.runtimeShotFiles << QStringLiteral("runtime-%1.png").arg(qulonglong(e.value("frame")));
            }
        }
    }
    const auto sameValue = [](const Event *a, const Event *b, const char *name) {
        return a->value(name) == b->value(name);
    };
    for (const auto &[frame, layers] : frames) {
        ++report.frames;
        const Event *video[2] = {nullptr, nullptr};
        size_t videoOrder = 0;
        for (const Event *l : layers) {
            if (l->value("converted") > 0.5) {
                const int eye = int(l->value("eye"));
                if (eye == 0 || eye == 1) {
                    video[eye] = l;
                    videoOrder = std::max(videoOrder, size_t(l->value("order")));
                }
            }
        }
        if (video[0] && video[1]) {
            ++report.videoPairs;
            bool alike = true;
            for (const char *name : {"kind", "x", "y", "z", "qx", "qy", "qz", "qw", "a", "b", "c", "rectX", "rectY", "rectWidth", "rectHeight"}) {
                alike = alike && sameValue(video[0], video[1], name);
            }
            report.videoEyesUnlike += alike ? 0 : 1;
        } else if (video[0] || video[1]) {
            ++report.videoOneEye;
        }
        const Event *reference = video[0] ? video[0] : video[1];
        for (const Event *l : layers) {
            if (l->value("converted") > 0.5) {
                continue;
            }
            ++report.others[uint64_t(l->value("surface"))];
            report.othersOneEye += int(l->value("eye")) == 2 ? 0 : 1;
            if (!reference) {
                continue;
            }
            report.othersUnder += size_t(l->value("order")) < videoOrder ? 1 : 0;
            bool inPlane;
            if (reference->value("kind") == 0.0 && l->value("kind") == 0.0) {
                // The same orientation, and its centre's distance from the video's plane under a micrometre.
                const double qx = reference->value("qx"), qy = reference->value("qy"), qz = reference->value("qz"), qw = reference->value("qw");
                const double nx = 2.0 * (qx * qz + qw * qy), ny = 2.0 * (qy * qz - qw * qx), nz = 1.0 - 2.0 * (qx * qx + qy * qy); // its +Z
                const double distance = (l->value("x") - reference->value("x")) * nx + (l->value("y") - reference->value("y")) * ny
                    + (l->value("z") - reference->value("z")) * nz;
                inPlane = sameValue(l, reference, "qx") && sameValue(l, reference, "qy") && sameValue(l, reference, "qz") && sameValue(l, reference, "qw")
                    && std::abs(distance) < 1e-6;
            } else {
                inPlane = l->value("kind") == reference->value("kind") && sameValue(l, reference, "a"); // the same cylinder's radius
            }
            report.othersOffPlane += inPlane ? 0 : 1;
        }
    }
    if (report.frames == 0) {
        report.notes << QStringLiteral("no layers recorded (the recording's data window records them)");
    }
    return report;
}

StrictResult validate(const Recording &recording, const StrictRequest &r, WarpRunner *runner)
{
    StrictResult out;
    bool ok = true;
    const auto pass = [&](const char *name, const QString &detail) {
        out.lines << QStringLiteral("PASS %1: %2").arg(QLatin1String(name), detail);
    };
    const auto fail = [&](const char *name, const QString &detail) {
        out.lines << QStringLiteral("FAIL %1: %2").arg(QLatin1String(name), detail);
        ok = false;
    };
    // The writer lost nothing and the events file is whole.
    const QJsonObject &summary = recording.summary();
    if (summary.isEmpty()) {
        fail("writer", QStringLiteral("no summary.json: the recording did not end"));
    } else {
        const qint64 lost = summary.value(QStringLiteral("droppedEvents")).toInteger() + summary.value(QStringLiteral("droppedData")).toInteger()
            + summary.value(QStringLiteral("writeErrors")).toInteger();
        if (lost > 0) {
            fail("writer", QStringLiteral("%1 events, data or writes lost").arg(lost));
        } else {
            pass("writer", QStringLiteral("nothing lost"));
        }
    }
    if (recording.malformed() > 0) {
        fail("events", QStringLiteral("%1 lines of events.csv unreadable").arg(recording.malformed()));
    }
    // The stream, and every source of the interval copied.
    std::set<uint64_t> copied;
    std::vector<const Event *> bursts;
    size_t streamEvents = 0;
    for (const Event &e : recording.events()) {
        if (!(e.stream == r.stream)) {
            continue;
        }
        ++streamEvents;
        if (e.stage == "copy" || e.stage == "reshow") {
            copied.insert(e.source);
        } else if (e.stage == "burst" && e.source >= r.from && e.source <= r.to) {
            bursts.push_back(&e);
        }
    }
    if (streamEvents == 0) {
        fail("stream", QStringLiteral("no events for stream %1-%2").arg(r.stream.window).arg(r.stream.generation));
    }
    if (r.to < r.from || r.from == 0) {
        fail("interval", QStringLiteral("no source interval given"));
    } else {
        uint64_t missing = 0, first = 0;
        for (uint64_t id = r.from; id <= r.to; ++id) {
            if (!copied.count(id)) {
                first = missing++ == 0 ? id : first;
            }
        }
        if (missing > 0) {
            fail("interval", QStringLiteral("%1 of %2 sources never copied (first %3)").arg(missing).arg(r.to - r.from + 1).arg(first));
        } else {
            pass("interval", QStringLiteral("sources %1..%2 all copied").arg(r.from).arg(r.to));
        }
    }
    // No recorded value non-finite (float grids of the interval).
    {
        uint64_t grids = 0, bad = 0;
        for (uint64_t id = r.from; id <= r.to && r.to >= r.from && r.from > 0; ++id) {
            for (const char *name : {"depth", "followed", "shaped", "shift", "shift-gpu"}) {
                Recorder::GridHeader h;
                QByteArray values;
                if (!recording.grid(r.stream, id, name, h, values) || h.type != Recorder::GridType::F32) {
                    continue;
                }
                ++grids;
                const float *v = reinterpret_cast<const float *>(values.constData());
                for (qsizetype i = 0; i < values.size() / qsizetype(sizeof(float)); ++i) {
                    bad += std::isfinite(v[i]) ? 0 : 1;
                }
            }
        }
        if (bad > 0) {
            fail("finite", QStringLiteral("%1 non-finite values in %2 grids").arg(bad).arg(grids));
        } else {
            pass("finite", QStringLiteral("%1 grids").arg(grids));
        }
    }
    // Both eyes wherever one is.
    for (const Event *e : bursts) {
        int present[4] = {};
        const char *names[5][2] = {{"left-warp", "right-warp"},
                                   {"left-decisions", "right-decisions"},
                                   {"left-shown", "right-shown"},
                                   {"picture", "shift-gpu"},
                                   {"left-shown-crop", "right-shown-crop"}};
        int present5 = 0;
        bool whole = true;
        for (int k = 0; k < 5; ++k) {
            int &count = k < 4 ? present[k] : present5;
            for (int eye = 0; eye < 2; ++eye) {
                Recorder::GridHeader h;
                QByteArray v;
                count += recording.grid(r.stream, e->source, names[k][eye], h, v) ? 1 : 0;
            }
            // (The warp's decisions exist only for the forward warp's recordings, the shown eyes every so many pairs:
            // either both eyes or neither.)
            whole = whole && (k == 1 || k == 2 || k == 4 ? count != 1 : count == 2);
        }
        if (!whole) {
            fail("stereo", QStringLiteral("source %1: a burst part or one eye missing").arg(e->source));
        }
    }
    if (r.shiftGpu) {
        uint64_t compared = 0;
        bool good = true;
        for (const Event *e : bursts) {
            const uint64_t depthId = uint64_t(e->value("depth", 0.0));
            Recorder::GridHeader gh, ch;
            QByteArray gv, cv;
            if (!recording.grid(r.stream, e->source, "shift-gpu", gh, gv) || !recording.grid(r.stream, depthId, "shift", ch, cv)) {
                fail("shift-gpu", QStringLiteral("source %1: the card's shift or the CPU's shift of depth %2 not recorded").arg(e->source).arg(depthId));
                good = false;
                continue;
            }
            if (gh.width != ch.width || gh.height != ch.height || gv != cv) {
                fail("shift-gpu", QStringLiteral("source %1: the card read another shift than the CPU made for depth %2").arg(e->source).arg(depthId));
                good = false;
                continue;
            }
            ++compared;
        }
        if (compared == 0 && good) {
            fail("shift-gpu", QStringLiteral("no burst in the interval to compare"));
        } else if (good) {
            pass("shift-gpu", QStringLiteral("%1 shifts the card read equal the CPU's").arg(compared));
        }
    }
    if (r.depth) {
        const DepthReplay d = replayDepthStages(recording, r.stream);
        if (d.pictures == 0) {
            fail("depth", QStringLiteral("nothing replayed: %1").arg(d.notes.join(QLatin1String("; "))));
        } else if (d.firstSource > r.from || d.lastSource < r.to) {
            fail("depth", QStringLiteral("replayed %1..%2, not the whole interval: %3").arg(d.firstSource).arg(d.lastSource).arg(d.notes.join(QLatin1String("; "))));
        } else if (d.followed.exact != d.pictures || d.shaped.exact != d.pictures || d.shift.exact != d.pictures || d.film.exact != d.film.pictures) {
            fail("depth", QStringLiteral("not bit for bit: followed %1, shaped %2, shift %3 of %4; film box %5 of %6")
                              .arg(d.followed.exact).arg(d.shaped.exact).arg(d.shift.exact).arg(d.pictures).arg(d.film.exact).arg(d.film.pictures));
        } else {
            pass("depth", QStringLiteral("%1 pictures bit for bit (%2..%3)").arg(d.pictures).arg(d.firstSource).arg(d.lastSource));
        }
    }
    const bool device = runner && runner->ready();
    if ((r.warp || r.resample) && !device) {
        fail("device", QStringLiteral("no Vulkan device: the warp and the resample not replayed"));
    }
    if (r.warp && device) {
        const WarpReplay w = replayWarp(recording, r.stream, *runner, r.from, r.to);
        const bool colours = r.referenceDevice ? w.coloursExact == w.colours : w.coloursOver == 0;
        if (w.bursts == 0 || w.colours == 0) {
            fail("warp", QStringLiteral("no burst in the interval compared"));
        } else if (w.replayed != w.bursts || !w.notes.isEmpty()) {
            fail("warp", QStringLiteral("%1 of %2 bursts replayed: %3").arg(w.replayed).arg(w.bursts).arg(w.notes.join(QLatin1String("; "))));
        } else if (w.decisionsDiffering > 0 || !colours) {
            fail("warp", QStringLiteral("decisions differing %1 of %2; colours exact %3, over one step %4, of %5")
                             .arg(w.decisionsDiffering).arg(w.decisions).arg(w.coloursExact).arg(w.coloursOver).arg(w.colours));
        } else {
            pass("warp", QStringLiteral("%1 bursts, %2 decisions and %3 colour values match (%4)").arg(w.bursts).arg(w.decisions).arg(w.colours)
                             .arg(r.referenceDevice ? QStringLiteral("bit for bit") : QStringLiteral("within one step")));
        }
    }
    if (r.resample && device) {
        const ResampleReplay m = replayResample(recording, r.stream, *runner, r.from, r.to);
        const bool colours = r.referenceDevice ? m.coloursExact == m.colours : m.coloursOver == 0;
        if (m.bursts == 0 || m.colours == 0) {
            fail("resample", QStringLiteral("no shown eyes in the interval compared"));
        } else if (m.replayed != m.bursts || !m.notes.isEmpty()) {
            fail("resample", QStringLiteral("%1 of %2 replayed: %3").arg(m.replayed).arg(m.bursts).arg(m.notes.join(QLatin1String("; "))));
        } else if (!colours) {
            fail("resample", QStringLiteral("colours exact %1, over one step %2, of %3").arg(m.coloursExact).arg(m.coloursOver).arg(m.colours));
        } else {
            pass("resample", QStringLiteral("%1 pairs of shown eyes, %2 colour values match").arg(m.bursts).arg(m.colours));
        }
    }
    if (r.layers) {
        const Composition c = checkComposition(recording, r.stream);
        if (c.frames == 0) {
            fail("layers", QStringLiteral("no layers recorded"));
        } else if (c.videoOneEye > 0 || c.videoEyesUnlike > 0) {
            fail("layers", QStringLiteral("%1 frames with one eye's video, %2 with the eyes unlike").arg(c.videoOneEye).arg(c.videoEyesUnlike));
        } else {
            pass("layers", QStringLiteral("%1 frames, both eyes' video in each").arg(c.frames));
        }
    }
    out.ok = ok;
    return out;
}

} // namespace RiftHome::Video3dReplay

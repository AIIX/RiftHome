// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// Measures the 3D video pipeline against known truth, independently of how it works: synthetic scenes (known depth,
// motion and regions) through its own stages and real shaders, measured along the true correspondences.
// Usage: rift-video3d-metrics depths <recording folder>   (a recording's raw depths: the current path and the aligned)
//        [RIFT_HOME_REPLAY_DEVICE=<part of a name>] rift-video3d-metrics synthetic <scene|all> [--size WxH] [--depth WxH]
//        [--shown WxH] [--pictures N] [--strength low|medium|high] [--rounder 0|1]
// Scenes: stripes noise square lines offset caption cut approach. --range-follow: Parallax::rangeFollow (default 0.2). --align 1: Parallax::alignDepth.
#include "Sequence.hpp"
#include "video3d/Stereo3d.hpp"
#include "Replay.hpp"
#include "WarpRunner.hpp"
#include "video3d/Video3d.hpp"

#include <QCoreApplication>
#include <QString>

#include <algorithm>
#include <cstdio>
#include <QRect>
#include <cstring>

using namespace RiftHome;
using namespace RiftHome::Video3dMetrics;

namespace
{

bool size(const char *text, int &w, int &h)
{
    return std::sscanf(text, "%dx%d", &w, &h) == 2 && w > 0 && h > 0;
}

void printSpreads(const char *title, const RegionSpreads &r)
{
    static const char *names[RegionSpreads::kRegions] = {"still", "moving", "boundary", "caption", "thin line", "exposed", "after cut"};
    std::printf("  %s\n", title);
    for (int k = 0; k < RegionSpreads::kRegions; ++k) {
        if (r.total[k] == 0) {
            continue;
        }
        const Spread &s = r.region[k];
        std::printf("    %-10s p50 %7.3f  p95 %7.3f  p99 %7.3f  max %7.3f  (measured %zu of %zu)\n", names[k], s.p50, s.p95, s.p99, s.max, r.covered[k],
                    r.total[k]);
    }
}

} // namespace

namespace
{
//! A recording's raw depths (the model's own output, as recorded) through Parallax with the recorded settings, the
//! current path and the aligned one side by side: each picture's fit (its agreement, scale and offset), new shots, and
//! the median change of the shift from the picture before (thousandths of the width).
int depthsMode(const char *folder)
{
    Video3dReplay::Recording recording;
    QString error;
    if (!recording.open(QString::fromLocal8Bit(folder), &error)) {
        std::fprintf(stderr, "%s\n", qPrintable(error));
        return 2;
    }
    for (const Video3dReplay::StreamId stream : recording.streams()) {
        Video3d::Parallax paths[2];
        Video3d::Parallax::Stages stages[2];
        paths[1].alignDepth = true;
        std::vector<float> previous[2];
        std::vector<double> change[2], agreeing, scales, offsets;
        int pictures = 0, shots = 0;
        uint64_t last = 0;
        for (const Video3dReplay::Event &e : recording.events()) {
            if (!(e.stream == stream) || e.stage != "shift-params") {
                continue;
            }
            Video3d::Recorder::GridHeader h;
            QByteArray values;
            if (!recording.grid(stream, e.source, "depth", h, values) || h.type != Video3d::Recorder::GridType::F32) {
                continue;
            }
            if (last != 0 && e.source != last + 1) {
                std::printf("  stream %d-%u: a gap after source %llu\n", stream.window, stream.generation, (unsigned long long)last);
            }
            last = e.source;
            std::vector<float> depth(size_t(h.width) * h.height);
            std::memcpy(depth.data(), values.constData(), depth.size() * sizeof(float));
            if (e.value("distance", 0.0) > 0.5) {
                for (float &d : depth) {
                    d = 1.0f / std::max(d, 1e-6f);
                }
            }
            for (int k = 0; k < 2; ++k) {
                Video3d::Parallax &p = paths[k];
                p.strength = float(e.value("strength", 0.03));
                p.rounder = e.value("rounder", 1.0) > 0.5;
                p.convergence = float(e.value("convergence", 1.0));
                p.flickerFollow = float(e.value("flickerFollow", 0.5));
                p.rangeFollow = float(e.value("rangeFollow", 0.2));
                p.region = QRect(int(e.value("boxX", 0.0)), int(e.value("boxY", 0.0)), int(e.value("boxWidth", 0.0)), int(e.value("boxHeight", 0.0)));
                p.stages = &stages[k];
                std::vector<float> shift;
                p.rightShift(depth, QSize(int(h.width), int(h.height)), shift);
                if (previous[k].size() == shift.size()) {
                    std::vector<double> d(shift.size());
                    for (size_t i = 0; i < shift.size(); ++i) {
                        d[i] = std::abs(double(shift[i]) - double(previous[k][i])) * 1000.0;
                    }
                    change[k].push_back(spreadOf(std::move(d)).p50);
                }
                previous[k] = std::move(shift);
            }
            ++pictures;
            shots += stages[1].shotStarted ? 1 : 0;
            if (!stages[1].shotStarted) {
                agreeing.push_back(stages[1].alignAgreeing);
                scales.push_back(stages[1].alignScale);
                offsets.push_back(stages[1].alignOffset);
            }
        }
        if (pictures == 0) {
            continue;
        }
        const Spread a = spreadOf(agreeing), sc = spreadOf(scales), of = spreadOf(offsets), c0 = spreadOf(change[0]), c1 = spreadOf(change[1]);
        std::printf("stream %d-%u: %d pictures (to %llu), new shots %d\n", stream.window, stream.generation, pictures, (unsigned long long)last, shots);
        std::printf("  aligned fit: agreeing p05 %.2f p50 %.2f; scale p05 %.4f p50 %.4f p95 %.4f; offset p05 %.4f p50 %.4f p95 %.4f\n", a.p05, a.p50,
                    sc.p05, sc.p50, sc.p95, of.p05, of.p50, of.p95);
        std::printf("  median shift change a picture (thousandths of the width): current path p50 %.3f p95 %.3f max %.3f; aligned p50 %.3f p95 "
                    "%.3f max %.3f\n", c0.p50, c0.p95, c0.max, c1.p50, c1.p95, c1.max);
    }
    return 0;
}
} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc == 3 && std::strcmp(argv[1], "depths") == 0) {
        return depthsMode(argv[2]);
    }
    if (argc < 3 || std::strcmp(argv[1], "synthetic") != 0) {
        std::fprintf(stderr, "usage: %s synthetic <scene|all> [--size WxH] [--depth WxH] [--shown WxH] [--pictures N] [--strength low|medium|high] "
                             "[--rounder 0|1]\n", argv[0]);
        return 2;
    }
    SequenceSettings settings;
    QString strength = QStringLiteral("high");
    for (int i = 3; i + 1 < argc; i += 2) {
        const char *option = argv[i], *value = argv[i + 1];
        const bool ok = (!std::strcmp(option, "--size") && size(value, settings.width, settings.height))
            || (!std::strcmp(option, "--depth") && size(value, settings.depthWidth, settings.depthHeight))
            || (!std::strcmp(option, "--shown") && size(value, settings.shownWidth, settings.shownHeight))
            || (!std::strcmp(option, "--pictures") && (settings.pictures = std::atoi(value)) > 1)
            || (!std::strcmp(option, "--strength") && !(strength = QString::fromLatin1(value)).isEmpty())
            || (!std::strcmp(option, "--rounder") && ((settings.rounder = std::atoi(value) != 0), true))
            || (!std::strcmp(option, "--relax-thin") && ((settings.relaxThin = std::atoi(value)), settings.relaxThin >= 0))
            || (!std::strcmp(option, "--smoothing") && ((settings.smoothing = std::atoi(value)), settings.smoothing >= 0))
            || (!std::strcmp(option, "--align") && ((settings.alignDepth = std::atoi(value) != 0), true))
            || (!std::strcmp(option, "--range-follow") && ((settings.rangeFollow = float(std::atof(value))), settings.rangeFollow > 0.0f));
        if (!ok) {
            std::fprintf(stderr, "bad option %s %s\n", option, value);
            return 2;
        }
    }
    settings.strength = Video3d::depthStrength(strength);
    std::vector<Scene> scenes;
    if (!std::strcmp(argv[2], "all")) {
        scenes = {Scene::Stripes, Scene::Noise, Scene::MovingSquare, Scene::ThinLines, Scene::UniformOffset, Scene::Caption, Scene::Cut, Scene::Approach};
    } else {
        Scene scene;
        if (!sceneFromName(argv[2], scene)) {
            std::fprintf(stderr, "no scene %s\n", argv[2]);
            return 2;
        }
        scenes = {scene};
    }
    Video3dReplay::WarpRunner runner;
    if (!runner.ready()) {
        std::fprintf(stderr, "no Vulkan device: nothing measured\n");
        return 1;
    }
    std::printf("on %s: picture %dx%d, depth %dx%d, shown %dx%d, %d pictures, strength %s (%.4f), rounder %s, range follow %.2f, align %s\n", qPrintable(runner.deviceName()),
                settings.width, settings.height, settings.depthWidth, settings.depthHeight, settings.shownWidth > 0 ? settings.shownWidth : settings.width,
                settings.shownHeight > 0 ? settings.shownHeight : settings.height, settings.pictures, qPrintable(strength), settings.strength,
                settings.rounder ? "on" : "off", settings.rangeFollow, settings.alignDepth ? "on" : "off");
    bool all = true;
    for (Scene scene : scenes) {
        const SequenceReport r = runSequence(scene, settings, runner);
        std::printf("\nscene %s\n", qPrintable(r.scene));
        for (const QString &note : r.notes) {
            std::printf("  %s\n", qPrintable(note));
        }
        if (!r.ran) {
            all = false;
            continue;
        }
        if (!r.separation.empty()) {
            const auto [mn, mx] = std::minmax_element(r.separation.begin(), r.separation.end());
            std::printf("  depth kept (nearest minus farthest surface's mean shift, picture px): first %.2f, last %.2f, min %.2f, max %.2f\n",
                        r.separation.front(), r.separation.back(), *mn, *mx);
        }
        printSpreads("shift's change along the truth, picture pixels:", r.shiftResidual);
        printSpreads("left eye's displacement change along the truth, shown pixels:", r.eyeChange[0]);
        printSpreads("right eye's displacement change along the truth, shown pixels:", r.eyeChange[1]);
        for (int eye = 0; eye < 2; ++eye) {
            const LineMeasures &l = r.lines[eye];
            if (l.crossings > 0) {
                std::printf("  %s eye's lines: %zu crossings, doubled %zu, lost %zu; change p50 %.3f p95 %.3f p99 %.3f max %.3f; straightness p50 %.3f "
                            "p95 %.3f; contrast kept p50 %.2f p5 %.2f\n",
                            eye == 0 ? "left" : "right", l.crossings, l.doubled, l.lost, l.change.p50, l.change.p95, l.change.p99, l.change.max,
                            l.straightness.p50, l.straightness.p95, l.contrast.p50, l.contrast.p05);
            }
            std::printf("  %s eye's pixels: landed %.2f %%, stretched %.2f %%, from the band %.2f %%, none %.2f %%\n", eye == 0 ? "left" : "right",
                        100.0 * r.fill[eye][0], 100.0 * r.fill[eye][1], 100.0 * r.fill[eye][2], 100.0 * r.fill[eye][3]);
        }
    }
    return all ? 0 : 1;
}

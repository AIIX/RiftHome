// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
//
// Replays a 3D video recording (RIFT_HOME_VIDEO3D_RECORD) and compares each stage with what was recorded live: every
// stream's sources accounted for, the depth stages from the recorded states (bit for bit), FilmArea's boxes, and the
// warp on each recorded burst on this machine's first Vulkan device (decisions exactly, colours to the declared
// tolerance), the resample to the shown size on the bursts' whole shown eyes, and the window's layers as they went out
// (both eyes' video, the other surfaces over it, the runtime's own pictures). Exit status 0 only when every stage
// matched and the GPU stages ran (no Vulkan device: 1, nothing replayed counts).
// Usage: [RIFT_HOME_REPLAY_DEVICE=<part of a name>] rift-video3d-replay <recording folder>   (inspection)
//        rift-video3d-replay --strict --stream <window>-<generation> --sources <first>-<last>
//            --require depth,shift-gpu,warp,resample,layers [--other-device] <recording folder>   (acceptance)
// Inspection fails when nothing at all was compared; acceptance needs --strict: every required stage compared on at
// least one sample over the whole interval, nothing lost, missing or different (Video3dReplay::validate).
#include "Replay.hpp"
#include "WarpRunner.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QImage>

#include <cstdio>

using namespace RiftHome::Video3dReplay;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.size() >= 2 && args[1] == QLatin1String("--strict")) {
        StrictRequest request;
        QString folder;
        bool good = true;
        for (int i = 2; i < args.size(); ++i) {
            const QString &a = args[i];
            const QString value = i + 1 < args.size() ? args[i + 1] : QString();
            if (a == QLatin1String("--stream")) {
                const QStringList p = value.split(QLatin1Char('-'));
                good = good && p.size() == 2;
                request.stream = {p.value(0).toInt(), p.value(1).toUInt()};
                ++i;
            } else if (a == QLatin1String("--sources")) {
                const QStringList p = value.split(QLatin1Char('-'));
                good = good && p.size() == 2;
                request.from = p.value(0).toULongLong();
                request.to = p.value(1).toULongLong();
                ++i;
            } else if (a == QLatin1String("--require")) {
                for (const QString &stage : value.split(QLatin1Char(','))) {
                    request.depth |= stage == QLatin1String("depth");
                    request.shiftGpu |= stage == QLatin1String("shift-gpu");
                    request.warp |= stage == QLatin1String("warp");
                    request.resample |= stage == QLatin1String("resample");
                    request.layers |= stage == QLatin1String("layers");
                    good = good && QStringList{"depth", "shift-gpu", "warp", "resample", "layers"}.contains(stage);
                }
                ++i;
            } else if (a == QLatin1String("--other-device")) {
                request.referenceDevice = false;
            } else {
                folder = a;
            }
        }
        Recording recording;
        QString error;
        if (!good || folder.isEmpty() || !recording.open(folder, &error)) {
            std::fprintf(stderr, "%s\n", error.isEmpty() ? "bad arguments (see the usage at the top of main.cpp)" : qPrintable(error));
            return 2;
        }
        WarpRunner strictRunner;
        const StrictResult result = validate(recording, request, &strictRunner);
        std::printf("strict validation of %s, stream %d-%u, sources %llu..%llu, on %s\n", qPrintable(folder), request.stream.window,
                    request.stream.generation, (unsigned long long)request.from, (unsigned long long)request.to,
                    strictRunner.ready() ? qPrintable(strictRunner.deviceName()) : "no Vulkan device");
        for (const QString &line : result.lines) {
            std::printf("  %s\n", qPrintable(line));
        }
        std::printf("%s\n", result.ok ? "ACCEPTED" : "REJECTED");
        return result.ok ? 0 : 1;
    }
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s <recording folder> | --strict ... (see main.cpp)\n", argv[0]);
        return 2;
    }
    Recording recording;
    QString error;
    if (!recording.open(QString::fromLocal8Bit(argv[1]), &error)) {
        std::fprintf(stderr, "%s\n", qPrintable(error));
        return 2;
    }
    WarpRunner runner;
    uint64_t compared = 0; // anything at all compared (inspection fails on nothing)
    std::printf("recording %s: %zu events; warp replays on %s\n", argv[1], recording.events().size(),
                runner.ready() ? qPrintable(runner.deviceName()) : "no Vulkan device (none replayed)");
    bool allExact = true;
    for (const StreamId stream : recording.streams()) {
        std::printf("\nstream %d-%u\n", stream.window, stream.generation);
        const Integrity integrity = checkIntegrity(recording, stream);
        std::printf("  sources %llu (%llu..%llu), ids missing %llu: eyes made %llu, skipped %llu, dropped %llu, no depth %llu, unexplained %llu\n",
                    (unsigned long long)integrity.sources, (unsigned long long)integrity.firstSource, (unsigned long long)integrity.lastSource,
                    (unsigned long long)integrity.missingIds, (unsigned long long)integrity.withEyes, (unsigned long long)integrity.skipped,
                    (unsigned long long)integrity.dropped, (unsigned long long)integrity.withoutDepth, (unsigned long long)integrity.unexplained);
        for (const QString &note : integrity.notes) {
            std::printf("    %s\n", qPrintable(note));
        }
        const DepthReplay depth = replayDepthStages(recording, stream);
        const auto stage = [](const char *name, const StageMatch &m) {
            std::printf("  %-9s %d of %d exact%s\n", name, m.exact, m.pictures,
                        m.exact == m.pictures ? "" : qPrintable(QStringLiteral(" (largest difference %1)").arg(m.largestDifference)));
        };
        std::printf("  depth stages replayed: %d pictures (%llu..%llu)\n", depth.pictures, (unsigned long long)depth.firstSource,
                    (unsigned long long)depth.lastSource);
        stage("followed", depth.followed);
        stage("shaped", depth.shaped);
        stage("shift", depth.shift);
        stage("film box", depth.film);
        for (const QString &note : depth.notes) {
            std::printf("    %s\n", qPrintable(note));
        }
        compared += uint64_t(depth.pictures);
        allExact = allExact && depth.followed.exact == depth.followed.pictures && depth.shaped.exact == depth.shaped.pictures
            && depth.shift.exact == depth.shift.pictures && depth.film.exact == depth.film.pictures;
        if (runner.ready()) {
            const WarpReplay warp = replayWarp(recording, stream, runner);
            std::printf("  warp: %d of %d bursts replayed; decisions differing %llu of %llu; colours exact %llu of %llu, over the tolerance %llu "
                        "(largest difference %g)\n",
                        warp.replayed, warp.bursts, (unsigned long long)warp.decisionsDiffering, (unsigned long long)warp.decisions,
                        (unsigned long long)warp.coloursExact, (unsigned long long)warp.colours, (unsigned long long)warp.coloursOver,
                        warp.largestColourDifference);
            std::printf("    differing: shift %llu, enlargement %llu, weight %llu, landing %llu | kind %llu, winner %llu, nearness %llu, sampled %llu; "
                        "largest column difference %g\n",
                        (unsigned long long)warp.differing[0], (unsigned long long)warp.differing[1], (unsigned long long)warp.differing[2],
                        (unsigned long long)warp.differing[3], (unsigned long long)warp.differing[4], (unsigned long long)warp.differing[5],
                        (unsigned long long)warp.differing[6], (unsigned long long)warp.differing[7], warp.largestColumnDifference);
            for (const QString &note : warp.notes) {
                std::printf("    %s\n", qPrintable(note));
            }
            const ResampleReplay resample = replayResample(recording, stream, runner);
            std::printf("  resample: %d of %d bursts with the shown eyes replayed (%d through the resample, shown pixels %d,%d %dx%d); colours "
                        "exact %llu of %llu, over the tolerance %llu (largest difference %g)\n",
                        resample.replayed, resample.bursts, resample.resampled, resample.shownCompared[0], resample.shownCompared[1],
                        resample.shownCompared[2], resample.shownCompared[3], (unsigned long long)resample.coloursExact,
                        (unsigned long long)resample.colours, (unsigned long long)resample.coloursOver, resample.largestColourDifference);
            for (const QString &note : resample.notes) {
                std::printf("    %s\n", qPrintable(note));
            }
            compared += warp.colours + resample.colours;
            allExact = allExact && warp.replayed == warp.bursts && warp.decisionsDiffering == 0 && warp.coloursOver == 0
                && resample.replayed == resample.bursts && resample.coloursOver == 0;
        }
        const Composition composition = checkComposition(recording, stream);
        std::printf("  layers: %d frames; video in both eyes %d, one eye %d, eyes unlike %d; other surfaces %zu (under the video %d, off its "
                    "plane %d, one eye %d)\n",
                    composition.frames, composition.videoPairs, composition.videoOneEye, composition.videoEyesUnlike, composition.others.size(),
                    composition.othersUnder, composition.othersOffPlane, composition.othersOneEye);
        for (const auto &[surface, frames] : composition.others) {
            std::printf("    surface %llu in %d frames\n", (unsigned long long)surface, frames);
        }
        for (const QString &note : composition.notes) {
            std::printf("    %s\n", qPrintable(note));
        }
        // The runtime's pictures: black where nothing was composed (the headset not worn).
        std::printf("  runtime pictures: %d asked for, %d taken\n", composition.runtimeShots, composition.runtimeShotsTaken);
        for (const QString &file : composition.runtimeShotFiles) {
            const QImage shot(QDir(QString::fromLocal8Bit(argv[1])).filePath(file));
            int lit = 0;
            for (int y = 0; y < shot.height(); ++y) {
                for (int x = 0; x < shot.width(); ++x) {
                    lit += (shot.pixel(x, y) & 0xffffff) != 0 ? 1 : 0;
                }
            }
            std::printf("    %s: %s\n", qPrintable(file),
                        shot.isNull() ? "missing"
                                      : qPrintable(QStringLiteral("%1 x %2, %3 % of its pixels not black")
                                                       .arg(shot.width())
                                                       .arg(shot.height())
                                                       .arg(100.0 * lit / std::max(1, shot.width() * shot.height()), 0, 'f', 1)));
        }
    }
    if (!runner.ready()) {
        std::printf("\nno Vulkan device: the warp and the resample not replayed\n");
        return 1;
    }
    if (compared == 0) {
        std::printf("\nnothing compared\n");
        return 1;
    }
    std::printf("\ninspection only: acceptance needs --strict with the stream, the interval and the required stages\n");
    return allExact ? 0 : 1;
}

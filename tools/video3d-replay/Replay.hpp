// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "video3d/Recorder.hpp"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cmath>
#include <cstdint>
#include <map>
#include <vector>

namespace RiftHome::Video3dReplay
{

class WarpRunner;
using Video3d::StreamId;

//! One line of a recording's events.csv.
struct Event {
    int64_t ns = 0;
    QByteArray stage;
    StreamId stream;
    uint64_t source = 0;
    QHash<QByteArray, double> values;
    double value(const char *name, double otherwise = std::nan("")) const
    {
        return values.value(QByteArray(name), otherwise);
    }
};

//! A recording made with RIFT_HOME_VIDEO3D_RECORD (Video3d::Recorder), read back.
class Recording
{
public:
    bool open(const QString &directory, QString *error);
    const std::vector<Event> &events() const
    {
        return m_events;
    }
    const QJsonObject &manifest() const
    {
        return m_manifest;
    }
    //! The writer's summary (summary.json: events, data, what it dropped, write errors); empty: none written.
    const QJsonObject &summary() const
    {
        return m_summary;
    }
    //! events.csv lines that could not be read (a truncated or damaged file).
    int malformed() const
    {
        return m_malformed;
    }
    //! The streams that have events, in order of their first.
    std::vector<StreamId> streams() const;
    //! A data file's bytes (empty: not recorded).
    QByteArray data(StreamId stream, uint64_t source, const char *name) const;
    bool grid(StreamId stream, uint64_t source, const char *name, Video3d::Recorder::GridHeader &header, QByteArray &values) const;

private:
    QString m_directory;
    QJsonObject m_manifest;
    QJsonObject m_summary;
    int m_malformed = 0;
    std::vector<Event> m_events;
};

//! What happened to a stream's sources (copied pictures): ids consecutive, each one's fate recorded.
struct Integrity {
    uint64_t sources = 0; //!< copied or shown again
    uint64_t firstSource = 0;
    uint64_t lastSource = 0;
    uint64_t missingIds = 0; //!< ids between the first and the last with no copy
    uint64_t withEyes = 0; //!< its eyes made (as their colour)
    uint64_t skipped = 0; //!< a newer one's eyes made first
    uint64_t dropped = 0; //!< dropped from a queue or the kept pictures (the reason recorded)
    uint64_t withoutDepth = 0; //!< given no depth (the reason recorded), and no eyes
    uint64_t unexplained = 0; //!< none of these (the stream's last few, still on their way when it ended, excepted)
    QStringList notes;
};
Integrity checkIntegrity(const Recording &recording, StreamId stream);

//! A replayed stage against the recorded one, picture by picture.
struct StageMatch {
    int pictures = 0;
    int exact = 0; //!< bit for bit
    double largestDifference = 0.0;
};
struct DepthReplay {
    int pictures = 0; //!< replayed from the recorded state
    uint64_t firstSource = 0;
    uint64_t lastSource = 0;
    StageMatch followed; //!< the nearness after following the pictures before
    StageMatch shaped; //!< the nearness the shift is made from
    StageMatch shift;
    StageMatch film; //!< FilmArea's box (exact: the same rectangle)
    QStringList notes; //!< where and why a replay stopped
};
//! The depth stages replayed from the recorded parallax and FilmArea states, each against the live recording.
DepthReplay replayDepthStages(const Recording &recording, StreamId stream);

/*!
 * The warp replayed on each recorded burst (the picture's crop with its margin, the shift the card read, the film box,
 * at the live geometry) on @p runner's device, against the live decisions and eyes: decisions compared exactly (the
 * winning column less the crop's origin; places in the whole picture's columns as they are), colours counted bit for
 * bit and against the declared tolerance for another device: one step of a half float of the value (at least 2^-14)
 * for float pictures, one code for 8-bit ones.
 */
struct WarpReplay {
    QString device;
    int bursts = 0;
    int replayed = 0;
    uint64_t decisions = 0; //!< pixel decisions compared (scatter and resolve, both eyes)
    uint64_t decisionsDiffering = 0;
    //! Of those differing, which part: the scatter's shift, its enlargement, its weight, where it landed; the resolve's
    //! kind, its winning column (or crack), the winner's nearness, the column sampled; and the largest difference in a
    //! landing or sampled column.
    uint64_t differing[8] = {};
    double largestColumnDifference = 0.0;
    uint64_t colours = 0; //!< colour values compared
    uint64_t coloursExact = 0; //!< of them, bit for bit
    uint64_t coloursOver = 0; //!< over the tolerance
    double largestColourDifference = 0.0;
    QStringList notes;
};
WarpReplay replayWarp(const Recording &recording, StreamId stream, WarpRunner &runner, uint64_t from = 0, uint64_t to = UINT64_MAX);

/*!
 * The resample replayed on each burst's whole shown eyes: the live full-size eye over the crop (the rest of its image
 * empty) made the shown size on @p runner's device with the burst's recorded settings, and compared with the live shown
 * eye wherever a shown pixel's whole footprint (the area filter's or Lanczos-2's, with their bilinear taps) lies in the
 * crop, or reaches the picture's edge with it; the warp's declared tolerances. A window shown at the picture's own size
 * (no resample): its shown eye compared with the warp's crop, which it must equal.
 */
struct ResampleReplay {
    QString device;
    int bursts = 0; //!< with the whole shown eyes
    int replayed = 0;
    int resampled = 0; //!< of them, through the resample (the rest at the picture's own size)
    int shownCompared[4] = {0, 0, 0, 0}; //!< the shown pixels compared (the last burst's): x, y, width, height
    uint64_t colours = 0;
    uint64_t coloursExact = 0;
    uint64_t coloursOver = 0;
    double largestColourDifference = 0.0;
    QStringList notes;
};
ResampleReplay replayResample(const Recording &recording, StreamId stream, WarpRunner &runner, uint64_t from = 0, uint64_t to = UINT64_MAX);

/*!
 * The 3D window's layers as they went out (the "layer" events of the recording's data window): both eyes' video in each
 * frame, the two eyes' layers alike but for their eye and swapchain, and the window's other surfaces (a page, captions,
 * a player's controls) shown to both eyes over the video in its plane. And the runtime's own pictures asked for.
 */
struct Composition {
    int frames = 0; //!< frames whose layers were recorded
    int videoPairs = 0; //!< of them, with both eyes' video
    int videoOneEye = 0; //!< with one eye's only
    int videoEyesUnlike = 0; //!< both eyes' video, in another place, size or part
    int othersUnder = 0; //!< an other surface sent before (under) the video
    int othersOffPlane = 0; //!< an other surface not in the video's plane (a quad's) or on its cylinder
    int othersOneEye = 0; //!< an other surface shown to one eye only
    std::map<uint64_t, int> others; //!< each other surface: the frames it was in
    int runtimeShots = 0; //!< the runtime's pictures asked for
    int runtimeShotsTaken = 0;
    QStringList runtimeShotFiles; //!< those written (the recording's folder)
    QStringList notes;
};
Composition checkComposition(const Recording &recording, StreamId stream);

/*!
 * Strict validation for acceptance: a requested stream and contiguous source interval, the stages that must be
 * replayed, and the comparison policy. Every requested stage must have been compared on at least one sample and match;
 * the writer must have lost nothing; every source in the interval must have been copied; no recorded value may be
 * non-finite; the shift the card read must equal the CPU's shift of the same depth; both eyes must be present wherever
 * one is; colours bit for bit on the recording's own device (else within the declared tolerance). Anything missing,
 * empty or different fails, with its reason.
 */
struct StrictRequest {
    StreamId stream;
    uint64_t from = 0;
    uint64_t to = 0;
    bool depth = false; //!< the depth stages replayed over the whole interval
    bool shiftGpu = false; //!< each burst's shift as the card read it against the CPU's
    bool warp = false;
    bool resample = false;
    bool layers = false;
    bool referenceDevice = true; //!< the recording's own device: colours bit for bit
};
struct StrictResult {
    bool ok = false;
    QStringList lines; //!< "PASS name: ..." or "FAIL name: ..."
};
StrictResult validate(const Recording &recording, const StrictRequest &request, WarpRunner *runner);

} // namespace RiftHome::Video3dReplay

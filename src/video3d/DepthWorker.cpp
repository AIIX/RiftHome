// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthWorker.hpp"
#include "video3d/Classic3d.hpp"

#include <QLoggingCategory>

#include <algorithm>
#include <pthread.h>

#include <chrono>
#include <cstdio>
#include <iterator>
#include <cmath>

#include <sys/resource.h>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif
#include <time.h>
#include <unistd.h>

Q_DECLARE_LOGGING_CATEGORY(lcVideo3d)

namespace RiftHome::Video3d
{

namespace
{

//! This thread's CPU time so far, ms.
float threadCpuMs()
{
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return float(now.tv_sec) * 1000.0f + float(now.tv_nsec) / 1e6f;
}

//! A worker thread's setup: named (top and nvtop show it), a little below the apps' threads (the headset's run in real
//! time: its depth can come a frame late, their frames cannot; further below, it waited behind them: a 2 ms model's
//! depth took 10 to 13 ms), and numbers too small to matter as zero (flush to zero, denormals are zero: the CPU slows
//! down many times on them).
void setUpThread(const char *name)
{
    pthread_setname_np(pthread_self(), name);
    setpriority(PRIO_PROCESS, pid_t(gettid()), 5);
#if defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
}

//! A model whose depth is a distance (larger: farther): its nearness is its inverse.
bool distanceModel(const QString &modelPath)
{
    if (qEnvironmentVariableIsSet("RIFT_HOME_TEST_DEPTH_DISTANCE")) {
        return qEnvironmentVariableIntValue("RIFT_HOME_TEST_DEPTH_DISTANCE") == 1;
    }
    const DepthModel *model = depthModelAt(modelPath);
    return model && model->distance;
}

} // namespace

void shiftMovement(const std::vector<float> &before, const std::vector<float> &now, QSize size, QRect region, float &mean, float &overQuarter)
{
    const int w = size.width();
    const int h = size.height();
    QRect box = region.intersected(QRect(0, 0, w, h));
    if (box.isEmpty()) {
        box = QRect(0, 0, w, h);
    }
    constexpr double kEye = 1920.0 / 2.0; // an eye's pixels a whole shift (each eye takes half), the eye 1920 wide
    double sum = 0.0;
    size_t over = 0;
    for (int y = box.top(); y <= box.bottom(); ++y) {
        const float *a = &before[size_t(y) * w];
        const float *b = &now[size_t(y) * w];
        for (int x = box.left(); x <= box.right(); ++x) {
            const double moved = std::abs(double(b[x]) - double(a[x])) * kEye;
            sum += moved;
            over += moved > 0.25 ? 1 : 0;
        }
    }
    const double count = double(std::max(box.width() * box.height(), 1));
    mean = float(sum / count);
    overQuarter = float(double(over) / count);
}

DepthWorker::DepthWorker(Runtime runtime, const QString &modelPath, const QString &cacheDir, bool detect, const QString &cardPci)
    : DepthWorker(
          [runtime, modelPath, cacheDir, cardPci](QString *error) {
              return DepthRunner::create(runtime, modelPath, cacheDir, cardPci, error);
          },
          !modelPath.isEmpty(), distanceModel(modelPath), detect)
{
}

DepthWorker::DepthWorker(RunnerMaker makeRunner, bool detect)
    : DepthWorker(std::move(makeRunner), true, false, detect)
{
}

DepthWorker::DepthWorker(RunnerMaker makeRunner, bool haveModel, bool distance, bool detect)
{
    if (!detect) {
        m_kind = PictureKind::Flat;
    }
    m_shiftThread = std::thread(&DepthWorker::shiftLoop, this, distance);
    m_thread = std::thread(&DepthWorker::modelLoop, this, std::move(makeRunner), haveModel, detect);
}

DepthWorker::~DepthWorker()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_shapeWake.notify_all();
    m_thread.join(); // after the picture it is on (a few milliseconds; while loading, after loading)
    m_shiftThread.join();
}

void DepthWorker::setRecorder(std::shared_ptr<Recorder> recorder)
{
    std::lock_guard lock(m_mutex);
    m_recorder = std::move(recorder);
}

void DepthWorker::submit(Picture picture)
{
    {
        std::lock_guard lock(m_mutex);
        if (m_recorder) {
            m_recorder->event("worker-in", picture.stream, picture.id);
        }
        const auto now = std::chrono::steady_clock::now();
        if (m_lastSubmit != std::chrono::steady_clock::time_point()) {
            const float ms = std::chrono::duration<float, std::milli>(now - m_lastSubmit).count();
            if (ms < 500.0f) { // (a pause is no picture rate)
                m_interval = m_interval > 0.0f ? m_interval + 0.1f * (ms - m_interval) : ms;
            }
        }
        m_lastSubmit = now;
        m_next.push_back(std::move(picture));
        while (m_next.size() > 3) {
            if (m_recorder) {
                m_recorder->event("drop", m_next.front().stream, m_next.front().id, {{"queue", DropWaiting}});
            }
            m_next.pop_front();
            ++m_dropped;
        }
    }
    m_wake.notify_one();
}

std::optional<DepthWorker::Depth> DepthWorker::take()
{
    std::lock_guard lock(m_mutex);
    if (m_done.empty()) {
        return std::nullopt;
    }
    std::optional<Depth> done = std::move(m_done.front());
    m_done.pop_front();
    return done;
}

void DepthWorker::restart()
{
    std::lock_guard lock(m_mutex);
    m_restart = true;
    ++m_generation; // (what either thread is on now is dropped when it is done)
    if (m_recorder) {
        for (const Picture &p : m_next) {
            m_recorder->event("drop", p.stream, p.id, {{"queue", DropRestarted}});
        }
        for (const Modelled &m : m_shaping) {
            m_recorder->event("drop", m.stream, m.id, {{"queue", DropRestarted}});
        }
        for (const Depth &d : m_done) {
            m_recorder->event("drop", d.stream, d.id, {{"queue", DropRestarted}});
        }
    }
    m_next.clear();
    m_shaping.clear();
    m_done.clear();
}

QString DepthWorker::error() const
{
    std::lock_guard lock(m_mutex);
    return m_error;
}

QString DepthWorker::runnerName() const
{
    std::lock_guard lock(m_mutex);
    return m_name;
}

void DepthWorker::modelLoop(RunnerMaker makeRunner, bool haveModel, bool detect)
{
    setUpThread("rh-depth");
    PictureKindVote vote;
    FilmArea moving;
    bool filmStateRecorded = false; //!< (the recording's data: FilmArea's state where it starts)
    uint64_t filmStateGeneration = 0;
    std::unique_ptr<DepthRunner> runner;
    std::vector<float> planes;
    QString error;
    for (;;) {
        Picture picture;
        uint64_t generation = 0;
        std::shared_ptr<Recorder> recorder;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] {
                return m_stop || m_restart || !m_next.empty();
            });
            if (m_stop) {
                return;
            }
            if (m_restart) {
                m_restart = false;
                vote.reset();
                moving.reset();
                m_kind = detect ? PictureKind::Unknown : PictureKind::Flat;
                continue;
            }
            picture = std::move(m_next.front());
            m_next.pop_front();
            generation = m_generation;
            recorder = m_recorder;
        }
        const auto noDepth = [&](NoDepth reason) {
            if (recorder) {
                recorder->event("no-depth", picture.stream, picture.id, {{"reason", reason}});
            }
        };
        const auto start = std::chrono::steady_clock::now();
        const float cpuStart = threadCpuMs();
        moving.add(picture.rgba.data(), picture.width, picture.height);
        if (m_kind == PictureKind::Unknown) {
            const PictureKind kind = vote.add(picture.rgba.data(), picture.width, picture.height);
            if (kind == PictureKind::Unknown) {
                noDepth(NoDepthDeciding);
                continue;
            }
            m_kind = kind;
            if (recorder) {
                recorder->event("kind", picture.stream, picture.id, {{"kind", double(int(kind))}});
            }
            qCInfo(lcVideo3d).noquote() << "3D video: the picture is"
                                        << (kind == PictureKind::SideBySide ? "a 3D film, side by side"
                                                : kind == PictureKind::TopBottom ? "a 3D film, top and bottom"
                                                                                 : "2D: made 3D from its depth");
        }
        if (m_kind != PictureKind::Flat || m_model == Model::Failed) {
            noDepth(m_kind != PictureKind::Flat ? NoDepthFilm : NoDepthNoModel);
            continue; // a 3D film's halves need no model
        }
        if (!runner && !haveModel) {
            // Not set up (no runtime or model): a 3D film needs none, a 2D picture stays 2D.
            std::lock_guard lock(m_mutex);
            m_error = QStringLiteral("Making 2D video 3D needs a runtime and a depth model (Settings, Display & Room, 3D setup).");
            m_model = Model::Failed;
            qCInfo(lcVideo3d).noquote() << "3D video: a 2D picture, and no depth model set up: shown in 2D";
            noDepth(NoDepthNoModel);
            continue;
        }
        if (!runner) {
            m_model = Model::Loading;
            runner = makeRunner(&error);
            std::lock_guard lock(m_mutex);
            if (!runner) {
                m_error = error;
                m_model = Model::Failed;
                qCWarning(lcVideo3d).noquote() << "3D video: the depth model did not start:" << error;
                continue;
            }
            m_name = runner->name();
            m_onCpu = runner->onCpu();
            m_model = Model::Ready;
            qCInfo(lcVideo3d).noquote() << "3D video: the depth model runs on" << m_name;
            if (recorder) {
                recorder->event("model-ready", picture.stream, picture.id);
            }
            noDepth(NoDepthLoading);
            continue; // the picture is old by now: the next one
        }
        Modelled modelled;
        modelled.size = modelInputSize(picture.width, picture.height, m_longSide.load());
        // The recording's data (Recorder::dataWanted): the picture exactly as the model gets it, FilmArea's state where
        // the data starts (to replay it from there), the model's own depth below.
        const bool recordData = recorder && recorder->dataWanted();
        if (recordData) {
            if (!filmStateRecorded || filmStateGeneration != generation) {
                recorder->data(picture.stream, picture.id, "film-state", moving.saveState());
                filmStateRecorded = true;
                filmStateGeneration = generation;
            }
            recorder->grid(picture.stream, picture.id, "probe", Recorder::GridType::U8, picture.width, picture.height, 4, picture.rgba.data());
        } else {
            filmStateRecorded = false;
        }
        prepareInput(picture.rgba.data(), picture.width, picture.height, picture.width * 4, modelled.size, planes);
        const auto modelStart = std::chrono::steady_clock::now();
        m_runStart = std::chrono::duration_cast<std::chrono::nanoseconds>(modelStart.time_since_epoch()).count();
        const bool ran = runner->run(planes, modelled.size, modelled.depth, &error);
        const auto modelEnd = std::chrono::steady_clock::now();
        m_runEnd = std::chrono::duration_cast<std::chrono::nanoseconds>(modelEnd.time_since_epoch()).count();
        if (recorder) {
            const auto ns = [](std::chrono::steady_clock::time_point t) {
                return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
            };
            recorder->eventAt(ns(modelStart), "model-start", picture.stream, picture.id,
                              {{"width", modelled.size.width()}, {"height", modelled.size.height()}});
            recorder->eventAt(ns(modelEnd), "model-end", picture.stream, picture.id, {{"ok", ran ? 1 : 0}});
        }
        if (!ran) {
            std::lock_guard lock(m_mutex);
            m_error = error;
            m_model = Model::Failed;
            qCWarning(lcVideo3d).noquote() << "3D video: the depth model failed:" << error;
            continue;
        }
        modelled.picture = QSize(picture.width, picture.height);
        modelled.film = moving.region();
        if (recorder) {
            recorder->event("film", picture.stream, picture.id,
                            {{"x", modelled.film.x()}, {"y", modelled.film.y()}, {"width", modelled.film.width()}, {"height", modelled.film.height()}});
            if (recordData) {
                recorder->grid(picture.stream, picture.id, "depth", Recorder::GridType::F32, modelled.size.width(), modelled.size.height(), 1,
                               modelled.depth.data());
            }
        }
        modelled.id = picture.id;
        modelled.stream = picture.stream;
        modelled.generation = generation;
        modelled.start = start;
        modelled.modelMilliseconds = std::chrono::duration<float, std::milli>(modelEnd - modelStart).count();
        modelled.stageMilliseconds = std::chrono::duration<float, std::milli>(modelEnd - start).count();
        modelled.cpuMilliseconds = threadCpuMs() - cpuStart;
        modelled.recorded = recordData;
        {
            std::lock_guard lock(m_mutex);
            if (generation != m_generation) {
                if (recorder) {
                    recorder->event("drop", modelled.stream, modelled.id, {{"queue", DropRestarted}});
                }
                continue; // restarted meanwhile
            }
            m_shaping.push_back(std::move(modelled));
            while (m_shaping.size() > 2) { // (the shift takes a fraction of the model's time: not to happen)
                if (recorder) {
                    recorder->event("drop", m_shaping.front().stream, m_shaping.front().id, {{"queue", DropShaping}});
                }
                m_shaping.pop_front();
                ++m_dropped;
            }
        }
        m_shapeWake.notify_one();
    }
}

void DepthWorker::shiftLoop(bool distance)
{
    setUpThread("rh-shift");
    Parallax parallax; // (its film box and recording fields only: the shift is 0.1.2's, ClassicParallax)
    ClassicParallax classic;
    uint64_t shaped = 0; //!< the generation the parallax followed (another: its range followed anew)
    std::vector<float> shift;
    QRect lastRegion; //!< (logged when it changes)
    int step = 0; //!< the model's picture's size step (frameLate)
    int behindRun = 0; //!< depths in a row falling behind
    int roomRun = 0; //!< depths in a row with room to spare
    int settle = 30; //!< depths not judged yet: the model's first runs, after it starts or at a new size, prepare it
    std::vector<float> previous; //!< the last picture's shift (how far this one moved from it)
    uint64_t previousGeneration = 0;
    bool wasRecordingData = false; //!< (the recording's data: the parallax's state where it starts, and after a reset)
    uint64_t dataGeneration = 0;
    Parallax::Stages stages;
    // RIFT_HOME_TEST_VIDEO3D_DEPTHS=<folder>: each picture's depth saved there (the first 900; desk checks of the shift's
    // steadiness, replayed): <n>.depth = int32 width, height, film box x, y, width, height, then the floats.
    // RIFT_HOME_TEST_VIDEO3D_DEPTHS_SKIP=<n>: the first n pictures' depths not saved (to a later part of the video).
    static const QString depthsDir = qEnvironmentVariable("RIFT_HOME_TEST_VIDEO3D_DEPTHS");
    static const int depthsSkip = qEnvironmentVariableIntValue("RIFT_HOME_TEST_VIDEO3D_DEPTHS_SKIP");
    int depthsSeen = 0;
    int depthsSaved = 0;
    for (;;) {
        Modelled modelled;
        std::shared_ptr<Recorder> recorder;
        {
            std::unique_lock lock(m_mutex);
            m_shapeWake.wait(lock, [this] {
                return m_stop || !m_shaping.empty();
            });
            if (m_stop) {
                return;
            }
            modelled = std::move(m_shaping.front());
            m_shaping.pop_front();
            recorder = m_recorder;
        }
        if (modelled.generation != shaped) {
            shaped = modelled.generation;
            parallax.reset();
            classic.reset();
            lastRegion = QRect();
        }
        const auto shiftStart = std::chrono::steady_clock::now();
        const float cpuStart = threadCpuMs();
        std::vector<float> &depth = modelled.depth;
        if (distance) {
            for (float &d : depth) {
                d = 1.0f / std::max(d, 1e-6f);
            }
        }
        // The shift: Rift Home 0.1.2's (ClassicParallax: its range, its look, what is behind a near thing bent around
        // it), warped by video3d_warp_classic.comp.
        classic.strength = m_strength.load();
        classic.rounder = m_rounder.load();
        parallax.strength = classic.strength;
        parallax.rounder = classic.rounder;
        // Its film's box (between black bars), from the picture's pixels to the depth's (the same picture, the model's size).
        const QRect box = modelled.film;
        const QSize size = modelled.size;
        const double sx = double(size.width()) / double(std::max(modelled.picture.width(), 1));
        const double sy = double(size.height()) / double(std::max(modelled.picture.height(), 1));
        // RIFT_HOME_TEST_VIDEO3D_WHOLE=1 (desk checks, to compare): the whole picture, black bars and all.
        static const bool whole = qEnvironmentVariableIntValue("RIFT_HOME_TEST_VIDEO3D_WHOLE") == 1;
        parallax.region = box.isEmpty() || whole ? QRect()
                                        : QRect(QPoint(int(std::floor(box.left() * sx)), int(std::floor(box.top() * sy))),
                                                QPoint(int(std::ceil((box.right() + 1) * sx)) - 1, int(std::ceil((box.bottom() + 1) * sy)) - 1));
        if (parallax.region != lastRegion) {
            lastRegion = parallax.region;
            qCInfo(lcVideo3d).noquote() << QStringLiteral("3D video: its film at %1,%2 %3x%4 of the picture's %5x%6 (black bars outside it: no depth)")
                                               .arg(box.x()).arg(box.y()).arg(box.width()).arg(box.height())
                                               .arg(modelled.picture.width()).arg(modelled.picture.height());
        }
        if (!depthsDir.isEmpty() && depthsSeen++ >= depthsSkip && depthsSaved < 900) {
            if (FILE *f = std::fopen(QStringLiteral("%1/%2.depth").arg(depthsDir).arg(depthsSaved++, 4, 10, QLatin1Char('0')).toLocal8Bit().constData(), "wb")) {
                const int32_t head[6] = {size.width(), size.height(), parallax.region.x(), parallax.region.y(), parallax.region.width(), parallax.region.height()};
                std::fwrite(head, sizeof(head), 1, f);
                std::fwrite(depth.data(), sizeof(float), depth.size(), f);
                std::fclose(f);
            }
        }
        // The data of pictures whose picture and depth the model's thread recorded (its own window: the two threads ask
        // at different moments, and a picture's data is all there or none of it).
        const bool recordData = recorder && modelled.recorded;
        if (recordData && (!wasRecordingData || dataGeneration != modelled.generation)) {
            recorder->data(modelled.stream, modelled.id, "classic-state", classic.saveState());
        }
        wasRecordingData = recordData;
        dataGeneration = modelled.generation;
        classic.rightShift(depth, size, shift);
        const auto end = std::chrono::steady_clock::now();
        if (recordData) {
            const int w = size.width(), h = size.height();
            recorder->grid(modelled.stream, modelled.id, "shift", Recorder::GridType::F32, w, h, 1, shift.data());
            recorder->markData(modelled.stream, modelled.id);
            recorder->event("shift-params", modelled.stream, modelled.id,
                            {{"classic", 1}, {"strength", classic.strength}, {"rounder", classic.rounder ? 1 : 0}, {"convergence", classic.convergence},
                             {"distance", distance ? 1 : 0}});
        }
        float shiftChange = -1.0f;
        float shiftChangeOver = 0.0f;
        if (previous.size() == shift.size() && previousGeneration == modelled.generation) {
            shiftMovement(previous, shift, size, parallax.region, shiftChange, shiftChangeOver);
        }
        previous = shift;
        previousGeneration = modelled.generation;
        const float ms = std::chrono::duration<float, std::milli>(end - modelled.start).count();
        const float shiftMs = std::chrono::duration<float, std::milli>(end - shiftStart).count();
        const float cpuMs = modelled.cpuMilliseconds + threadCpuMs() - cpuStart;
        std::lock_guard lock(m_mutex);
        // The model's pace against the video's (frameLate): falling behind for a quarter of a second, its picture a
        // step smaller; room to spare for five seconds, a step back. The pace: the slower of the two threads' times on
        // a picture (each works on its own picture at once).
        static const bool adapt = qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_ADAPT") != 0 || qEnvironmentVariableIsEmpty("RIFT_HOME_VIDEO3D_ADAPT");
        if (adapt) {
            static constexpr int kSteps[] = {kModelLongSide, 448, 392, 336, 280};
            const float pace = std::max(modelled.stageMilliseconds, shiftMs);
            const int late = m_lateFrames.exchange(0);
            // Behind: a picture taking most of the time between pictures (nine tenths), pictures dropped, frames late.
            // Room: a step bigger would still take under four fifths of it (its time grows with its pixels).
            const float bigger = step > 0 ? float(kSteps[step - 1]) / float(kSteps[step]) : 1.0f;
            const bool behind = (m_interval > 0.0f && pace > 0.9f * m_interval) || late > 0 || m_dropped > 0;
            const bool room = m_interval > 0.0f && pace * bigger * bigger < 0.8f * m_interval && late == 0 && m_dropped == 0;
            m_dropped = 0;
            if (settle > 0) {
                --settle;
                behindRun = roomRun = 0;
            }
            behindRun = behind ? behindRun + 1 : 0;
            roomRun = room ? roomRun + 1 : 0;
            const int last = int(std::size(kSteps)) - 1;
            if (settle == 0 && behindRun >= 15 && step < last) {
                ++step;
                behindRun = roomRun = 0;
                settle = 30;
                qCInfo(lcVideo3d).noquote() << QStringLiteral("3D video: the depth falls behind the video (%1 ms a picture, %2 ms apart, %3 late frames): "
                                                              "the model's picture now %4 pixels wide")
                                                   .arg(pace, 0, 'f', 1).arg(m_interval, 0, 'f', 1).arg(late).arg(kSteps[step]);
            } else if (settle == 0 && roomRun >= 300 && step > 0) {
                --step;
                behindRun = roomRun = 0;
                settle = 30;
                qCInfo(lcVideo3d).noquote() << QStringLiteral("3D video: room again (%1 ms a picture, %2 ms apart): the model's picture %3 pixels wide")
                                                   .arg(pace, 0, 'f', 1).arg(m_interval, 0, 'f', 1).arg(kSteps[step]);
            }
            m_longSide = kSteps[step];
        }
        if (modelled.generation == m_generation) {
            if (m_recorder) {
                m_recorder->event("shift-end", modelled.stream, modelled.id, {{"shiftMs", shiftMs}, {"cpuMs", cpuMs}, {"latencyMs", ms}});
            }
            m_done.push_back(Depth{std::move(depth), std::move(shift), size, modelled.id, ms, modelled.modelMilliseconds, shiftMs, cpuMs, shiftChange,
                                 shiftChangeOver, parallax.region, modelled.stream});
            shift = std::vector<float>();
            while (m_done.size() > 4) {
                if (m_recorder) {
                    m_recorder->event("drop", m_done.front().stream, m_done.front().id, {{"queue", DropDone}});
                }
                m_done.pop_front();
            }
        } else if (m_recorder) {
            m_recorder->event("drop", modelled.stream, modelled.id, {{"queue", DropRestarted}});
        }
    }
}

} // namespace RiftHome::Video3d

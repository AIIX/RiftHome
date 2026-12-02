// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/DepthWorker.hpp"

#include <QLoggingCategory>

#include <algorithm>
#include <chrono>

#include <sys/resource.h>
#if defined(__SSE__)
#include <xmmintrin.h>
#endif
#include <unistd.h>

Q_DECLARE_LOGGING_CATEGORY(lcVideo3d)

namespace RiftHome::Video3d
{

DepthWorker::DepthWorker(Runtime runtime, const QString &modelPath, const QString &cacheDir, bool detect)
{
    if (!detect) {
        m_kind = PictureKind::Flat;
    }
    m_thread = std::thread(&DepthWorker::loop, this, runtime, modelPath, cacheDir, detect);
}

DepthWorker::~DepthWorker()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join(); // after the picture it is on (a few milliseconds; while loading, after loading)
}

void DepthWorker::submit(Picture picture)
{
    {
        std::lock_guard lock(m_mutex);
        m_next = std::move(picture);
    }
    m_wake.notify_one();
}

std::optional<DepthWorker::Depth> DepthWorker::take()
{
    std::lock_guard lock(m_mutex);
    std::optional<Depth> done = std::move(m_done);
    m_done.reset();
    return done;
}

void DepthWorker::restart()
{
    std::lock_guard lock(m_mutex);
    m_restart = true;
    m_next.reset();
    m_done.reset();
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

void DepthWorker::loop(Runtime runtime, QString modelPath, QString cacheDir, bool detect)
{
    // A little below the apps' threads (the headset's run in real time): its depth can come a frame late, their frames
    // cannot. (Further below, it waited behind them: a 2 ms model's depth took 10 to 13 ms.)
    setpriority(PRIO_PROCESS, pid_t(gettid()), 5);
#if defined(__SSE__)
    // Numbers too small to matter as zero (flush to zero, denormals are zero): the CPU slows down many times on them.
    _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
    PictureKindVote vote;
    Parallax parallax;
    // A model whose depth is a distance (larger: farther): its nearness is its inverse.
    const DepthModel *model = depthModelAt(modelPath);
    const bool distance = qEnvironmentVariableIsSet("RIFT_HOME_TEST_DEPTH_DISTANCE") ? qEnvironmentVariableIntValue("RIFT_HOME_TEST_DEPTH_DISTANCE") == 1
                                                                                    : model && model->distance;
    std::unique_ptr<DepthRunner> runner;
    std::vector<float> planes;
    std::vector<float> depth;
    std::vector<float> shift;
    QString error;
    for (;;) {
        Picture picture;
        {
            std::unique_lock lock(m_mutex);
            m_wake.wait(lock, [this] {
                return m_stop || m_restart || m_next.has_value();
            });
            if (m_stop) {
                return;
            }
            if (m_restart) {
                m_restart = false;
                vote.reset();
                parallax.reset();
                m_kind = detect ? PictureKind::Unknown : PictureKind::Flat;
                continue;
            }
            picture = std::move(*m_next);
            m_next.reset();
        }
        const auto start = std::chrono::steady_clock::now();
        if (m_kind == PictureKind::Unknown) {
            const PictureKind kind = vote.add(picture.rgba.data(), picture.width, picture.height);
            if (kind == PictureKind::Unknown) {
                continue;
            }
            m_kind = kind;
            qCInfo(lcVideo3d).noquote() << "3D video: the picture is"
                                        << (kind == PictureKind::SideBySide ? "a 3D film, side by side"
                                                : kind == PictureKind::TopBottom ? "a 3D film, top and bottom"
                                                                                 : "2D: made 3D from its depth");
        }
        if (m_kind != PictureKind::Flat || m_model == Model::Failed) {
            continue; // a 3D film's halves need no model
        }
        if (!runner && modelPath.isEmpty()) {
            // Not set up (no runtime or model): a 3D film needs none, a 2D picture stays 2D.
            std::lock_guard lock(m_mutex);
            m_error = QStringLiteral("Making 2D video 3D needs a runtime and a depth model (Settings, Display & Room, 3D setup).");
            m_model = Model::Failed;
            qCInfo(lcVideo3d).noquote() << "3D video: a 2D picture, and no depth model set up: shown in 2D";
            continue;
        }
        if (!runner) {
            m_model = Model::Loading;
            runner = DepthRunner::create(runtime, modelPath, cacheDir, &error);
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
            continue; // the picture is old by now: the next one
        }
        const QSize size = modelInputSize(picture.width, picture.height);
        prepareInput(picture.rgba.data(), picture.width, picture.height, picture.width * 4, size, planes);
        const auto modelStart = std::chrono::steady_clock::now();
        m_runStart = std::chrono::duration_cast<std::chrono::nanoseconds>(modelStart.time_since_epoch()).count();
        const bool ran = runner->run(planes, size, depth, &error);
        const auto modelEnd = std::chrono::steady_clock::now();
        m_runEnd = std::chrono::duration_cast<std::chrono::nanoseconds>(modelEnd.time_since_epoch()).count();
        const float modelMs = std::chrono::duration<float, std::milli>(modelEnd - modelStart).count();
        if (!ran) {
            std::lock_guard lock(m_mutex);
            m_error = error;
            m_model = Model::Failed;
            qCWarning(lcVideo3d).noquote() << "3D video: the depth model failed:" << error;
            continue;
        }
        if (distance) {
            for (float &d : depth) {
                d = 1.0f / std::max(d, 1e-6f);
            }
        }
        const auto shiftStart = std::chrono::steady_clock::now();
        parallax.strength = m_strength.load();
        parallax.rounder = m_rounder.load();
        parallax.rightShift(depth, size, shift);
        const auto end = std::chrono::steady_clock::now();
        const float ms = std::chrono::duration<float, std::milli>(end - start).count();
        const float shiftMs = std::chrono::duration<float, std::milli>(end - shiftStart).count();
        std::lock_guard lock(m_mutex);
        if (!m_restart) {
            m_done = Depth{depth, shift, size, picture.id, ms, modelMs, shiftMs};
        }
    }
}

} // namespace RiftHome::Video3d

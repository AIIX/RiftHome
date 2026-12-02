// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "video3d/DepthRunner.hpp"
#include "video3d/Stereo3d.hpp"

#include <QSize>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace RiftHome::Video3d
{

/*!
 * A window's 3D on a thread of its own (below the headset's in priority), from small copies of its picture: first
 * what the picture is (PictureKindVote: a 3D film's two pictures, or 2D); for 2D, the depth model on each copy and from
 * its depth the right eye's shift (Parallax). The newest copy given is the next one looked at (older ones not yet
 * started are dropped), so a slow card makes the 3D late, never the frames. The runtime and the model load once the
 * picture is 2D (TensorRT: building its engine the first time, about a minute).
 */
class DepthWorker
{
public:
    enum class Model {
        Waiting, //!< not loaded: the picture's kind not known yet, or a 3D film's (no model needed)
        Loading, //!< the runtime and the model loading (or TensorRT building its engine)
        Ready,
        Failed, //!< error() says why; it stays so
    };

    //! A copy of the picture: 8 bits a channel, RGBA, @p width x @p height, rows packed; @p id: the caller's, given back.
    struct Picture {
        std::vector<uint8_t> rgba;
        int width = 0;
        int height = 0;
        uint64_t id = 0;
    };
    //! A 2D picture's depth: the model's relative nearness (larger: nearer), @p size (modelInputSize's for the picture);
    //! and from it the right eye's picture's shift (Parallax::rightShift), the same size.
    struct Depth {
        std::vector<float> values;
        std::vector<float> shift;
        QSize size;
        uint64_t id = 0;
        float milliseconds = 0.0f; //!< its time: the picture made ready, the model (and the copies), the shift
        float modelMilliseconds = 0.0f; //!< of it, the model's (with the copies to and from the card)
        float shiftMilliseconds = 0.0f; //!< of it, the shift's (Parallax)
    };

    //! @p detect false: every picture is 2D (no kind decided first).
    DepthWorker(Runtime runtime, const QString &modelPath, const QString &cacheDir, bool detect = true);
    ~DepthWorker();
    DepthWorker(const DepthWorker &) = delete;
    DepthWorker &operator=(const DepthWorker &) = delete;

    //! The next picture to look at (the one waiting, if any, dropped).
    void submit(Picture picture);
    //! The newest depth finished since the last call.
    std::optional<Depth> take();
    //! Another video in the window: its kind decided again, its depth's range followed anew.
    void restart();
    //! How deep the 3D (Parallax::strength: Video3d::depthStrength), from the next picture on.
    void setStrength(float strength)
    {
        m_strength = strength;
    }
    //! The rounder look (Parallax::rounder), from the next picture on.
    void setRounder(bool rounder)
    {
        m_rounder = rounder;
    }

    //! What the picture is, as decided so far.
    PictureKind kind() const
    {
        return m_kind.load();
    }
    Model model() const
    {
        return m_model.load();
    }
    //! Why the model failed (Model::Failed).
    QString error() const;
    //! What the model runs on (once Ready): DepthRunner::name().
    QString runnerName() const;
    //! It runs on the CPU (once Ready): far too slow for video.
    bool onCpu() const
    {
        return m_onCpu.load();
    }
    //! The model's last run on the card (steady clock, ns): its start and end (end before start: running now). The
    //! frame's copies waited for the card while it ran or not (the log).
    std::pair<int64_t, int64_t> modelRun() const
    {
        return {m_runStart.load(), m_runEnd.load()};
    }

private:
    void loop(Runtime runtime, QString modelPath, QString cacheDir, bool detect);

    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_stop = false;
    bool m_restart = false;
    std::optional<Picture> m_next;
    std::optional<Depth> m_done;
    QString m_error;
    QString m_name;
    std::atomic<PictureKind> m_kind{PictureKind::Unknown};
    std::atomic<Model> m_model{Model::Waiting};
    std::atomic<bool> m_onCpu{false};
    std::atomic<float> m_strength{0.02f};
    std::atomic<bool> m_rounder{false};
    std::atomic<int64_t> m_runStart{0};
    std::atomic<int64_t> m_runEnd{0};
};

} // namespace RiftHome::Video3d

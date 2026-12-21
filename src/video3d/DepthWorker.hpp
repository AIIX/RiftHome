// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "video3d/DepthRunner.hpp"
#include "video3d/Recorder.hpp"
#include "video3d/Stereo3d.hpp"

#include <QRect>
#include <QSize>
#include <QString>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace RiftHome::Video3d
{

/*!
 * How far a picture's right-eye shift moved from the picture before's (Parallax::rightShift's, @p size; inside @p region,
 * all of it when empty): @p mean, an eye's pixels (the eye 1920 wide), and @p overQuarter, the share moved over a
 * quarter pixel. Where nothing moved in the picture, that is the depth's flicker.
 */
void shiftMovement(const std::vector<float> &before, const std::vector<float> &now, QSize size, QRect region, float &mean, float &overQuarter);

/*!
 * A window's 3D on two threads of its own (below the headset's in priority), from small copies of its picture: first
 * what the picture is (PictureKindVote: a 3D film's two pictures, or 2D); for 2D, the depth model on each copy (the
 * model's thread, "rh-depth") and from its depth the right eye's shift (Parallax, the shift's thread, "rh-shift"): the
 * model runs on the next picture while the last one's shift is worked out, so the slower of the two sets the pace, not
 * both together. A few copies wait at most (older ones not yet started are dropped), so a slow card makes the 3D
 * coarser or late, never the frames. The runtime and the model load once the picture is 2D (TensorRT: building its
 * engine the first time, about a minute).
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

    //! A copy of the picture: 8 bits a channel, RGBA, @p width x @p height, rows packed; @p id (its source: the copied
    //! buffer it was made from) and @p stream: the caller's, given back with its depth.
    struct Picture {
        std::vector<uint8_t> rgba;
        int width = 0;
        int height = 0;
        uint64_t id = 0;
        StreamId stream;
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
        float cpuMilliseconds = 0.0f; //!< the CPU's time on it, both threads (a model's wait for its card sleeps)
        //! How far its shift moved from the picture before's (the same video): an eye's pixels, the eye 1920 wide (each
        //! eye takes half the shift), on average over the film, and the share of the film moved over a quarter pixel;
        //! -1: no picture before. Where nothing moved in the picture, the depth's flicker: the background trembling.
        float shiftChange = -1.0f;
        float shiftChangeOver = 0.0f;
        QRect region; //!< its film's box in the depth's pixels (FilmArea, between black bars): outside it, no shift
        StreamId stream; //!< its picture's
    };

    /*!
     * Reasons a picture or a depth goes no further, in the recording's "drop" and "no-depth" events (Recorder): dropped
     * from a queue, or given no depth.
     */
    enum DropQueue {
        DropRestarted = 0, //!< another video since (restart): what was on its way is not this one's
        DropWaiting = 1, //!< more than three pictures waiting for the model: the oldest
        DropShaping = 2, //!< more than two depths waiting for their shift: the oldest
        DropDone = 3, //!< more than four depths not yet taken by the frame loop: the oldest
        // (Recorded by the compositor: 4, a kept picture's slot taken before its eyes were made; 5, the window's video
        // surface replaced before its eyes were made.)
    };
    enum NoDepth {
        NoDepthDeciding = 1, //!< what the picture is not decided yet
        NoDepthFilm = 2, //!< a 3D film's: no model needed
        NoDepthNoModel = 3, //!< no model set up, or it failed
        NoDepthLoading = 4, //!< the model was loading (the picture is old by the time it is ready)
    };
    //! Events of each picture into @p recorder (none: not recorded). Before the first picture.
    void setRecorder(std::shared_ptr<Recorder> recorder);

    //! @p detect false: every picture is 2D (no kind decided first).
    //! @p cardPci: the graphics card the model runs on (GpuDevice::pci, Vulkan's; empty: the runtime's first).
    DepthWorker(Runtime runtime, const QString &modelPath, const QString &cacheDir, bool detect = true, const QString &cardPci = QString());
    //! The model made by @p makeRunner (tests: a runner of their own), on the model's thread when the first 2D picture comes.
    using RunnerMaker = std::function<std::unique_ptr<DepthRunner>(QString *error)>;
    explicit DepthWorker(RunnerMaker makeRunner, bool detect = true);
    ~DepthWorker();
    DepthWorker(const DepthWorker &) = delete;
    DepthWorker &operator=(const DepthWorker &) = delete;

    //! The next picture to look at (behind three waiting: the oldest dropped).
    void submit(Picture picture);
    /*!
     * A headset frame came late (the card or the runtime fell behind). With the model falling behind the video (a depth
     * taking most of the time between pictures, or pictures dropped), it makes the model's picture smaller, a step at a
     * time (518 pixels wide down to 280), until it keeps up: every picture keeps its own depth, a coarser one; back up a
     * step after a few seconds with room to spare. (A single card shared with the frames; RIFT_HOME_VIDEO3D_ADAPT=0: off.)
     */
    void frameLate()
    {
        m_lateFrames.fetch_add(1);
    }
    //! The model's picture's longer side now (518 when it keeps up).
    int longSide() const
    {
        return m_longSide.load();
    }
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
    //! A picture's depth from the model, for the shift's thread.
    struct Modelled {
        std::vector<float> depth;
        QSize size; //!< the depth's
        QSize picture; //!< the picture copy's
        QRect film; //!< FilmArea's box, in the picture copy's pixels
        uint64_t id = 0;
        StreamId stream;
        uint64_t generation = 0; //!< m_generation when it was taken (another since: restarted, dropped)
        std::chrono::steady_clock::time_point start; //!< the model's thread took it
        float modelMilliseconds = 0.0f;
        float stageMilliseconds = 0.0f; //!< the model's thread's time on it (the picture made ready and the model)
        float cpuMilliseconds = 0.0f; //!< the model's thread's CPU time on it
        bool recorded = false; //!< its picture and depth are in the recording's data: its shift's stages go there too
    };

    DepthWorker(RunnerMaker makeRunner, bool haveModel, bool distance, bool detect);
    void modelLoop(RunnerMaker makeRunner, bool haveModel, bool detect);
    void shiftLoop(bool distance);

    mutable std::mutex m_mutex;
    std::condition_variable m_wake; //!< the model's thread: a picture, a restart, the end
    std::condition_variable m_shapeWake; //!< the shift's thread: a depth from the model, the end
    bool m_stop = false;
    bool m_restart = false;
    uint64_t m_generation = 0; //!< one more each restart (its mutex)
    std::deque<Modelled> m_shaping; //!< depths from the model waiting for their shift (a couple at most)
    std::shared_ptr<Recorder> m_recorder; //!< (its mutex to set; read by the threads after a picture came)
    // Pictures waiting for the model, and depths made and not yet taken, in order: a few each (two pictures in one of
    // the headset's frames both get their depth, and the frame loop takes one a frame, each picture's own). Beyond that
    // the oldest go (the model fell behind: the newest matter).
    std::deque<Picture> m_next;
    std::deque<Depth> m_done;
    std::atomic<int> m_lateFrames{0}; //!< headset frames late since the last depth (frameLate)
    int m_dropped = 0; //!< pictures dropped from m_next since the last depth (its mutex)
    std::chrono::steady_clock::time_point m_lastSubmit; //!< (its mutex)
    float m_interval = 0.0f; //!< the time between pictures, ms, followed (its mutex)
    std::atomic<int> m_longSide{kModelLongSide};
    QString m_error;
    QString m_name;
    std::atomic<PictureKind> m_kind{PictureKind::Unknown};
    std::atomic<Model> m_model{Model::Waiting};
    std::atomic<bool> m_onCpu{false};
    std::atomic<float> m_strength{0.02f};
    std::atomic<bool> m_rounder{false};
    std::atomic<int64_t> m_runStart{0};
    std::atomic<int64_t> m_runEnd{0};
    std::thread m_shiftThread; //!< last two: started once everything above exists
    std::thread m_thread;
};

} // namespace RiftHome::Video3d

// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace RiftHome::Video3d
{

/*!
 * A stream of pictures in 3D: a window's video from one reset to the next (another video, a new size, the worker made
 * again). Every picture, depth and pair of eyes names its stream and its source: the copied buffer it came from.
 */
struct StreamId {
    int window = 0;
    uint32_t generation = 0;
    uint64_t key() const
    {
        return (uint64_t(uint32_t(window)) << 32) | generation;
    }
    bool operator==(const StreamId &other) const = default;
};

/*!
 * A recording of the 3D video pipeline, to check afterwards what happened to each picture: events with their monotonic
 * times (a buffer copied, its probe read back, the model run, the shift made, the depth taken, the eyes made, the pair
 * submitted, anything dropped or reset and why) in events.csv, and data at chosen stages in a folder per stream. A
 * thread of its own writes everything from a queue of bounded size: what would exceed it is dropped and counted,
 * never waited for, so recording cannot hold up a timed stage. The run's folder has manifest.json (what was recorded
 * and how) and, at the end, summary.json (what was written, dropped, failed).
 */
class Recorder
{
public:
    //! RIFT_HOME_VIDEO3D_RECORD=<folder>: a recorder writing a new folder of this run in it; else none.
    static std::shared_ptr<Recorder> fromEnvironment();

    //! A recording into @p runDirectory (made), holding at most @p queueBytes waiting to be written.
    Recorder(const QString &runDirectory, size_t queueBytes);
    ~Recorder(); //!< what is queued written, the summary written
    Recorder(const Recorder &) = delete;
    Recorder &operator=(const Recorder &) = delete;

    //! A value an event carries: a name and a number (integers exactly up to 2^53).
    using Value = std::pair<const char *, double>;
    //! One event of @p stream's picture @p source (0: none) at @p stage, now; never blocks on writing.
    void event(const char *stage, StreamId stream, uint64_t source, std::initializer_list<Value> values = {});
    //! The same at a time taken earlier (steady clock, ns).
    void eventAt(int64_t steadyNs, const char *stage, StreamId stream, uint64_t source, std::initializer_list<Value> values = {});
    //! Data of @p stream's picture @p source at @p name: written to stream-<window>-<generation>/<source>-<name>.bin.
    void data(StreamId stream, uint64_t source, const char *name, QByteArray bytes);

    //! A grid of values (a picture, a depth, a shift), self-describing: GridHeader, then the values, rows packed.
    enum class GridType : uint32_t {
        U8 = 0,
        F32 = 1,
        F16 = 2, //!< IEEE half floats (a float picture's values as stored)
    };
    static size_t gridValueBytes(GridType type)
    {
        return type == GridType::F32 ? 4 : type == GridType::F16 ? 2 : 1;
    }
    struct GridHeader {
        char magic[4] = {'R', 'H', '3', 'D'};
        uint32_t version = 1;
        GridType type = GridType::U8;
        int32_t width = 0;
        int32_t height = 0;
        int32_t channels = 0;
    };
    void grid(StreamId stream, uint64_t source, const char *name, GridType type, int width, int height, int channels, const void *values);
    /*!
     * The same, written straight from @p values (not copied): they must stay valid until @p written is called, on the
     * writer's thread, once they are written or dropped (always called once).
     */
    void gridInPlace(StreamId stream, uint64_t source, const char *name, GridType type, int width, int height, int channels, const void *values,
                     std::function<void()> written);
    //! A grid's header and values back from its bytes; false: not a whole grid.
    static bool readGrid(const QByteArray &bytes, GridHeader &header, QByteArray &values);

    /*!
     * Data (grids) is recorded between @p fromSeconds and @p toSeconds after the recording began (events always):
     * RIFT_HOME_VIDEO3D_RECORD_DATA=<from>-<to> or "all"; unset: none.
     */
    void setDataWindow(double fromSeconds, double toSeconds);
    bool dataWanted() const;
    //! A source's data (its depth's stages and shift) recorded: the shift's thread says so once it has queued them; the
    //! frame thread asks before a burst, so a burst's pairs all have their depth's data (one contiguous interval).
    void markData(StreamId stream, uint64_t source);
    bool dataRecorded(StreamId stream, uint64_t source) const;
    //! Fields added to manifest.json (rewritten whole).
    void describe(const QJsonObject &fields);

    struct Counts {
        uint64_t events = 0;
        uint64_t data = 0; //!< written
        uint64_t dataBytes = 0;
        uint64_t droppedEvents = 0;
        uint64_t droppedData = 0; //!< over the queue's size
        uint64_t droppedBytes = 0;
        uint64_t writeErrors = 0;
    };
    //! So far (written, dropped).
    Counts counts() const;
    QString directory() const
    {
        return m_directory;
    }
    //! Everything queued so far written (tests).
    void flush();

    static int64_t steadyNowNs();

private:
    struct Item {
        bool isEvent = true;
        std::string line; //!< an event's line
        QString path; //!< data's file (relative)
        QByteArray bytes; //!< its bytes, or the header of what follows from:
        const void *inPlace = nullptr; //!< values written from where they are
        size_t inPlaceBytes = 0;
        std::function<void()> written; //!< called once they are written or dropped
        size_t size() const
        {
            return line.size() + size_t(bytes.size()) + inPlaceBytes;
        }
    };
    void run();
    void writeManifest();

    QString m_directory;
    size_t m_queueBytes;
    int64_t m_startNs = 0;
    mutable std::mutex m_dataMutex;
    std::set<std::pair<uint64_t, uint64_t>> m_dataSources; //!< (stream key, source) with data recorded
    std::atomic<int64_t> m_dataFromNs{-1}; //!< (none: no data; read without the mutex: dataWanted is asked every picture)
    std::atomic<int64_t> m_dataToNs{-1};
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::condition_variable m_drained;
    std::deque<Item> m_queue;
    size_t m_queued = 0; //!< bytes in m_queue
    bool m_writing = false; //!< the writer holds an item
    bool m_stop = false;
    Counts m_counts;
    std::mutex m_manifestMutex; //!< the manifest's (written outside the queue's mutex)
    QJsonObject m_manifest;
    std::thread m_thread; //!< last: started once the rest exists
};

} // namespace RiftHome::Video3d

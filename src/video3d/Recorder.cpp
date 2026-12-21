// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/Recorder.hpp"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>

#include <chrono>
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include <unistd.h>

namespace RiftHome::Video3d
{

std::shared_ptr<Recorder> Recorder::fromEnvironment()
{
    const QString base = qEnvironmentVariable("RIFT_HOME_VIDEO3D_RECORD");
    if (base.isEmpty()) {
        return nullptr;
    }
    const int megabytes = qEnvironmentVariableIsSet("RIFT_HOME_VIDEO3D_RECORD_QUEUE_MB") ? qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_RECORD_QUEUE_MB") : 512;
    const QString run = QStringLiteral("%1/run-%2-%3").arg(base, QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")), QString::number(getpid()));
    auto recorder = std::make_shared<Recorder>(run, size_t(std::max(megabytes, 1)) << 20);
    const QString window = qEnvironmentVariable("RIFT_HOME_VIDEO3D_RECORD_DATA");
    if (window == QLatin1String("all")) {
        recorder->setDataWindow(0.0, 1e12);
    } else if (const QStringList parts = window.split(QLatin1Char('-')); parts.size() == 2) {
        bool fromOk = false, toOk = false;
        const double from = parts[0].toDouble(&fromOk), to = parts[1].toDouble(&toOk);
        if (fromOk && toOk && to > from) {
            recorder->setDataWindow(from, to);
        }
    }
    return recorder;
}

int64_t Recorder::steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Recorder::Recorder(const QString &runDirectory, size_t queueBytes)
    : m_directory(runDirectory)
    , m_queueBytes(queueBytes)
    , m_startNs(steadyNowNs())
{
    QDir().mkpath(m_directory);
    m_manifest.insert(QStringLiteral("format"), 1);
    m_manifest.insert(QStringLiteral("created"), QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    m_manifest.insert(QStringLiteral("pid"), qint64(getpid()));
    if (QCoreApplication::instance()) {
        m_manifest.insert(QStringLiteral("application"), QCoreApplication::applicationName() + QLatin1Char(' ') + QCoreApplication::applicationVersion());
        m_manifest.insert(QStringLiteral("program"), QCoreApplication::applicationFilePath());
    }
    m_manifest.insert(QStringLiteral("clock"), QStringLiteral("steady_ns: std::chrono::steady_clock (CLOCK_MONOTONIC), nanoseconds"));
    m_manifest.insert(QStringLiteral("events"), QStringLiteral("events.csv: steady_ns,stage,window,generation,source,values (name=value;...)"));
    m_manifest.insert(QStringLiteral("queueBytes"), qint64(m_queueBytes));
    writeManifest();
    m_thread = std::thread(&Recorder::run, this);
}

Recorder::~Recorder()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
    const Counts c = counts();
    QJsonObject summary;
    summary.insert(QStringLiteral("events"), qint64(c.events));
    summary.insert(QStringLiteral("data"), qint64(c.data));
    summary.insert(QStringLiteral("dataBytes"), qint64(c.dataBytes));
    summary.insert(QStringLiteral("droppedEvents"), qint64(c.droppedEvents));
    summary.insert(QStringLiteral("droppedData"), qint64(c.droppedData));
    summary.insert(QStringLiteral("droppedBytes"), qint64(c.droppedBytes));
    summary.insert(QStringLiteral("writeErrors"), qint64(c.writeErrors));
    summary.insert(QStringLiteral("ended"), QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    QFile file(m_directory + QStringLiteral("/summary.json"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(summary).toJson());
    }
}

void Recorder::writeManifest()
{
    QFile file(m_directory + QStringLiteral("/manifest.json"));
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        file.write(QJsonDocument(m_manifest).toJson());
    }
}

void Recorder::describe(const QJsonObject &fields)
{
    // (Written by the caller, outside the queue's mutex: nobody waits on the disk for it. Rare: a stream starting.)
    std::lock_guard manifestLock(m_manifestMutex);
    for (auto it = fields.begin(); it != fields.end(); ++it) {
        m_manifest.insert(it.key(), it.value());
    }
    writeManifest();
}

void Recorder::event(const char *stage, StreamId stream, uint64_t source, std::initializer_list<Value> values)
{
    eventAt(steadyNowNs(), stage, stream, source, values);
}

void Recorder::eventAt(int64_t steadyNs, const char *stage, StreamId stream, uint64_t source, std::initializer_list<Value> values)
{
    char buffer[512];
    int n = std::snprintf(buffer, sizeof(buffer), "%" PRId64 ",%s,%d,%u,%" PRIu64 ",", steadyNs, stage, stream.window, stream.generation, source);
    bool first = true;
    for (const Value &v : values) {
        if (n < 0 || n >= int(sizeof(buffer)) - 40) {
            break;
        }
        n += std::snprintf(buffer + n, sizeof(buffer) - size_t(n), "%s%s=%.17g", first ? "" : ";", v.first, v.second);
        first = false;
    }
    Item item;
    item.isEvent = true;
    item.line.assign(buffer, size_t(std::max(n, 0)));
    item.line.push_back('\n');
    {
        std::lock_guard lock(m_mutex);
        if (m_queued + item.size() > m_queueBytes) {
            ++m_counts.droppedEvents;
            return;
        }
        m_queued += item.size();
        m_queue.push_back(std::move(item));
    }
    m_wake.notify_one();
}

void Recorder::data(StreamId stream, uint64_t source, const char *name, QByteArray bytes)
{
    Item item;
    item.isEvent = false;
    item.path = QStringLiteral("stream-%1-%2/%3-%4.bin").arg(stream.window).arg(stream.generation).arg(source).arg(QLatin1String(name));
    item.bytes = std::move(bytes);
    {
        std::lock_guard lock(m_mutex);
        if (m_queued + item.size() > m_queueBytes) {
            ++m_counts.droppedData;
            m_counts.droppedBytes += uint64_t(item.bytes.size());
            return;
        }
        m_queued += item.size();
        m_queue.push_back(std::move(item));
    }
    m_wake.notify_one();
}

void Recorder::grid(StreamId stream, uint64_t source, const char *name, GridType type, int width, int height, int channels, const void *values)
{
    GridHeader header;
    header.type = type;
    header.width = width;
    header.height = height;
    header.channels = channels;
    const size_t bytes = size_t(std::max(width, 0)) * size_t(std::max(height, 0)) * size_t(std::max(channels, 0)) * gridValueBytes(type);
    QByteArray all(int(sizeof(header) + bytes), Qt::Uninitialized);
    std::memcpy(all.data(), &header, sizeof(header));
    if (bytes) {
        std::memcpy(all.data() + sizeof(header), values, bytes);
    }
    data(stream, source, name, std::move(all));
}

bool Recorder::readGrid(const QByteArray &bytes, GridHeader &header, QByteArray &values)
{
    if (bytes.size() < int(sizeof(GridHeader))) {
        return false;
    }
    std::memcpy(&header, bytes.constData(), sizeof(header));
    if (std::memcmp(header.magic, "RH3D", 4) != 0 || header.version != 1 || header.width < 0 || header.height < 0 || header.channels < 0
        || (header.type != GridType::U8 && header.type != GridType::F32 && header.type != GridType::F16)) {
        return false;
    }
    const qint64 size = qint64(header.width) * header.height * header.channels * qint64(gridValueBytes(header.type));
    if (bytes.size() != qint64(sizeof(header)) + size) {
        return false;
    }
    values = bytes.mid(int(sizeof(header)));
    return true;
}

void Recorder::setDataWindow(double fromSeconds, double toSeconds)
{
    std::lock_guard manifestLock(m_manifestMutex);
    m_dataToNs = m_startNs + int64_t(std::min(toSeconds, 1e9) * 1e9);
    m_dataFromNs = m_startNs + int64_t(fromSeconds * 1e9);
    m_manifest.insert(QStringLiteral("dataSeconds"), QStringLiteral("%1-%2").arg(fromSeconds).arg(toSeconds));
    m_manifest.insert(QStringLiteral("grids"), QStringLiteral("stream-<window>-<generation>/<source>-<name>.bin: GridHeader (magic RH3D, version 1, "
                                                             "type 0 u8, 1 f32 or 2 f16, width, height, channels; 24 bytes, little-endian) then the values, rows packed"));
    writeManifest();
}

bool Recorder::dataWanted() const
{
    const int64_t from = m_dataFromNs.load(std::memory_order_relaxed);
    const int64_t now = steadyNowNs();
    return from >= 0 && now >= from && now <= m_dataToNs.load(std::memory_order_relaxed);
}

void Recorder::gridInPlace(StreamId stream, uint64_t source, const char *name, GridType type, int width, int height, int channels, const void *values,
                           std::function<void()> written)
{
    GridHeader header;
    header.type = type;
    header.width = width;
    header.height = height;
    header.channels = channels;
    Item item;
    item.isEvent = false;
    item.path = QStringLiteral("stream-%1-%2/%3-%4.bin").arg(stream.window).arg(stream.generation).arg(source).arg(QLatin1String(name));
    item.bytes = QByteArray(reinterpret_cast<const char *>(&header), int(sizeof(header)));
    item.inPlace = values;
    item.inPlaceBytes = size_t(std::max(width, 0)) * size_t(std::max(height, 0)) * size_t(std::max(channels, 0)) * gridValueBytes(type);
    item.written = std::move(written);
    {
        std::lock_guard lock(m_mutex);
        if (m_queued + item.size() <= m_queueBytes) {
            m_queued += item.size();
            m_queue.push_back(std::move(item));
            m_wake.notify_one();
            return;
        }
        ++m_counts.droppedData;
        m_counts.droppedBytes += uint64_t(item.inPlaceBytes);
    }
    if (item.written) {
        item.written(); // (dropped: theirs again at once)
    }
}

Recorder::Counts Recorder::counts() const
{
    std::lock_guard lock(m_mutex);
    return m_counts;
}

void Recorder::flush()
{
    std::unique_lock lock(m_mutex);
    m_drained.wait(lock, [this] {
        return m_queue.empty() && !m_writing;
    });
}

void Recorder::run()
{
    FILE *events = std::fopen(QString(m_directory + QStringLiteral("/events.csv")).toLocal8Bit().constData(), "a");
    if (events) {
        std::fputs("steady_ns,stage,window,generation,source,values\n", events);
    }
    QDir dir(m_directory);
    for (;;) {
        Item item;
        bool idle = false;
        {
            std::lock_guard lock(m_mutex);
            idle = m_queue.empty();
        }
        if (idle && events) {
            std::fflush(events); // (never under the mutex: the disk can take its time, nobody waits for it)
        }
        {
            std::unique_lock lock(m_mutex);
            if (m_queue.empty()) {
                m_drained.notify_all();
            }
            m_wake.wait(lock, [this] {
                return m_stop || !m_queue.empty();
            });
            if (m_queue.empty() && m_stop) {
                break;
            }
            item = std::move(m_queue.front());
            m_queue.pop_front();
            m_queued -= item.size();
            m_writing = true;
        }
        bool ok = true;
        if (item.isEvent) {
            ok = events && std::fwrite(item.line.data(), 1, item.line.size(), events) == item.line.size();
        } else {
            dir.mkpath(QFileInfo(item.path).path());
            QFile file(dir.filePath(item.path));
            ok = file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(item.bytes) == item.bytes.size();
            if (item.inPlace) {
                ok = ok && file.write(static_cast<const char *>(item.inPlace), qint64(item.inPlaceBytes)) == qint64(item.inPlaceBytes);
            }
            file.close();
            if (item.written) {
                item.written();
            }
        }
        {
            std::lock_guard lock(m_mutex);
            m_writing = false;
            if (!ok) {
                ++m_counts.writeErrors;
            } else if (item.isEvent) {
                ++m_counts.events;
            } else {
                ++m_counts.data;
                m_counts.dataBytes += uint64_t(item.bytes.size()) + uint64_t(item.inPlaceBytes);
            }
        }
    }
    if (events) {
        if (std::fclose(events) != 0) {
            std::lock_guard lock(m_mutex);
            ++m_counts.writeErrors;
        }
    }
    std::lock_guard lock(m_mutex);
    m_drained.notify_all();
}

void Recorder::markData(StreamId stream, uint64_t source)
{
    std::lock_guard lock(m_dataMutex);
    m_dataSources.insert({stream.key(), source});
}

bool Recorder::dataRecorded(StreamId stream, uint64_t source) const
{
    std::lock_guard lock(m_dataMutex);
    return m_dataSources.count({stream.key(), source}) > 0;
}

} // namespace RiftHome::Video3d

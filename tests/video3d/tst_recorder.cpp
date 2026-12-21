// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "video3d/Recorder.hpp"

#include <QElapsedTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

using namespace RiftHome::Video3d;

class TestRecorder : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! Events in the order given, each with its stream, source and values; data byte for byte in its stream's folder;
    //! what was recorded and how in manifest.json, the counts in summary.json at the end.
    void writesEventsDataAndSummary()
    {
        QTemporaryDir dir;
        const QString run = dir.path() + QStringLiteral("/run");
        const StreamId stream{7, 3};
        {
            Recorder recorder(run, 1 << 20);
            recorder.describe({{QStringLiteral("model"), QStringLiteral("test")}});
            recorder.eventAt(100, "copy", stream, 41, {{"frame", 12}, {"token", 9001}});
            recorder.eventAt(200, "probe", stream, 41);
            recorder.data(stream, 41, "probe", QByteArray("\x01\x02\x03\x00\x05", 5));
            recorder.flush();
            const Recorder::Counts counts = recorder.counts();
            QCOMPARE(counts.events, uint64_t(2));
            QCOMPARE(counts.data, uint64_t(1));
            QCOMPARE(counts.dataBytes, uint64_t(5));
            QCOMPARE(counts.droppedEvents + counts.droppedData + counts.writeErrors, uint64_t(0));
        }
        QFile events(run + QStringLiteral("/events.csv"));
        QVERIFY(events.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = events.readAll().split('\n');
        QCOMPARE(lines.value(0), QByteArray("steady_ns,stage,window,generation,source,values"));
        QCOMPARE(lines.value(1), QByteArray("100,copy,7,3,41,frame=12;token=9001"));
        QCOMPARE(lines.value(2), QByteArray("200,probe,7,3,41,"));
        QFile data(run + QStringLiteral("/stream-7-3/41-probe.bin"));
        QVERIFY(data.open(QIODevice::ReadOnly));
        QCOMPARE(data.readAll(), QByteArray("\x01\x02\x03\x00\x05", 5));
        QFile manifest(run + QStringLiteral("/manifest.json"));
        QVERIFY(manifest.open(QIODevice::ReadOnly));
        QCOMPARE(QJsonDocument::fromJson(manifest.readAll()).object().value(QStringLiteral("model")).toString(), QStringLiteral("test"));
        QFile summary(run + QStringLiteral("/summary.json"));
        QVERIFY(summary.open(QIODevice::ReadOnly));
        const QJsonObject counts = QJsonDocument::fromJson(summary.readAll()).object();
        QCOMPARE(counts.value(QStringLiteral("events")).toInt(), 2);
        QCOMPARE(counts.value(QStringLiteral("droppedData")).toInt(), 0);
    }

    //! Grids only inside the data window; a grid reads back as written; anything else is not a grid.
    void gridsAndTheirWindow()
    {
        QTemporaryDir dir;
        Recorder recorder(dir.path() + QStringLiteral("/run"), 1 << 20);
        QVERIFY(!recorder.dataWanted()); // none asked for
        recorder.setDataWindow(1000.0, 2000.0);
        QVERIFY(!recorder.dataWanted()); // not yet
        recorder.setDataWindow(0.0, 1000.0);
        QVERIFY(recorder.dataWanted());
        const float values[6] = {0.5f, -1.0f, 2.0f, 3.25f, 1e-3f, 7.0f};
        recorder.grid(StreamId{2, 1}, 9, "shift", Recorder::GridType::F32, 3, 2, 1, values);
        recorder.flush();
        QFile file(recorder.directory() + QStringLiteral("/stream-2-1/9-shift.bin"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        Recorder::GridHeader header;
        QByteArray read;
        QVERIFY(Recorder::readGrid(file.readAll(), header, read));
        QCOMPARE(header.width, 3);
        QCOMPARE(header.height, 2);
        QCOMPARE(header.channels, 1);
        QCOMPARE(read, QByteArray(reinterpret_cast<const char *>(values), sizeof(values)));
        QVERIFY(!Recorder::readGrid(QByteArray("RH3D"), header, read));
    }

    //! A grid written from where it is: byte for byte, whoever handed it in told once when it is written; dropped (no room), told
    //! at once. While a large one is being written, nobody else waits: events go into the queue in no time.
    void gridsInPlaceAndNoWaiting()
    {
        QTemporaryDir dir;
        Recorder recorder(dir.path() + QStringLiteral("/run"), size_t(512) << 20);
        std::atomic<int> told{0};
        const std::vector<float> small{1.0f, 2.0f, 3.0f, 4.0f};
        recorder.gridInPlace(StreamId{4, 2}, 8, "decisions", Recorder::GridType::F32, 2, 2, 1, small.data(), [&told] {
            ++told;
        });
        std::vector<uint8_t> large(size_t(256) << 20, 7);
        recorder.gridInPlace(StreamId{4, 2}, 9, "picture", Recorder::GridType::U8, int(large.size() / 4096), 1024, 4, large.data(), [&told] {
            ++told;
        });
        QElapsedTimer timer;
        timer.start();
        qint64 most = 0;
        for (int i = 0; i < 200; ++i) {
            QElapsedTimer one;
            one.start();
            recorder.event("copy", StreamId{4, 2}, uint64_t(100 + i));
            most = std::max(most, one.nsecsElapsed());
        }
        QVERIFY2(most < 5'000'000, qPrintable(QStringLiteral("an event took %1 ms while a large grid was being written").arg(double(most) / 1e6)));
        recorder.flush();
        QCOMPARE(told.load(), 2);
        QFile file(recorder.directory() + QStringLiteral("/stream-4-2/8-decisions.bin"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        Recorder::GridHeader header;
        QByteArray values;
        QVERIFY(Recorder::readGrid(file.readAll(), header, values));
        QCOMPARE(values, QByteArray(reinterpret_cast<const char *>(small.data()), int(small.size() * sizeof(float))));
        Recorder tiny(dir.path() + QStringLiteral("/tiny"), 64);
        bool back = false;
        tiny.gridInPlace(StreamId{1, 0}, 1, "picture", Recorder::GridType::U8, 100, 100, 4, large.data(), [&back] {
            back = true;
        });
        QVERIFY2(back, "dropped: handed back at once");
        QCOMPARE(tiny.counts().droppedData, uint64_t(1));
    }

    //! A queue too small for what comes: dropped and counted, never waited for.
    void dropsWhatDoesNotFitAndCountsIt()
    {
        QTemporaryDir dir;
        Recorder recorder(dir.path() + QStringLiteral("/run"), 16);
        recorder.event("copy", StreamId{1, 0}, 1, {{"frame", 1}}); // a line longer than 16 bytes
        recorder.data(StreamId{1, 0}, 1, "probe", QByteArray(1000, 'x'));
        recorder.flush();
        const Recorder::Counts counts = recorder.counts();
        QCOMPARE(counts.droppedEvents, uint64_t(1));
        QCOMPARE(counts.droppedData, uint64_t(1));
        QCOMPARE(counts.droppedBytes, uint64_t(1000));
        QCOMPARE(counts.events + counts.data, uint64_t(0));
        QVERIFY(!QFile::exists(dir.path() + QStringLiteral("/run/stream-1-0/1-probe.bin")));
    }
};

QTEST_MAIN(TestRecorder)
#include "tst_recorder.moc"

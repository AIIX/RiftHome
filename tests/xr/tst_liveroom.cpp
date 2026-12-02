// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/LiveRoom.hpp"
#include "xr/LiveSurround.hpp"

#include <QPainter>
#include <QtTest>

using namespace RiftHome::Xr;

namespace
{

class Still : public LiveRoomSource
{
public:
    void show(const QJsonObject &) override
    {
    }
    std::optional<LiveRoomPicture> takePicture() override
    {
        return std::nullopt;
    }
    QString takeMessage() override
    {
        return {};
    }
};

} // namespace

class TestLiveRoom : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! A live room shows only when its source is built in and its experimental feature is on: without the feature
    //! nothing of it exists for the user.
    void onlyWithItsFeature()
    {
        QVERIFY(isLiveRoom(QStringLiteral("live:still")));
        QVERIFY(!isLiveRoom(QStringLiteral("/usr/share/rift-home/rooms/lake.hdr")));
        QVERIFY(!liveRoomAvailable(QStringLiteral("live:still"))); // not built in
        registerLiveRoom(QStringLiteral("still"), QStringLiteral("stillness"), [] {
            return std::make_unique<Still>();
        });
        QVERIFY(!liveRoomAvailable(QStringLiteral("live:still"))); // its feature off
        QVERIFY(!makeLiveRoom(QStringLiteral("live:still")));
        setExperimentalFeatures({QStringLiteral("other")});
        QVERIFY(!liveRoomAvailable(QStringLiteral("live:still")));
        setExperimentalFeatures({QStringLiteral("other"), QStringLiteral("stillness")});
        QVERIFY(liveRoomAvailable(QStringLiteral("live:still")));
        QVERIFY(makeLiveRoom(QStringLiteral("live:still")));
        QVERIFY(!makeLiveRoom(QStringLiteral("live:unknown")));
        QCOMPARE(experimentalFeatures(), (QStringList{QStringLiteral("other"), QStringLiteral("stillness")}));
    }

    //! A program of an experimental feature is offered while its feature is on, in the order they registered.
    void experimentalAppsWithTheirFeature()
    {
        registerExperimentalApp(QStringLiteral("test-feature"), {QStringLiteral("org.test.one"), QStringLiteral("One"), QStringLiteral("one"), {}});
        registerExperimentalApp(QStringLiteral("other-feature"), {QStringLiteral("org.test.two"), QStringLiteral("Two"), QStringLiteral("two"), {}});
        registerExperimentalApp(QStringLiteral("test-feature"), {QStringLiteral("org.test.three"), QStringLiteral("Three"), QStringLiteral("three"),
                                                                 [](int size) { return QImage(size, size, QImage::Format_RGBA8888); }});
        setExperimentalFeatures({});
        QVERIFY(experimentalApps().empty());
        setExperimentalFeatures({QStringLiteral("test-feature")});
        const std::vector<ExperimentalApp> on = experimentalApps();
        QCOMPARE(on.size(), size_t(2));
        QCOMPARE(on[0].id, QStringLiteral("org.test.one"));
        QCOMPARE(on[1].program, QStringLiteral("three"));
        QVERIFY(!on[0].icon);
        QCOMPARE(on[1].icon(16).size(), QSize(16, 16));
        setExperimentalFeatures({});
    }

    /*!
     * The live view's glow: the colours at its picture's edges where those edges are (above it a red top's, below it a
     * blue bottom's), fading out to black away from it (behind the head: black); nothing in it but colour.
     */
    void glowIsTheEdgesColoursFadingOut()
    {
        QImage picture(160, 90, QImage::Format_RGBA8888);
        picture.fill(QColor(0, 0, 200));
        QPainter(&picture).fillRect(0, 0, 160, 45, QColor(200, 0, 0));
        const QImage glow = liveViewGlow(picture, 90.0f, 25.0f, 512);
        QCOMPARE(glow.size(), QSize(512, 256));
        const auto at = [&glow](float lonDeg, float latDeg) {
            return glow.pixelColor(std::clamp(int((lonDeg / 360.0f + 0.5f) * 512), 0, 511), std::clamp(int((0.5f - latDeg / 180.0f) * 256), 0, 255));
        };
        const QColor above = at(0.0f, 35.0f), below = at(0.0f, -35.0f);
        QVERIFY2(above.red() > 40 && above.red() > 3 * above.blue(), qPrintable(above.name()));
        QVERIFY2(below.blue() > 40 && below.blue() > 3 * below.red(), qPrintable(below.name()));
        const QColor further = at(0.0f, 70.0f);
        QVERIFY(further.red() < above.red()); // fading out
        const QColor behind = at(180.0f, 0.0f);
        QVERIFY2(behind.red() < 8 && behind.blue() < 8, qPrintable(behind.name()));
    }
};

QTEST_GUILESS_MAIN(TestLiveRoom)
#include "tst_liveroom.moc"

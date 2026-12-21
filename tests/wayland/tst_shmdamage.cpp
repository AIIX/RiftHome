// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "wayland/ShmDamage.hpp"

#include <QTest>

using RiftHome::Wayland::ShmDamage;

class TestShmDamage : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! The first picture, and any after the XR side lost its own: all of it.
    void firstIsFull()
    {
        ShmDamage d;
        d.commit(QRect(10, 10, 20, 20), QSize(1000, 800), 1);
        QVERIFY(d.toSend(0).isEmpty());
    }

    //! Pictures the XR side never took: their damage is still sent (the union since the one it took), never less.
    void skippedPicturesKeepTheirDamage()
    {
        ShmDamage d;
        const uint64_t first = d.commit(QRect(0, 0, 1000, 800), QSize(1000, 800), 1);
        d.commit(QRect(10, 10, 20, 20), QSize(1000, 800), 1); // never taken
        d.commit(QRect(500, 400, 30, 10), QSize(1000, 800), 1);
        QCOMPARE(d.toSend(first), QRect(10, 10, 520, 400));
        QCOMPARE(d.toSend(3), QRect(0, 0, 1, 1)); // the latest consumed: nothing new
    }

    //! Nothing changed since the consumed one: one pixel (a valid, tiny copy), not all of it.
    void nothingNew()
    {
        ShmDamage d;
        d.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        const uint64_t s = d.commit(QRect(), QSize(100, 100), 1);
        QCOMPARE(d.toSend(s - 1), QRect(0, 0, 1, 1));
    }

    //! A new size or format: all of it, also for an XR side that had consumed an older picture.
    void sizeOrFormatChangeIsFull()
    {
        ShmDamage d;
        const uint64_t s = d.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        d.commit(QRect(0, 0, 5, 5), QSize(120, 100), 1);
        QVERIFY(d.toSend(s).isEmpty());
        const uint64_t t = d.commit(QRect(0, 0, 5, 5), QSize(120, 100), 1);
        QCOMPARE(d.toSend(t - 1), QRect(0, 0, 5, 5));
        d.commit(QRect(0, 0, 5, 5), QSize(120, 100), 2);
        QVERIFY(d.toSend(t).isEmpty());
    }

    //! The history no longer reaching back to the consumed one, or most of it changed: all of it.
    void lostHistoryOrMostChangedIsFull()
    {
        ShmDamage d;
        const uint64_t s = d.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        for (std::size_t i = 0; i < ShmDamage::kHistory + 2; ++i) {
            d.commit(QRect(0, 0, 2, 2), QSize(100, 100), 1);
        }
        QVERIFY(d.toSend(s).isEmpty());
        ShmDamage e;
        const uint64_t f = e.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        e.commit(QRect(0, 0, 80, 80), QSize(100, 100), 1);
        QVERIFY(e.toSend(f).isEmpty()); // 64 % of it
        e.commit(QRect(0, 0, 50, 50), QSize(100, 100), 1);
        QVERIFY(e.toSend(f + 1).isEmpty() == false);
    }

    //! Damage past the picture's edge is clipped to it.
    void clipped()
    {
        ShmDamage d;
        const uint64_t s = d.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        d.commit(QRect(90, 90, 50, 50), QSize(100, 100), 1);
        QCOMPARE(d.toSend(s), QRect(90, 90, 10, 10));
    }

    //! Pictures that went another way (dmabufs) in between: the next shared-memory one is full.
    void forgottenIsFull()
    {
        ShmDamage d;
        const uint64_t s = d.commit(QRect(0, 0, 100, 100), QSize(100, 100), 1);
        d.forget();
        d.commit(QRect(0, 0, 2, 2), QSize(100, 100), 1);
        QVERIFY(d.toSend(s).isEmpty());
        const uint64_t t = d.commit(QRect(5, 5, 2, 2), QSize(100, 100), 1);
        d.commit(QRect(8, 8, 2, 2), QSize(100, 100), 1);
        QCOMPARE(d.toSend(t), QRect(8, 8, 2, 2));
    }
};

QTEST_GUILESS_MAIN(TestShmDamage)
#include "tst_shmdamage.moc"

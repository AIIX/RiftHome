// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QRect>
#include <QSize>

#include <cstdint>
#include <deque>
#include <utility>

namespace RiftHome::Wayland
{

/*!
 * Which part of a shared-memory surface's picture to hand to the XR side: only what changed since the picture the XR
 * side last uploaded (a CPU-drawn app's whole 4K picture on every commit was copied twice on Rift Home's threads). The
 * XR side keeps only the newest picture of a surface, so pictures it never took are not "seen": what is sent is the union
 * of every commit's damage since the last one it took (consumed), never less. Full: the first picture, after a change of
 * size or format, when the history no longer reaches back to the consumed one, or when most of the picture changed.
 */
class ShmDamage
{
public:
    //! Commits kept: a surface whose pictures the XR side has not taken for this many gets a full one again.
    static constexpr std::size_t kHistory = 64;

    //! A commit with @p damage (buffer pixels) of a @p size picture in @p format; returns its serial.
    uint64_t commit(QRect damage, QSize size, uint32_t format)
    {
        if (size != m_size || format != m_format) {
            m_history.clear();
            m_size = size;
            m_format = format;
            m_fullFrom = m_serial + 1; // nothing before this one can be built on
        }
        ++m_serial;
        m_history.emplace_back(m_serial, damage.intersected(QRect(QPoint(0, 0), size)));
        while (m_history.size() > kHistory) {
            m_history.pop_front();
        }
        return m_serial;
    }

    //! Commits so far no longer known (the surface's pictures went another way, as dmabufs): the next one is full.
    void forget()
    {
        m_history.clear();
        m_size = QSize();
        m_format = 0;
    }

    /*!
     * What the latest commit's picture must carry for an XR side whose last uploaded picture is @p consumed (0: none, or
     * it lost it): an empty rect for all of it, else the changed part.
     */
    QRect toSend(uint64_t consumed) const
    {
        const QRect all(QPoint(0, 0), m_size);
        if (consumed == 0 || consumed < m_fullFrom || m_history.empty() || consumed + 1 < m_history.front().first) {
            return QRect(); // full
        }
        QRect box;
        for (const auto &[serial, rect] : m_history) {
            if (serial > consumed) {
                box = box.united(rect);
            }
        }
        if (box.isEmpty()) {
            return QRect(QPoint(0, 0), QSize(1, 1)); // nothing changed (a commit without damage): one pixel
        }
        // Most of it changed: all of it (one copy, no box arithmetic).
        if (qint64(box.width()) * box.height() * 10 >= qint64(all.width()) * all.height() * 6) {
            return QRect();
        }
        return box;
    }

private:
    uint64_t m_serial = 0;
    uint64_t m_fullFrom = 1;
    QSize m_size;
    uint32_t m_format = 0;
    std::deque<std::pair<uint64_t, QRect>> m_history;
};

} // namespace RiftHome::Wayland

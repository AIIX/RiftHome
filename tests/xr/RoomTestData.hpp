// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
// Room packages made in tests: .glb files, ZIP archives, Radiance HDR pictures.
#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace RoomTestData
{

//! A .glb from a JSON object and its binary chunk.
inline QByteArray glb(const QJsonObject &json, const QByteArray &bin)
{
    QByteArray text = QJsonDocument(json).toJson(QJsonDocument::Compact);
    while (text.size() % 4) {
        text.append(' ');
    }
    QByteArray data = bin;
    while (data.size() % 4) {
        data.append('\0');
    }
    QByteArray out;
    const auto u32 = [&out](quint32 v) {
        out.append(reinterpret_cast<const char *>(&v), 4);
    };
    u32(0x46546C67);
    u32(2);
    u32(quint32(12 + 8 + text.size() + (data.isEmpty() ? 0 : 8 + data.size())));
    u32(quint32(text.size()));
    u32(0x4E4F534A);
    out.append(text);
    if (!data.isEmpty()) {
        u32(quint32(data.size()));
        u32(0x004E4942);
        out.append(data);
    }
    return out;
}

//! Builds a binary chunk with accessors over it.
struct Builder {
    QByteArray bin;
    QJsonArray views;
    QJsonArray accessors;
    int floats(const std::vector<float> &values, const char *type, bool minMax = false)
    {
        while (bin.size() % 4) {
            bin.append('\0');
        }
        const qsizetype offset = bin.size();
        bin.append(reinterpret_cast<const char *>(values.data()), qsizetype(values.size() * 4));
        views.append(QJsonObject{{"buffer", 0}, {"byteOffset", offset}, {"byteLength", qint64(values.size() * 4)}});
        const int n = QByteArray(type) == "SCALAR" ? 1 : QByteArray(type) == "VEC2" ? 2 : QByteArray(type) == "VEC3" ? 3 : 4;
        QJsonObject a{{"bufferView", views.size() - 1}, {"componentType", 5126}, {"count", qint64(values.size()) / n}, {"type", type}};
        if (minMax) {
            QJsonArray lo, hi;
            for (int c = 0; c < n; ++c) {
                float l = 1e30f, h = -1e30f;
                for (size_t i = size_t(c); i < values.size(); i += size_t(n)) {
                    l = std::min(l, values[i]);
                    h = std::max(h, values[i]);
                }
                lo.append(l);
                hi.append(h);
            }
            a.insert("min", lo);
            a.insert("max", hi);
        }
        accessors.append(a);
        return int(accessors.size() - 1);
    }
    int indices(const std::vector<quint16> &values)
    {
        while (bin.size() % 4) {
            bin.append('\0');
        }
        const qsizetype offset = bin.size();
        bin.append(reinterpret_cast<const char *>(values.data()), qsizetype(values.size() * 2));
        views.append(QJsonObject{{"buffer", 0}, {"byteOffset", offset}, {"byteLength", qint64(values.size() * 2)}});
        accessors.append(QJsonObject{{"bufferView", views.size() - 1}, {"componentType", 5123}, {"count", qint64(values.size())}, {"type", "SCALAR"}});
        return int(accessors.size() - 1);
    }
    QJsonObject json(QJsonObject rest) const
    {
        rest.insert("asset", QJsonObject{{"version", "2.0"}});
        rest.insert("buffers", QJsonArray{QJsonObject{{"byteLength", bin.size()}}});
        rest.insert("bufferViews", views);
        rest.insert("accessors", accessors);
        return rest;
    }
};

//! A ZIP of @p files, each stored or deflated.
inline QByteArray zip(const std::vector<std::pair<QString, QByteArray>> &files, bool deflate)
{
    QByteArray out, directory;
    const auto u16 = [](QByteArray &b, quint16 v) {
        b.append(reinterpret_cast<const char *>(&v), 2);
    };
    const auto u32 = [](QByteArray &b, quint32 v) {
        b.append(reinterpret_cast<const char *>(&v), 4);
    };
    for (const auto &[name, data] : files) {
        QByteArray body = data;
        if (deflate) {
            z_stream z{};
            deflateInit2(&z, 6, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
            body.resize(qsizetype(deflateBound(&z, uLong(data.size()))));
            z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(data.constData()));
            z.avail_in = uInt(data.size());
            z.next_out = reinterpret_cast<Bytef *>(body.data());
            z.avail_out = uInt(body.size());
            ::deflate(&z, Z_FINISH);
            body.resize(qsizetype(z.total_out));
            deflateEnd(&z);
        }
        const quint32 crc = quint32(crc32(0, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size())));
        const QByteArray utf8 = name.toUtf8();
        const auto offset = quint32(out.size());
        u32(out, 0x04034b50);
        u16(out, 20);
        u16(out, 0);
        u16(out, deflate ? 8 : 0);
        u16(out, 0);
        u16(out, 0);
        u32(out, crc);
        u32(out, quint32(body.size()));
        u32(out, quint32(data.size()));
        u16(out, quint16(utf8.size()));
        u16(out, 0);
        out.append(utf8);
        out.append(body);
        u32(directory, 0x02014b50);
        u16(directory, 20);
        u16(directory, 20);
        u16(directory, 0);
        u16(directory, deflate ? 8 : 0);
        u16(directory, 0);
        u16(directory, 0);
        u32(directory, crc);
        u32(directory, quint32(body.size()));
        u32(directory, quint32(data.size()));
        u16(directory, quint16(utf8.size()));
        u16(directory, 0);
        u16(directory, 0);
        u16(directory, 0);
        u16(directory, 0);
        u32(directory, 0);
        u32(directory, offset);
        directory.append(utf8);
    }
    const auto directoryOffset = quint32(out.size());
    out.append(directory);
    u32(out, 0x06054b50);
    u16(out, 0);
    u16(out, 0);
    u16(out, quint16(files.size()));
    u16(out, quint16(files.size()));
    u32(out, quint32(directory.size()));
    u32(out, directoryOffset);
    u16(out, 0);
    return out;
}

//! A tiny Radiance HDR picture (flat RGBE rows).
inline QByteArray hdr(int width, int height, float value)
{
    QByteArray out = QStringLiteral("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %1 +X %2\n").arg(height).arg(width).toLatin1();
    int exponent = 0;
    const float mantissa = std::frexp(value, &exponent);
    const char rgbe[4] = {char(uint8_t(mantissa * 256.0f)), char(uint8_t(mantissa * 256.0f)), char(uint8_t(mantissa * 256.0f)), char(uint8_t(exponent + 128))};
    for (int i = 0; i < width * height; ++i) {
        out.append(rgbe, 4);
    }
    return out;
}

} // namespace RoomTestData

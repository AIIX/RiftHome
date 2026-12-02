// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/RoomPackage.hpp"
#include "spatial/SpatialLayout.hpp"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace RiftHome::Room
{

namespace
{

constexpr quint32 kEndOfDirectory = 0x06054b50;
constexpr quint32 kDirectoryEntry = 0x02014b50;
constexpr quint32 kLocalHeader = 0x04034b50;

//! Little-endian numbers in a ZIP's headers (the caller has checked the bytes are there).
quint16 u16(const QByteArray &b, qsizetype at)
{
    return quint16(uchar(b[at]) | (uchar(b[at + 1]) << 8));
}

quint32 u32(const QByteArray &b, qsizetype at)
{
    return quint32(u16(b, at)) | (quint32(u16(b, at + 2)) << 16);
}

} // namespace

bool ZipArchive::open(const QString &path, QString *error)
{
    m_path = path;
    m_entries.clear();
    const auto fail = [error](const QString &why) {
        if (error) {
            *error = why;
        }
        return false;
    };
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return fail(QStringLiteral("cannot be opened"));
    }
    const qint64 size = file.size();
    // The end of the central directory: in the last 22 bytes and a comment of up to 64 KB.
    const qint64 tail = std::min<qint64>(size, 22 + 65535);
    file.seek(size - tail);
    const QByteArray end = file.read(tail);
    qsizetype at = -1;
    for (qsizetype i = end.size() - 22; i >= 0; --i) {
        if (u32(end, i) == kEndOfDirectory) {
            at = i;
            break;
        }
    }
    if (at < 0) {
        return fail(QStringLiteral("is not a ZIP archive"));
    }
    const quint16 count = u16(end, at + 10);
    const quint32 directorySize = u32(end, at + 12);
    const quint32 directoryOffset = u32(end, at + 16);
    if (count == 0xFFFF || directoryOffset == 0xFFFFFFFF || qint64(directoryOffset) + directorySize > size) {
        return fail(QStringLiteral("is a ZIP64 archive or damaged (a room's files are well under 4 GB)"));
    }
    file.seek(directoryOffset);
    const QByteArray directory = file.read(directorySize);
    qsizetype p = 0;
    for (int i = 0; i < count; ++i) {
        if (p + 46 > directory.size() || u32(directory, p) != kDirectoryEntry) {
            return fail(QStringLiteral("its directory is damaged"));
        }
        const quint16 flags = u16(directory, p + 8);
        Entry entry;
        entry.method = u16(directory, p + 10);
        entry.crc = u32(directory, p + 16);
        entry.compressedSize = u32(directory, p + 20);
        entry.size = u32(directory, p + 24);
        const quint16 nameLength = u16(directory, p + 28), extraLength = u16(directory, p + 30), commentLength = u16(directory, p + 32);
        entry.header = u32(directory, p + 42);
        if (p + 46 + nameLength > directory.size()) {
            return fail(QStringLiteral("its directory is damaged"));
        }
        const QString name = QString::fromUtf8(directory.mid(p + 46, nameLength));
        if (flags & 1) {
            return fail(QStringLiteral("%1 is encrypted").arg(name));
        }
        if (entry.method != 0 && entry.method != 8) {
            return fail(QStringLiteral("%1 is compressed in a way this does not read (stored and deflated are)").arg(name));
        }
        m_entries.insert(name, entry);
        p += 46 + nameLength + extraLength + commentLength;
    }
    return true;
}

std::optional<QByteArray> ZipArchive::read(const QString &name, QString *error, qsizetype prefix) const
{
    const auto fail = [&](const QString &why) -> std::optional<QByteArray> {
        if (error) {
            *error = QStringLiteral("%1: %2").arg(name, why);
        }
        return std::nullopt;
    };
    const auto it = m_entries.constFind(name);
    if (it == m_entries.constEnd()) {
        return fail(QStringLiteral("not in the package"));
    }
    const Entry &entry = *it;
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly) || !file.seek(entry.header)) {
        return fail(QStringLiteral("cannot be read"));
    }
    const QByteArray header = file.read(30);
    if (header.size() != 30 || u32(header, 0) != kLocalHeader) {
        return fail(QStringLiteral("its header is damaged"));
    }
    file.seek(entry.header + 30 + u16(header, 26) + u16(header, 28));
    const qsizetype wanted = prefix >= 0 ? std::min<qsizetype>(prefix, entry.size) : qsizetype(entry.size);
    QByteArray out;
    if (entry.method == 0) {
        out = file.read(wanted);
        if (out.size() != wanted) {
            return fail(QStringLiteral("is cut short"));
        }
    } else {
        z_stream z{};
        if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
            return fail(QStringLiteral("cannot be inflated"));
        }
        out.resize(wanted);
        z.next_out = reinterpret_cast<Bytef *>(out.data());
        z.avail_out = uInt(wanted);
        qint64 left = entry.compressedSize;
        int status = Z_OK;
        while (z.avail_out > 0 && status != Z_STREAM_END) {
            const QByteArray chunk = file.read(std::min<qint64>(left, 4 << 20));
            if (chunk.isEmpty()) {
                break;
            }
            left -= chunk.size();
            z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(chunk.constData()));
            z.avail_in = uInt(chunk.size());
            while (z.avail_in > 0 && z.avail_out > 0) {
                status = inflate(&z, Z_NO_FLUSH);
                if (status == Z_STREAM_END) {
                    break;
                }
                if (status != Z_OK) {
                    inflateEnd(&z);
                    return fail(QStringLiteral("its data is damaged"));
                }
            }
        }
        const qsizetype got = qsizetype(wanted) - qsizetype(z.avail_out);
        inflateEnd(&z);
        if (got != wanted) {
            return fail(QStringLiteral("is cut short"));
        }
    }
    if (prefix < 0 && crc32(0, reinterpret_cast<const Bytef *>(out.constData()), uInt(out.size())) != entry.crc) {
        return fail(QStringLiteral("its data is damaged (checksum)"));
    }
    return out;
}

namespace
{

std::optional<Manifest> readManifest(const ZipArchive &zip, QString *error)
{
    const auto bytes = zip.read(QStringLiteral("room.json"), error);
    if (!bytes) {
        return std::nullopt;
    }
    QJsonParseError parseError;
    const QJsonObject o = QJsonDocument::fromJson(*bytes, &parseError).object();
    if (parseError.error != QJsonParseError::NoError) {
        if (error) {
            *error = QStringLiteral("room.json: %1").arg(parseError.errorString());
        }
        return std::nullopt;
    }
    if (o.contains(QStringLiteral("format")) && o.value(QStringLiteral("format")).toString() != QLatin1String("rifthome-room")) {
        if (error) {
            *error = QStringLiteral("room.json is not a Rift Home room's");
        }
        return std::nullopt;
    }
    if (o.value(QStringLiteral("version")).toInt(1) > 1) {
        if (error) {
            *error = QStringLiteral("a newer kind of room (version %1): update Rift Home").arg(o.value(QStringLiteral("version")).toInt());
        }
        return std::nullopt;
    }
    Manifest m;
    m.name = o.value(QStringLiteral("name")).toString();
    m.eyeHeight = float(std::clamp(o.value(QStringLiteral("eyeHeight")).toDouble(1.2), 0.3, 3.0));
    m.sky = o.value(QStringLiteral("sky")).toString(m.sky);
    m.scene = o.value(QStringLiteral("scene")).toString(m.scene);
    return m;
}

float srgbToLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

uint8_t linearToSrgb8(float c)
{
    c = std::clamp(c, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return uint8_t(std::lround(s * 255.0f));
}

//! The share of a level's pixels whose alpha, times @p scale, reaches @p cutoff.
float coverage(const QByteArray &rgba, float cutoff, float scale)
{
    const auto *p = reinterpret_cast<const uint8_t *>(rgba.constData());
    const size_t pixels = size_t(rgba.size()) / 4;
    size_t covered = 0;
    for (size_t i = 0; i < pixels; ++i) {
        covered += float(p[i * 4 + 3]) / 255.0f * scale >= cutoff;
    }
    return pixels ? float(covered) / float(pixels) : 0.0f;
}

} // namespace

uint32_t packRgb9e5(float r, float g, float b)
{
    constexpr int kMantissa = 9, kBias = 15, kMaxExponent = 31;
    constexpr float kMax = float(((1 << kMantissa) - 1)) / float(1 << kMantissa) * float(1 << (kMaxExponent - kBias));
    const float rc = std::clamp(std::isfinite(r) ? r : 0.0f, 0.0f, kMax);
    const float gc = std::clamp(std::isfinite(g) ? g : 0.0f, 0.0f, kMax);
    const float bc = std::clamp(std::isfinite(b) ? b : 0.0f, 0.0f, kMax);
    const float maxc = std::max({rc, gc, bc});
    if (maxc <= 0.0f) {
        return 0;
    }
    int exponent = std::max(-kBias - 1, int(std::floor(std::log2(maxc)))) + 1 + kBias;
    float denominator = std::exp2(float(exponent - kBias - kMantissa));
    if (int(std::floor(maxc / denominator + 0.5f)) == (1 << kMantissa)) {
        ++exponent;
        denominator *= 2.0f;
    }
    const auto m = [denominator](float v) {
        return uint32_t(std::min(511.0f, std::floor(v / denominator + 0.5f)));
    };
    return m(rc) | (m(gc) << 9) | (m(bc) << 18) | (uint32_t(exponent) << 27);
}

ImageLevels mipLevels(const QImage &source, bool srgb, bool normalMap, bool alphaTested, float alphaCutoff)
{
    ImageLevels out;
    const QImage image = source.convertToFormat(QImage::Format_RGBA8888);
    out.width = image.width();
    out.height = image.height();
    out.srgb = srgb;
    QByteArray level(qsizetype(out.width) * out.height * 4, Qt::Uninitialized);
    for (int y = 0; y < out.height; ++y) {
        std::memcpy(level.data() + qsizetype(y) * out.width * 4, image.constScanLine(y), size_t(out.width) * 4);
    }
    out.levels.push_back(level);
    float lut[256];
    for (int i = 0; i < 256; ++i) {
        lut[i] = srgb ? srgbToLinear(float(i) / 255.0f) : float(i) / 255.0f;
    }
    const float wantedCoverage = alphaTested ? coverage(level, alphaCutoff, 1.0f) : 0.0f;
    int w = out.width, h = out.height;
    while (w > 1 || h > 1) {
        const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        const auto *src = reinterpret_cast<const uint8_t *>(out.levels.back().constData());
        QByteArray next(qsizetype(nw) * nh * 4, Qt::Uninitialized);
        auto *dst = reinterpret_cast<uint8_t *>(next.data());
        for (int y = 0; y < nh; ++y) {
            for (int x = 0; x < nw; ++x) {
                float sum[4] = {0, 0, 0, 0};
                float alphaWeight = 0.0f;
                int taps = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        const int sx = std::min(x * 2 + dx, w - 1), sy = std::min(y * 2 + dy, h - 1);
                        const uint8_t *p = src + (size_t(sy) * size_t(w) + size_t(sx)) * 4;
                        const float a = float(p[3]) / 255.0f;
                        if (normalMap) {
                            for (int c = 0; c < 3; ++c) {
                                sum[c] += float(p[c]) / 255.0f * 2.0f - 1.0f;
                            }
                        } else {
                            // Colour weighted by alpha: see-through texels' colour does not bleed in (dark fringes).
                            const float wgt = srgb ? std::max(a, 1e-4f) : 1.0f;
                            for (int c = 0; c < 3; ++c) {
                                sum[c] += lut[p[c]] * wgt;
                            }
                            alphaWeight += wgt;
                        }
                        sum[3] += a;
                        ++taps;
                    }
                }
                uint8_t *q = dst + (size_t(y) * size_t(nw) + size_t(x)) * 4;
                if (normalMap) {
                    float n[3] = {sum[0], sum[1], sum[2]};
                    const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    for (int c = 0; c < 3; ++c) {
                        q[c] = uint8_t(std::lround(std::clamp((l > 1e-6f ? n[c] / l : (c == 2 ? 1.0f : 0.0f)) * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                    }
                } else {
                    for (int c = 0; c < 3; ++c) {
                        const float v = sum[c] / std::max(alphaWeight, 1e-6f);
                        q[c] = srgb ? linearToSrgb8(v) : uint8_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
                    }
                }
                q[3] = uint8_t(std::lround(std::clamp(sum[3] / float(taps), 0.0f, 1.0f) * 255.0f));
            }
        }
        if (alphaTested && wantedCoverage > 0.0f) {
            // The alpha scale that keeps the level's coverage at the full picture's.
            float lo = 0.0f, hi = 4.0f;
            for (int i = 0; i < 12; ++i) {
                const float mid = (lo + hi) / 2.0f;
                (coverage(next, alphaCutoff, mid) < wantedCoverage ? lo : hi) = mid;
            }
            const float scale = hi; // the least that reaches it
            for (qsizetype i = 3; i < next.size(); i += 4) {
                dst[i] = uint8_t(std::min(255.0f, std::round(float(dst[i]) * scale)));
            }
        }
        out.levels.push_back(next);
        w = nw;
        h = nh;
    }
    return out;
}

Summary summarize(const QString &path)
{
    Summary s;
    ZipArchive zip;
    if (!zip.open(path, nullptr)) {
        return s;
    }
    const auto manifest = readManifest(zip, nullptr);
    if (!manifest) {
        return s;
    }
    s.name = manifest->name;
    // The scene's JSON is its first chunk: read only as far as it.
    if (const auto head = zip.read(manifest->scene, nullptr, 20); head && head->size() == 20) {
        const quint32 jsonLength = u32(*head, 12);
        if (const auto start = zip.read(manifest->scene, nullptr, 20 + qsizetype(jsonLength))) {
            const QJsonObject json = QJsonDocument::fromJson(start->mid(20)).object();
            s.motion = !json.value(QStringLiteral("animations")).toArray().isEmpty();
        }
    }
    s.valid = zip.contains(manifest->sky);
    return s;
}

QImage preview(const QString &path)
{
    ZipArchive zip;
    if (!zip.open(path, nullptr)) {
        return {};
    }
    const auto bytes = zip.read(QStringLiteral("preview.jpg"), nullptr);
    return bytes ? QImage::fromData(*bytes) : QImage();
}

std::optional<PreparedRoom> prepare(const QString &path, QString *error)
{
    const auto fail = [error](const QString &why) -> std::optional<PreparedRoom> {
        if (error) {
            *error = why;
        }
        return std::nullopt;
    };
    ZipArchive zip;
    QString why;
    if (!zip.open(path, &why)) {
        return fail(why);
    }
    const auto manifest = readManifest(zip, &why);
    if (!manifest) {
        return fail(why);
    }
    PreparedRoom room;
    room.manifest = *manifest;
    room.floorY = -manifest->eyeHeight;
    {
        const auto bytes = zip.read(manifest->sky, &why);
        if (!bytes) {
            return fail(why);
        }
        auto sky = Graphics::parseRadianceHdr(*bytes);
        if (!sky) {
            return fail(QStringLiteral("%1 is not a Radiance HDR picture this reads").arg(manifest->sky));
        }
        room.sky = std::move(*sky);
    }
    if (zip.contains(manifest->scene)) {
        const auto bytes = zip.read(manifest->scene, &why);
        if (!bytes) {
            return fail(why);
        }
        auto scene = Scene::fromGlb(*bytes, &why);
        if (!scene) {
            return fail(QStringLiteral("%1: %2").arg(manifest->scene, why));
        }
        room.scene = std::move(*scene);
    }
    room.notes = room.scene.notes;
    room.notes << room.scene.keepMotionComfortable();
    // Windows stay in front of the nearest solid thing that rises above the height they keep over the floor (the
    // ground and water are below them): a rock rising just above it in front of a window would otherwise hide the
    // window's lower edge while being drawn under it.
    room.nearest = room.scene.nearestAbove(room.floorY + Spatial::SpatialLayout::kFloorMargin);

    // The pictures, with their mip levels.
    for (const Image &image : room.scene.images) {
        bool normalMap = false;
        for (const Material &m : room.scene.materials) {
            if (m.normalTexture.texture >= 0 && room.scene.textures[size_t(m.normalTexture.texture)].image == int(&image - room.scene.images.data())) {
                normalMap = true;
            }
        }
        room.images.push_back(mipLevels(image.image, image.use == ImageUse::Colour, normalMap, image.alphaTested, image.alphaCutoff));
    }
    for (Image &image : room.scene.images) {
        image.image = QImage(); // the levels hold it now
    }

    // The sky's light for reflections and ambient light: its highlights rolled off as the sky layer shows them.
    {
        const Graphics::HdrImage &hdr = room.sky;
        SkyLighting &sky = room.skyLighting;
        sky.width = hdr.width;
        sky.height = hdr.height;
        std::vector<float> level(size_t(hdr.width) * size_t(hdr.height) * 3);
        for (size_t i = 0; i < level.size(); ++i) {
            level[i] = Graphics::highlightShoulder(hdr.rgb[i], kSkyHighlightLimit);
        }
        int w = hdr.width, h = hdr.height;
        bool lightMeasured = false;
        while (true) {
            std::vector<uint32_t> packed(size_t(w) * size_t(h));
            for (size_t i = 0; i < packed.size(); ++i) {
                packed[i] = packRgb9e5(level[i * 3], level[i * 3 + 1], level[i * 3 + 2]);
            }
            sky.levels.push_back(std::move(packed));
            if (w <= 512 && !lightMeasured) {
                lightMeasured = true;
                // Spherical harmonics of the sky (radiance), times each band's cosine factor over pi: the diffuse light.
                double sh[9][3] = {};
                const double dTheta = 2.0 * M_PI / w, dPhi = M_PI / h;
                for (int y = 0; y < h; ++y) {
                    const double phi = M_PI / 2.0 - (y + 0.5) * dPhi; // latitude
                    const double weight = std::cos(phi) * dTheta * dPhi;
                    for (int x = 0; x < w; ++x) {
                        const double theta = ((x + 0.5) / w - 0.5) * 2.0 * M_PI;
                        const double dx = std::sin(theta) * std::cos(phi), dy = std::sin(phi), dz = -std::cos(theta) * std::cos(phi);
                        const double basis[9] = {0.282095,       0.488603 * dy,      0.488603 * dz, 0.488603 * dx,
                                                 1.092548 * dx * dy, 1.092548 * dy * dz, 0.315392 * (3 * dz * dz - 1),
                                                 1.092548 * dx * dz, 0.546274 * (dx * dx - dy * dy)};
                        const float *c = &level[(size_t(y) * size_t(w) + size_t(x)) * 3];
                        for (int k = 0; k < 9; ++k) {
                            for (int ch = 0; ch < 3; ++ch) {
                                sh[k][ch] += basis[k] * c[ch] * weight;
                            }
                        }
                    }
                }
                const double band[9] = {1.0, 2.0 / 3.0, 2.0 / 3.0, 2.0 / 3.0, 0.25, 0.25, 0.25, 0.25, 0.25}; // A_l / pi
                for (int k = 0; k < 9; ++k) {
                    for (int ch = 0; ch < 3; ++ch) {
                        sky.irradiance[size_t(k * 3 + ch)] = float(sh[k][ch] * band[k]);
                    }
                }
            }
            if (w == 1 && h == 1) {
                break;
            }
            const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
            std::vector<float> next(size_t(nw) * size_t(nh) * 3);
            for (int y = 0; y < nh; ++y) {
                for (int x = 0; x < nw; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        float sum = 0.0f;
                        for (int dy = 0; dy < 2; ++dy) {
                            for (int dx = 0; dx < 2; ++dx) {
                                const int sx = std::min(x * 2 + dx, w - 1), sy = std::min(y * 2 + dy, h - 1);
                                sum += level[(size_t(sy) * size_t(w) + size_t(sx)) * 3 + size_t(c)];
                            }
                        }
                        next[(size_t(y) * size_t(nw) + size_t(x)) * 3 + size_t(c)] = sum / 4.0f;
                    }
                }
            }
            level = std::move(next);
            w = nw;
            h = nh;
        }
    }
    return room;
}

} // namespace RiftHome::Room

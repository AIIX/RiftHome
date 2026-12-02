// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "graphics/RadianceHdr.hpp"
#include "xr/RoomScene.hpp"

#include <QByteArray>
#include <QHash>
#include <QImage>
#include <QString>
#include <QStringList>

#include <array>
#include <optional>
#include <vector>

namespace RiftHome::Room
{

/*!
 * A room package (.riftroom): a ZIP holding room.json, sky.hdr (the far, still background, linear HDR), scene.glb
 * (everything nearer, standard glTF) and preview.jpg. Data only.
 */

//! The sky's highlights roll off towards this (times white), as the room's picture is shown (about 2000 nits).
constexpr float kSkyHighlightLimit = 25.0f;

//! A ZIP archive's files, stored or deflated, read from the file as they are asked for.
class ZipArchive
{
public:
    bool open(const QString &path, QString *error);
    QStringList names() const
    {
        return m_entries.keys();
    }
    bool contains(const QString &name) const
    {
        return m_entries.contains(name);
    }
    //! A file's bytes (checked against its CRC); only its first @p prefix bytes when given (not checked).
    std::optional<QByteArray> read(const QString &name, QString *error, qsizetype prefix = -1) const;

private:
    struct Entry {
        qint64 header = 0; //!< its local header's offset
        quint32 compressedSize = 0;
        quint32 size = 0;
        quint32 crc = 0;
        quint16 method = 0;
    };
    QString m_path;
    QHash<QString, Entry> m_entries;
};

struct Manifest {
    QString name;
    float eyeHeight = 1.2f; //!< metres from the floor to the eyes, the scene's origin
    QString sky = QStringLiteral("sky.hdr");
    QString scene = QStringLiteral("scene.glb");
};

//! What the room list shows about a package without opening its pictures.
struct Summary {
    bool valid = false;
    QString name;
    bool motion = false; //!< its scene has animations
};
Summary summarize(const QString &path);
//! Its preview.jpg (null without one).
QImage preview(const QString &path);

//! A picture's mip levels as the GPU takes them: RGBA8, each half the one before (at least 1 pixel).
struct ImageLevels {
    int width = 0;
    int height = 0;
    bool srgb = false; //!< colour (base colour, emission), else data (normals, metal and roughness, occlusion)
    std::vector<QByteArray> levels;
};

//! The sky for reflections and ambient light: shared-exponent RGB (E5B9G9R9) mip levels, and its light as spherical
//! harmonics (9 RGB coefficients, already the diffuse light: albedo times their sum).
struct SkyLighting {
    int width = 0;
    int height = 0;
    std::vector<std::vector<uint32_t>> levels;
    std::array<float, 27> irradiance{};
};

//! Everything about a room made ready off the frame loop: what the GPU takes, and the rules windows follow in it.
struct PreparedRoom {
    Manifest manifest;
    Graphics::HdrImage sky; //!< the sky layer's picture (linear, as authored, full size); emptied once handed over
    Scene scene;
    std::vector<ImageLevels> images; //!< scene.images's, in order
    SkyLighting skyLighting;
    float floorY = -1.2f; //!< the floor (and the water), from the eyes
    float nearest = 0.0f; //!< the nearest solid geometry above the floor: windows stay in front of it
    QStringList notes; //!< for the log: what was left out, what was slowed for comfort
};

//! Reads and prepares a package; nothing (and @p error) when it cannot be shown. Seconds of work: never on the frame loop.
std::optional<PreparedRoom> prepare(const QString &path, QString *error);

//! Packs linear RGB as E5B9G9R9 (Vulkan's VK_FORMAT_E5B9G9R9_UFLOAT_PACK32).
uint32_t packRgb9e5(float r, float g, float b);
//! Mip levels for a picture: sRGB colour averaged in linear light weighted by alpha, normal maps renormalised, a MASK
//! texture's alpha scaled per level so as much of it stays above the cutoff (foliage does not thin out far away).
ImageLevels mipLevels(const QImage &image, bool srgb, bool normalMap, bool alphaTested, float alphaCutoff);

} // namespace RiftHome::Room

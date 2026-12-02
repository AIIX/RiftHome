// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/RoomPackage.hpp"
#include "xr/RoomScene.hpp"
#include "RoomTestData.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QtTest>

#include <zlib.h>

#include <cmath>
#include <cstring>

using namespace RiftHome::Room;
using namespace RoomTestData;

namespace
{

//! A scene: one triangle (with a morph target lifting its first vertex) on node 0, a material whose base colour
//! texture slides, and an animation of the weights, the slide and node 1's turn.
QByteArray animatedScene(float slideMetres, float slideSeconds, float triangleDistance = 5.0f)
{
    Builder b;
    const int positions = b.floats({-1, 0, -triangleDistance, 1, 0, -triangleDistance, 0, 1, -triangleDistance}, "VEC3", true);
    const int uvs = b.floats({0, 0, 2, 0, 1, 1}, "VEC2");
    const int lift = b.floats({0, 0.5f, 0, 0, 0, 0, 0, 0, 0}, "VEC3", true);
    const int index = b.indices({0, 1, 2});
    const int times = b.floats({0.0f, slideSeconds}, "SCALAR", true);
    const int weights = b.floats({0.0f, 1.0f}, "SCALAR");
    const int offsets = b.floats({0, 0, slideMetres / 1.0f, 0}, "VEC2");
    const int turns = b.floats({0, 0, 0, 1, 0, 0.7071068f, 0, 0.7071068f}, "VEC4");
    QByteArray png;
    {
        QImage image(2, 2, QImage::Format_RGBA8888);
        image.fill(Qt::white);
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
    }
    b.views.append(QJsonObject{{"buffer", 0}, {"byteOffset", b.bin.size()}, {"byteLength", png.size()}});
    b.bin.append(png);
    const QJsonObject json = b.json(QJsonObject{
        {"extensionsUsed", QJsonArray{"KHR_animation_pointer", "KHR_texture_transform"}},
        {"scene", 0},
        {"scenes", QJsonArray{QJsonObject{{"nodes", QJsonArray{0, 1}}}}},
        {"nodes", QJsonArray{QJsonObject{{"name", "triangle"}, {"mesh", 0}}, QJsonObject{{"name", "turner"}}}},
        {"meshes", QJsonArray{QJsonObject{{"name", "tri"},
                                          {"primitives", QJsonArray{QJsonObject{{"attributes", QJsonObject{{"POSITION", positions}, {"TEXCOORD_0", uvs}}},
                                                                                {"indices", index},
                                                                                {"material", 0},
                                                                                {"targets", QJsonArray{QJsonObject{{"POSITION", lift}}}}}}},
                                          {"weights", QJsonArray{0.0}}}}},
        {"images", QJsonArray{QJsonObject{{"bufferView", b.views.size() - 1}, {"mimeType", "image/png"}}}},
        {"textures", QJsonArray{QJsonObject{{"source", 0}}}},
        {"materials", QJsonArray{QJsonObject{
                          {"name", "slide"},
                          {"pbrMetallicRoughness",
                           QJsonObject{{"baseColorTexture", QJsonObject{{"index", 0}, {"extensions", QJsonObject{{"KHR_texture_transform", QJsonObject{{"offset", QJsonArray{0, 0}}}}}}}}}}}}},
        {"animations",
         QJsonArray{QJsonObject{
             {"name", "all"},
             {"samplers", QJsonArray{QJsonObject{{"input", times}, {"output", weights}}, QJsonObject{{"input", times}, {"output", offsets}},
                                     QJsonObject{{"input", times}, {"output", turns}}}},
             {"channels",
              QJsonArray{QJsonObject{{"sampler", 0}, {"target", QJsonObject{{"node", 0}, {"path", "weights"}}}},
                         QJsonObject{{"sampler", 1},
                                     {"target",
                                      QJsonObject{{"path", "pointer"},
                                                  {"extensions",
                                                   QJsonObject{{"KHR_animation_pointer",
                                                                QJsonObject{{"pointer", "/materials/0/pbrMetallicRoughness/baseColorTexture/extensions/KHR_texture_transform/offset"}}}}}}}},
                         QJsonObject{{"sampler", 2}, {"target", QJsonObject{{"node", 1}, {"path", "rotation"}}}}}}}}},
    });
    return glb(json, b.bin);
}

float decodeRgb9e5(uint32_t v, int channel)
{
    const int exponent = int(v >> 27) - 15 - 9;
    return float((v >> (9 * channel)) & 511u) * std::exp2(float(exponent));
}

} // namespace

class TestRoom : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    //! A scene's animation as glTF says: morph weights, a texture's offset through KHR_animation_pointer and a node's
    //! turn (spherical), sampled between keys and looping.
    void animationsPlay()
    {
        QString error;
        const auto scene = Scene::fromGlb(animatedScene(1.0f, 10.0f), &error);
        QVERIFY2(scene, qPrintable(error));
        QCOMPARE(scene->triangleCount(), 1);
        QCOMPARE(scene->animations.size(), size_t(1));
        QCOMPARE(scene->animations[0].duration, 10.0f);
        QCOMPARE(scene->images.size(), size_t(1));
        QCOMPARE(scene->images[0].use, ImageUse::Colour);
        SceneState state;
        scene->evaluate(2.5, state);
        QVERIFY(std::fabs(state.weights[0][0] - 0.25f) < 1e-5f);
        QVERIFY(std::fabs(state.materials[0].baseColorTexture.offset[0] - 0.25f) < 1e-5f);
        // Halfway through a quarter turn about y: an eighth of a turn (slerp, not a straight blend).
        scene->evaluate(5.0, state);
        const float angle = std::atan2(state.world[1].m[8], state.world[1].m[0]);
        QVERIFY2(std::fabs(angle - float(M_PI) / 4.0f) < 1e-4f, qPrintable(QString::number(angle)));
        // It loops: 12.5 s is 2.5 s again.
        scene->evaluate(12.5, state);
        QVERIFY(std::fabs(state.weights[0][0] - 0.25f) < 1e-5f);
    }

    //! A room needing what Rift Home does not play is refused with the reason; unknown pointers are left out.
    void unsupportedIsRefused()
    {
        Builder b;
        QJsonObject json = b.json(QJsonObject{{"extensionsRequired", QJsonArray{"KHR_draco_mesh_compression"}}});
        QString error;
        QVERIFY(!Scene::fromGlb(glb(json, {}), &error));
        QVERIFY(error.contains(QLatin1String("KHR_draco_mesh_compression")));
        QVERIFY(!Scene::fromGlb(QByteArray("not a glb at all"), &error));
    }

    //! Comfort: a texture sliding fast across a large surface near the eyes is slowed to the limit; a slow one is not.
    void fastMotionIsSlowed()
    {
        QString error;
        auto slow = Scene::fromGlb(animatedScene(0.05f, 10.0f), &error);
        QVERIFY2(slow, qPrintable(error));
        QVERIFY(slow->keepMotionComfortable().isEmpty());
        QCOMPARE(slow->animations[0].timeScale, 1.0f);
        auto fast = Scene::fromGlb(animatedScene(20.0f, 1.0f, 2.0f), &error);
        QVERIFY2(fast, qPrintable(error));
        const QStringList slowed = fast->keepMotionComfortable();
        QCOMPARE(slowed.size(), 1);
        QVERIFY(fast->animations[0].timeScale < 0.2f);
    }

    //! Windows stay in front of the nearest solid thing above the floor.
    void nearestSolid()
    {
        QString error;
        const auto scene = Scene::fromGlb(animatedScene(0.0f, 1.0f, 6.0f), &error);
        QVERIFY2(scene, qPrintable(error));
        QVERIFY(std::fabs(scene->nearestAbove(-1.0f) - 6.0f) < 1e-3f); // the triangle's edge straight ahead, 6 m
        QVERIFY(std::fabs(scene->nearestAbove(0.5f) - std::sqrt(36.0f + 1.0f)) < 1e-3f); // only its top corner
    }

    //! Mip levels: colour averaged in linear light, normals renormalised, foliage keeping its coverage.
    void mipLevelsKeepTheLook()
    {
        QImage checker(4, 4, QImage::Format_RGBA8888);
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                checker.setPixelColor(x, y, (x + y) % 2 ? Qt::white : Qt::black);
            }
        }
        const ImageLevels colour = mipLevels(checker, true, false, false, 0.5f);
        QCOMPARE(colour.levels.size(), size_t(3));
        QCOMPARE(colour.levels[2].size(), qsizetype(4));
        QVERIFY(std::abs(int(uint8_t(colour.levels[1][0])) - 188) <= 1); // half white in linear light is sRGB 188
        // Sparse leaves: a quarter of the pixels opaque. Plain averaging would leave every texel at alpha 0.25, below
        // the cutoff (the tree vanishes far away); kept coverage keeps about a quarter above it.
        QImage leaves(64, 64, QImage::Format_RGBA8888);
        leaves.fill(Qt::transparent);
        for (int y = 0; y < 64; y += 2) {
            for (int x = 0; x < 64; x += 2) {
                leaves.setPixelColor(x, y, QColor(0, 128, 0, 255));
            }
        }
        const ImageLevels foliage = mipLevels(leaves, true, false, true, 0.5f);
        const QByteArray &half = foliage.levels[1];
        int above = 0;
        for (qsizetype i = 3; i < half.size(); i += 4) {
            above += uint8_t(half[i]) >= 128;
        }
        QVERIFY2(above > 0, "foliage keeps texels above the cutoff");
        // Normals: two opposite tilts average to straight up, unit length.
        QImage normals(2, 1, QImage::Format_RGBA8888);
        normals.setPixelColor(0, 0, QColor(255, 128, 255)); // (1, 0, 1)
        normals.setPixelColor(1, 0, QColor(0, 128, 255)); // (-1, 0, 1)
        const ImageLevels n = mipLevels(normals, false, true, false, 0.5f);
        QVERIFY(std::abs(int(uint8_t(n.levels[1][2])) - 255) <= 1);
    }

    void sharedExponent()
    {
        for (const float v : {0.0f, 0.001f, 0.18f, 1.0f, 3.5f, 25.0f, 1000.0f}) {
            const uint32_t p = packRgb9e5(v, v * 0.5f, v * 0.25f);
            QVERIFY2(std::fabs(decodeRgb9e5(p, 0) - v) <= v * 0.004f + 1e-6f, qPrintable(QString::number(v)));
            QVERIFY(std::fabs(decodeRgb9e5(p, 1) - v * 0.5f) <= v * 0.004f + 1e-6f);
        }
    }

    //! A package: stored or deflated, its manifest, its scene's motion read from the start of the .glb only, its
    //! preview; damaged data refused.
    void packages()
    {
        QTemporaryDir dir;
        QImage picture(8, 4, QImage::Format_RGB32);
        picture.fill(Qt::blue);
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        buffer.open(QIODevice::WriteOnly);
        picture.save(&buffer, "JPEG");
        const QByteArray manifest = R"({"format": "rifthome-room", "version": 1, "name": "Test lake", "eyeHeight": 1.1})";
        for (const bool deflate : {false, true}) {
            const QString path = dir.filePath(deflate ? QStringLiteral("d.riftroom") : QStringLiteral("s.riftroom"));
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(zip({{"room.json", manifest}, {"sky.hdr", hdr(16, 8, 0.5f)}, {"scene.glb", animatedScene(0.05f, 10.0f)}, {"preview.jpg", jpeg}}, deflate));
            file.close();
            const Summary s = summarize(path);
            QVERIFY(s.valid);
            QCOMPARE(s.name, QStringLiteral("Test lake"));
            QVERIFY(s.motion);
            QCOMPARE(preview(path).size(), QSize(8, 4));
            QString error;
            const auto room = prepare(path, &error);
            QVERIFY2(room, qPrintable(error));
            QCOMPARE(room->floorY, -1.1f);
            QCOMPARE(room->sky.width, 16);
            QCOMPARE(room->skyLighting.levels.size(), size_t(5)); // 16x8 down to 1x1
            QCOMPARE(room->images.size(), size_t(1));
            // A uniform sky of 0.5: the diffuse light (the first coefficient times its basis) is 0.5 everywhere.
            QVERIFY(std::fabs(room->skyLighting.irradiance[0] * 0.282095f - 0.5f) < 0.02f);
        }
        // Damaged: a byte changed in the stored scene fails its checksum.
        QByteArray damaged = zip({{"room.json", manifest}, {"sky.hdr", hdr(16, 8, 0.5f)}, {"scene.glb", animatedScene(0.05f, 10.0f)}}, false);
        damaged[damaged.indexOf("glTF") + 40] = 'X';
        const QString path = dir.filePath(QStringLiteral("damaged.riftroom"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(damaged);
        file.close();
        QString error;
        QVERIFY(!prepare(path, &error));
        QVERIFY2(error.contains(QLatin1String("damaged")), qPrintable(error));
    }

    //! The first real room, when its package is here (test-media is not in the repository).
    void lakeAtTwilight()
    {
        const QString path = QStringLiteral(RIFT_HOME_SOURCE_DIR "/test-media/rooms/lake-twilight/package/lake-twilight.riftroom");
        if (!QFile::exists(path)) {
            QSKIP("the lake's package is not here");
        }
        QString error;
        const auto room = prepare(path, &error);
        QVERIFY2(room, qPrintable(error));
        qInfo().noquote() << "lake:" << room->scene.triangleCount() << "triangles, nearest" << room->nearest << "m, notes:" << room->notes.join(QStringLiteral("; "));
        QCOMPARE(room->sky.width, 8192); // its full size: never made smaller
        QCOMPARE(room->scene.animations.size(), size_t(1));
        QCOMPARE(room->scene.animations[0].timeScale, 1.0f); // gentle: not slowed
        QVERIFY(std::isfinite(room->nearest) && room->nearest > 5.0f); // the brief: nothing solid nearer above the floor
        QVERIFY(room->images.size() >= 4);
        QVERIFY(summarize(path).motion);
    }
};

QTEST_GUILESS_MAIN(TestRoom)
#include "tst_room.moc"

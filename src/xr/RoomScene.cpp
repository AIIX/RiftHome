// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/RoomScene.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace RiftHome::Room
{

Mat4 Mat4::operator*(const Mat4 &o) const
{
    Mat4 r;
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) {
                sum += m[size_t(k * 4 + row)] * o.m[size_t(c * 4 + k)];
            }
            r.m[size_t(c * 4 + row)] = sum;
        }
    }
    return r;
}

std::array<float, 3> Mat4::transformPoint(const std::array<float, 3> &p) const
{
    return {m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12], m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13],
            m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14]};
}

Mat4 Mat4::fromTrs(const std::array<float, 3> &t, const std::array<float, 4> &r, const std::array<float, 3> &s)
{
    const float x = r[0], y = r[1], z = r[2], w = r[3];
    Mat4 out;
    out.m = {(1 - 2 * (y * y + z * z)) * s[0], (2 * (x * y + z * w)) * s[0], (2 * (x * z - y * w)) * s[0], 0,
             (2 * (x * y - z * w)) * s[1], (1 - 2 * (x * x + z * z)) * s[1], (2 * (y * z + x * w)) * s[1], 0,
             (2 * (x * z + y * w)) * s[2], (2 * (y * z - x * w)) * s[2], (1 - 2 * (x * x + y * y)) * s[2], 0,
             t[0], t[1], t[2], 1};
    return out;
}

std::array<float, 6> TextureRef::matrix() const
{
    // KHR_texture_transform: T * R * S, R turning by -rotation in glTF's convention (counter-clockwise in UV space).
    const float c = std::cos(rotation), s = std::sin(rotation);
    return {c * scale[0], s * scale[1], offset[0], -s * scale[0], c * scale[1], offset[1]};
}

namespace
{

constexpr uint32_t kGlbMagic = 0x46546C67;
constexpr uint32_t kChunkJson = 0x4E4F534A;
constexpr uint32_t kChunkBin = 0x004E4942;

uint32_t readU32(const char *p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

int componentCount(const QString &type)
{
    if (type == QLatin1String("SCALAR")) {
        return 1;
    }
    if (type == QLatin1String("VEC2")) {
        return 2;
    }
    if (type == QLatin1String("VEC3")) {
        return 3;
    }
    if (type == QLatin1String("VEC4") || type == QLatin1String("MAT2")) {
        return 4;
    }
    if (type == QLatin1String("MAT3")) {
        return 9;
    }
    if (type == QLatin1String("MAT4")) {
        return 16;
    }
    return 0;
}

int componentSize(int componentType)
{
    switch (componentType) {
    case 5120:
    case 5121:
        return 1;
    case 5122:
    case 5123:
        return 2;
    case 5125:
    case 5126:
        return 4;
    default:
        return 0;
    }
}

double readComponent(const char *p, int componentType, bool normalized)
{
    switch (componentType) {
    case 5126: {
        float v;
        std::memcpy(&v, p, 4);
        return v;
    }
    case 5120: {
        const auto v = int8_t(*p);
        return normalized ? std::max(double(v) / 127.0, -1.0) : double(v);
    }
    case 5121: {
        const auto v = uint8_t(*p);
        return normalized ? double(v) / 255.0 : double(v);
    }
    case 5122: {
        int16_t v;
        std::memcpy(&v, p, 2);
        return normalized ? std::max(double(v) / 32767.0, -1.0) : double(v);
    }
    case 5123: {
        uint16_t v;
        std::memcpy(&v, p, 2);
        return normalized ? double(v) / 65535.0 : double(v);
    }
    case 5125: {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return double(v);
    }
    default:
        return 0.0;
    }
}

std::array<float, 3> vec3(const QJsonValue &v, std::array<float, 3> fallback)
{
    const QJsonArray a = v.toArray();
    if (a.size() != 3) {
        return fallback;
    }
    return {float(a[0].toDouble()), float(a[1].toDouble()), float(a[2].toDouble())};
}

std::array<float, 4> vec4(const QJsonValue &v, std::array<float, 4> fallback)
{
    const QJsonArray a = v.toArray();
    if (a.size() != 4) {
        return fallback;
    }
    return {float(a[0].toDouble()), float(a[1].toDouble()), float(a[2].toDouble()), float(a[3].toDouble())};
}

//! The glTF's JSON and binary chunk, and its accessors read as numbers.
class Reader
{
public:
    QJsonObject json;
    QByteArray bin;
    QString error;

    bool split(const QByteArray &glb)
    {
        char header[12] = {};
        if (glb.size() >= 20) {
            std::memcpy(header, glb.constData(), sizeof(header));
        }
        if (glb.size() < 20 || readU32(header) != kGlbMagic || readU32(header + 4) != 2) {
            error = QStringLiteral("not a glTF 2.0 binary (.glb)");
            return false;
        }
        qsizetype at = 12;
        while (at + 8 <= glb.size()) {
            char chunkHeader[8];
            std::memcpy(chunkHeader, glb.constData() + at, sizeof(chunkHeader));
            const uint32_t length = readU32(chunkHeader);
            const uint32_t type = readU32(chunkHeader + 4);
            if (at + 8 + qsizetype(length) > glb.size()) {
                error = QStringLiteral("a chunk runs past the file's end");
                return false;
            }
            const QByteArray chunk = glb.mid(at + 8, length);
            if (type == kChunkJson) {
                QJsonParseError parseError;
                json = QJsonDocument::fromJson(chunk, &parseError).object();
                if (parseError.error != QJsonParseError::NoError) {
                    error = QStringLiteral("its JSON: %1").arg(parseError.errorString());
                    return false;
                }
            } else if (type == kChunkBin && bin.isEmpty()) {
                bin = chunk;
            }
            at += 8 + qsizetype(length);
        }
        if (json.isEmpty()) {
            error = QStringLiteral("no JSON chunk");
            return false;
        }
        return true;
    }

    //! A buffer view's bytes (only the binary chunk: a room is one self-contained .glb).
    bool view(int index, const char **data, qsizetype *size, int *stride) const
    {
        const QJsonArray views = json.value(QStringLiteral("bufferViews")).toArray();
        if (index < 0 || index >= views.size()) {
            return false;
        }
        const QJsonObject v = views[index].toObject();
        if (v.value(QStringLiteral("buffer")).toInt() != 0 || json.value(QStringLiteral("buffers")).toArray().first().toObject().contains(QStringLiteral("uri"))) {
            return false;
        }
        const qsizetype offset = v.value(QStringLiteral("byteOffset")).toInteger();
        const qsizetype length = v.value(QStringLiteral("byteLength")).toInteger();
        if (offset < 0 || length < 0 || offset + length > bin.size()) {
            return false;
        }
        *data = bin.constData() + offset;
        *size = length;
        *stride = v.value(QStringLiteral("byteStride")).toInt();
        return true;
    }

    //! An accessor as numbers, @p components a element (its type's), sparse values applied.
    bool accessor(int index, std::vector<double> &out, int *components) const
    {
        const QJsonArray accessors = json.value(QStringLiteral("accessors")).toArray();
        if (index < 0 || index >= accessors.size()) {
            return false;
        }
        const QJsonObject a = accessors[index].toObject();
        const int ct = a.value(QStringLiteral("componentType")).toInt();
        const int n = componentCount(a.value(QStringLiteral("type")).toString());
        const qsizetype count = a.value(QStringLiteral("count")).toInteger();
        const bool normalized = a.value(QStringLiteral("normalized")).toBool();
        const int size = componentSize(ct);
        if (n == 0 || size == 0 || count < 0) {
            return false;
        }
        *components = n;
        out.assign(size_t(count) * size_t(n), 0.0);
        if (a.contains(QStringLiteral("bufferView"))) {
            const char *data = nullptr;
            qsizetype length = 0;
            int stride = 0;
            if (!view(a.value(QStringLiteral("bufferView")).toInt(), &data, &length, &stride)) {
                return false;
            }
            const qsizetype offset = a.value(QStringLiteral("byteOffset")).toInteger();
            const qsizetype element = qsizetype(n) * size;
            if (stride == 0) {
                stride = int(element);
            }
            if (count > 0 && offset + (count - 1) * stride + element > length) {
                return false;
            }
            for (qsizetype i = 0; i < count; ++i) {
                const char *p = data + offset + i * stride;
                for (int c = 0; c < n; ++c) {
                    out[size_t(i) * size_t(n) + size_t(c)] = readComponent(p + c * size, ct, normalized);
                }
            }
        }
        if (a.contains(QStringLiteral("sparse"))) {
            const QJsonObject sparse = a.value(QStringLiteral("sparse")).toObject();
            const qsizetype sparseCount = sparse.value(QStringLiteral("count")).toInteger();
            const QJsonObject idx = sparse.value(QStringLiteral("indices")).toObject();
            const QJsonObject val = sparse.value(QStringLiteral("values")).toObject();
            const char *idata = nullptr, *vdata = nullptr;
            qsizetype ilen = 0, vlen = 0;
            int istride = 0, vstride = 0;
            if (!view(idx.value(QStringLiteral("bufferView")).toInt(-1), &idata, &ilen, &istride)
                || !view(val.value(QStringLiteral("bufferView")).toInt(-1), &vdata, &vlen, &vstride)) {
                return false;
            }
            const int ict = idx.value(QStringLiteral("componentType")).toInt();
            const int isize = componentSize(ict);
            const qsizetype ioff = idx.value(QStringLiteral("byteOffset")).toInteger();
            const qsizetype voff = val.value(QStringLiteral("byteOffset")).toInteger();
            if (isize == 0 || ioff + sparseCount * isize > ilen || voff + sparseCount * n * size > vlen) {
                return false;
            }
            for (qsizetype i = 0; i < sparseCount; ++i) {
                const auto target = qsizetype(readComponent(idata + ioff + i * isize, ict, false));
                if (target < 0 || target >= count) {
                    return false;
                }
                for (int c = 0; c < n; ++c) {
                    out[size_t(target) * size_t(n) + size_t(c)] = readComponent(vdata + voff + (i * n + c) * size, ct, normalized);
                }
            }
        }
        return true;
    }

    bool floats(int index, int wanted, std::vector<float> &out) const
    {
        std::vector<double> values;
        int n = 0;
        if (!accessor(index, values, &n) || (wanted > 0 && n != wanted)) {
            return false;
        }
        out.assign(values.begin(), values.end());
        return true;
    }
};

TextureRef textureRef(const QJsonValue &value)
{
    TextureRef ref;
    const QJsonObject o = value.toObject();
    if (o.isEmpty()) {
        return ref;
    }
    ref.texture = o.value(QStringLiteral("index")).toInt(-1);
    ref.texCoord = o.value(QStringLiteral("texCoord")).toInt(0);
    const QJsonObject transform = o.value(QStringLiteral("extensions")).toObject().value(QStringLiteral("KHR_texture_transform")).toObject();
    if (!transform.isEmpty()) {
        const QJsonArray offset = transform.value(QStringLiteral("offset")).toArray();
        const QJsonArray scale = transform.value(QStringLiteral("scale")).toArray();
        if (offset.size() == 2) {
            ref.offset = {float(offset[0].toDouble()), float(offset[1].toDouble())};
        }
        if (scale.size() == 2) {
            ref.scale = {float(scale[0].toDouble()), float(scale[1].toDouble())};
        }
        ref.rotation = float(transform.value(QStringLiteral("rotation")).toDouble());
        if (transform.contains(QStringLiteral("texCoord"))) {
            ref.texCoord = transform.value(QStringLiteral("texCoord")).toInt();
        }
    }
    return ref;
}

const QSet<QString> &supportedExtensions()
{
    static const QSet<QString> supported{QStringLiteral("KHR_materials_unlit"), QStringLiteral("KHR_texture_transform"),
                                         QStringLiteral("KHR_animation_pointer"), QStringLiteral("KHR_materials_emissive_strength"),
                                         QStringLiteral("KHR_materials_ior"), QStringLiteral("KHR_lights_punctual")};
    return supported;
}

//! An animation pointer (KHR_animation_pointer) as a channel's target, or false when Rift Home does not animate it.
bool resolvePointer(const QString &pointer, Channel &channel)
{
    static const QRegularExpression node(QStringLiteral("^/nodes/(\\d+)/(translation|rotation|scale|weights)$"));
    static const QRegularExpression material(QStringLiteral("^/materials/(\\d+)/(.+)$"));
    static const QRegularExpression light(QStringLiteral("^/extensions/KHR_lights_punctual/lights/(\\d+)/(color|intensity)$"));
    static const QRegularExpression texture(
        QStringLiteral("^(pbrMetallicRoughness/baseColorTexture|pbrMetallicRoughness/metallicRoughnessTexture|normalTexture|"
                       "occlusionTexture|emissiveTexture)/extensions/KHR_texture_transform/(offset|scale|rotation)$"));
    if (const auto m = node.match(pointer); m.hasMatch()) {
        channel.index = m.captured(1).toInt();
        const QString path = m.captured(2);
        channel.target = path == QLatin1String("translation") ? Channel::Target::Translation
            : path == QLatin1String("rotation")               ? Channel::Target::Rotation
            : path == QLatin1String("scale")                  ? Channel::Target::Scale
                                                              : Channel::Target::Weights;
        return true;
    }
    if (const auto m = light.match(pointer); m.hasMatch()) {
        channel.index = m.captured(1).toInt();
        channel.target = m.captured(2) == QLatin1String("color") ? Channel::Target::LightColour : Channel::Target::LightIntensity;
        return true;
    }
    const auto m = material.match(pointer);
    if (!m.hasMatch()) {
        return false;
    }
    channel.index = m.captured(1).toInt();
    const QString rest = m.captured(2);
    static const std::vector<std::pair<QString, Channel::Target>> values{
        {QStringLiteral("pbrMetallicRoughness/baseColorFactor"), Channel::Target::BaseColor},
        {QStringLiteral("pbrMetallicRoughness/metallicFactor"), Channel::Target::Metallic},
        {QStringLiteral("pbrMetallicRoughness/roughnessFactor"), Channel::Target::Roughness},
        {QStringLiteral("emissiveFactor"), Channel::Target::Emissive},
        {QStringLiteral("extensions/KHR_materials_emissive_strength/emissiveStrength"), Channel::Target::EmissiveStrength},
        {QStringLiteral("normalTexture/scale"), Channel::Target::NormalScale},
        {QStringLiteral("occlusionTexture/strength"), Channel::Target::OcclusionStrength},
        {QStringLiteral("alphaCutoff"), Channel::Target::AlphaCutoff},
    };
    for (const auto &[path, target] : values) {
        if (rest == path) {
            channel.target = target;
            return true;
        }
    }
    if (const auto t = texture.match(rest); t.hasMatch()) {
        static const QStringList slotNames{QStringLiteral("pbrMetallicRoughness/baseColorTexture"), QStringLiteral("pbrMetallicRoughness/metallicRoughnessTexture"),
                                       QStringLiteral("normalTexture"), QStringLiteral("occlusionTexture"), QStringLiteral("emissiveTexture")};
        channel.slot = int(slotNames.indexOf(t.captured(1)));
        const QString what = t.captured(2);
        channel.target = what == QLatin1String("offset") ? Channel::Target::TextureOffset
            : what == QLatin1String("scale")             ? Channel::Target::TextureScale
                                                         : Channel::Target::TextureRotation;
        return true;
    }
    return false;
}

int targetComponents(Channel::Target target, int weights)
{
    switch (target) {
    case Channel::Target::Translation:
    case Channel::Target::Scale:
    case Channel::Target::Emissive:
    case Channel::Target::LightColour:
        return 3;
    case Channel::Target::Rotation:
    case Channel::Target::BaseColor:
        return 4;
    case Channel::Target::Weights:
        return weights;
    case Channel::Target::TextureOffset:
    case Channel::Target::TextureScale:
        return 2;
    default:
        return 1;
    }
}

TextureRef *slotOf(Material &material, int slot)
{
    switch (slot) {
    case 0:
        return &material.baseColorTexture;
    case 1:
        return &material.metallicRoughnessTexture;
    case 2:
        return &material.normalTexture;
    case 3:
        return &material.occlusionTexture;
    case 4:
        return &material.emissiveTexture;
    default:
        return nullptr;
    }
}

void normalizeQuat(float *q)
{
    const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (length > 1e-8f) {
        for (int i = 0; i < 4; ++i) {
            q[i] /= length;
        }
    }
}

//! Flat normals from the triangles, for a primitive without any.
void flatNormals(Primitive &p)
{
    p.normals.assign(p.positions.size(), 0.0f);
    for (size_t i = 0; i + 2 < p.indices.size(); i += 3) {
        const float *a = &p.positions[size_t(p.indices[i]) * 3];
        const float *b = &p.positions[size_t(p.indices[i + 1]) * 3];
        const float *c = &p.positions[size_t(p.indices[i + 2]) * 3];
        const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const float v[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        for (int k = 0; k < 3; ++k) {
            float *dst = &p.normals[size_t(p.indices[i + size_t(k)]) * 3];
            dst[0] += n[0];
            dst[1] += n[1];
            dst[2] += n[2];
        }
    }
    for (size_t v = 0; v < p.normals.size(); v += 3) {
        const float l = std::sqrt(p.normals[v] * p.normals[v] + p.normals[v + 1] * p.normals[v + 1] + p.normals[v + 2] * p.normals[v + 2]);
        if (l > 1e-12f) {
            p.normals[v] /= l;
            p.normals[v + 1] /= l;
            p.normals[v + 2] /= l;
        } else {
            p.normals[v + 1] = 1.0f;
        }
    }
}

using Vec3 = std::array<float, 3>;

float length(const Vec3 &v)
{
    return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

Vec3 sub(const Vec3 &a, const Vec3 &b)
{
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

float dot(const Vec3 &a, const Vec3 &b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

//! The point of triangle a, b, c nearest the origin (Ericson, Real-Time Collision Detection, 5.1.5).
Vec3 closestToOrigin(const Vec3 &a, const Vec3 &b, const Vec3 &c)
{
    const Vec3 p{0, 0, 0};
    const Vec3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) {
        return a;
    }
    const Vec3 bp = sub(p, b);
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) {
        return b;
    }
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
        const float v = d1 / (d1 - d3);
        return {a[0] + v * ab[0], a[1] + v * ab[1], a[2] + v * ab[2]};
    }
    const Vec3 cp = sub(p, c);
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) {
        return c;
    }
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
        const float w = d2 / (d2 - d6);
        return {a[0] + w * ac[0], a[1] + w * ac[1], a[2] + w * ac[2]};
    }
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
        const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
        return {b[0] + w * (c[0] - b[0]), b[1] + w * (c[1] - b[1]), b[2] + w * (c[2] - b[2])};
    }
    const float denom = 1.0f / (va + vb + vc);
    const float v = vb * denom, w = vc * denom;
    return {a[0] + ab[0] * v + ac[0] * w, a[1] + ab[1] * v + ac[1] * w, a[2] + ab[2] * v + ac[2] * w};
}

} // namespace

std::optional<Scene> Scene::fromGlb(const QByteArray &glb, QString *error)
{
    Reader r;
    const auto fail = [&](const QString &why) -> std::optional<Scene> {
        if (error) {
            *error = why;
        }
        return std::nullopt;
    };
    if (!r.split(glb)) {
        return fail(r.error);
    }
    const QJsonObject &j = r.json;
    if (!j.value(QStringLiteral("asset")).toObject().value(QStringLiteral("version")).toString().startsWith(QLatin1String("2."))) {
        return fail(QStringLiteral("not glTF 2"));
    }
    for (const QJsonValue &required : j.value(QStringLiteral("extensionsRequired")).toArray()) {
        if (!supportedExtensions().contains(required.toString())) {
            return fail(QStringLiteral("it needs %1, which Rift Home does not play").arg(required.toString()));
        }
    }
    Scene scene;

    // Images, textures and materials.
    const QJsonArray images = j.value(QStringLiteral("images")).toArray();
    for (const QJsonValue &v : images) {
        const QJsonObject o = v.toObject();
        Image image;
        image.name = o.value(QStringLiteral("name")).toString();
        QByteArray bytes;
        if (o.contains(QStringLiteral("bufferView"))) {
            const char *data = nullptr;
            qsizetype size = 0;
            int stride = 0;
            if (!r.view(o.value(QStringLiteral("bufferView")).toInt(), &data, &size, &stride)) {
                return fail(QStringLiteral("image %1: its bytes are missing").arg(image.name));
            }
            bytes = QByteArray(data, size);
        } else if (const QString uri = o.value(QStringLiteral("uri")).toString(); uri.startsWith(QLatin1String("data:"))) {
            bytes = QByteArray::fromBase64(uri.section(QLatin1Char(','), 1).toLatin1());
        } else {
            return fail(QStringLiteral("image %1 is a separate file: a room's .glb holds its images").arg(image.name));
        }
        image.image = QImage::fromData(bytes);
        if (image.image.isNull()) {
            return fail(QStringLiteral("image %1 could not be decoded (PNG and JPEG are read)").arg(image.name));
        }
        image.image = image.image.convertToFormat(QImage::Format_RGBA8888);
        scene.images.push_back(std::move(image));
    }
    const QJsonArray samplers = j.value(QStringLiteral("samplers")).toArray();
    for (const QJsonValue &v : j.value(QStringLiteral("textures")).toArray()) {
        const QJsonObject o = v.toObject();
        Texture texture;
        texture.image = o.value(QStringLiteral("source")).toInt(-1);
        if (texture.image < 0 || texture.image >= int(scene.images.size())) {
            return fail(QStringLiteral("a texture without an image (only PNG and JPEG images are read)"));
        }
        if (const int s = o.value(QStringLiteral("sampler")).toInt(-1); s >= 0 && s < samplers.size()) {
            const QJsonObject so = samplers[s].toObject();
            texture.wrapS = so.value(QStringLiteral("wrapS")).toInt(10497);
            texture.wrapT = so.value(QStringLiteral("wrapT")).toInt(10497);
            texture.nearest = so.value(QStringLiteral("magFilter")).toInt() == 9728;
        }
        scene.textures.push_back(texture);
    }
    for (const QJsonValue &v : j.value(QStringLiteral("materials")).toArray()) {
        const QJsonObject o = v.toObject();
        Material m;
        m.name = o.value(QStringLiteral("name")).toString();
        const QJsonObject pbr = o.value(QStringLiteral("pbrMetallicRoughness")).toObject();
        m.baseColor = vec4(pbr.value(QStringLiteral("baseColorFactor")), m.baseColor);
        m.metallic = float(pbr.value(QStringLiteral("metallicFactor")).toDouble(1.0));
        m.roughness = float(pbr.value(QStringLiteral("roughnessFactor")).toDouble(1.0));
        m.baseColorTexture = textureRef(pbr.value(QStringLiteral("baseColorTexture")));
        m.metallicRoughnessTexture = textureRef(pbr.value(QStringLiteral("metallicRoughnessTexture")));
        m.normalTexture = textureRef(o.value(QStringLiteral("normalTexture")));
        m.normalScale = float(o.value(QStringLiteral("normalTexture")).toObject().value(QStringLiteral("scale")).toDouble(1.0));
        m.occlusionTexture = textureRef(o.value(QStringLiteral("occlusionTexture")));
        m.occlusionStrength = float(o.value(QStringLiteral("occlusionTexture")).toObject().value(QStringLiteral("strength")).toDouble(1.0));
        m.emissiveTexture = textureRef(o.value(QStringLiteral("emissiveTexture")));
        m.emissive = vec3(o.value(QStringLiteral("emissiveFactor")), m.emissive);
        const QString alpha = o.value(QStringLiteral("alphaMode")).toString(QStringLiteral("OPAQUE"));
        m.alphaMode = alpha == QLatin1String("MASK") ? AlphaMode::Mask : alpha == QLatin1String("BLEND") ? AlphaMode::Blend : AlphaMode::Opaque;
        m.alphaCutoff = float(o.value(QStringLiteral("alphaCutoff")).toDouble(0.5));
        m.doubleSided = o.value(QStringLiteral("doubleSided")).toBool();
        const QJsonObject ext = o.value(QStringLiteral("extensions")).toObject();
        m.unlit = ext.contains(QStringLiteral("KHR_materials_unlit"));
        m.emissiveStrength = float(ext.value(QStringLiteral("KHR_materials_emissive_strength")).toObject().value(QStringLiteral("emissiveStrength")).toDouble(1.0));
        m.ior = float(ext.value(QStringLiteral("KHR_materials_ior")).toObject().value(QStringLiteral("ior")).toDouble(1.5));
        for (const TextureRef *t : {&m.baseColorTexture, &m.metallicRoughnessTexture, &m.normalTexture, &m.occlusionTexture, &m.emissiveTexture}) {
            if (t->texture >= int(scene.textures.size())) {
                return fail(QStringLiteral("material %1 uses a texture that is not there").arg(m.name));
            }
        }
        // How each picture is stored: colour (sRGB) for base colour and emission, data for the rest.
        const auto use = [&](const TextureRef &t, ImageUse how) {
            if (t.texture >= 0) {
                Image &image = scene.images[size_t(scene.textures[size_t(t.texture)].image)];
                if (image.use == ImageUse::Unused) {
                    image.use = how;
                }
            }
        };
        use(m.baseColorTexture, ImageUse::Colour);
        use(m.emissiveTexture, ImageUse::Colour);
        use(m.metallicRoughnessTexture, ImageUse::Data);
        use(m.normalTexture, ImageUse::Data);
        use(m.occlusionTexture, ImageUse::Data);
        if (m.alphaMode == AlphaMode::Mask && m.baseColorTexture.texture >= 0) {
            Image &image = scene.images[size_t(scene.textures[size_t(m.baseColorTexture.texture)].image)];
            image.alphaTested = true;
            image.alphaCutoff = m.alphaCutoff;
        }
        scene.materials.push_back(m);
    }

    // Meshes.
    for (const QJsonValue &v : j.value(QStringLiteral("meshes")).toArray()) {
        const QJsonObject o = v.toObject();
        Mesh mesh;
        mesh.name = o.value(QStringLiteral("name")).toString();
        for (const QJsonValue &w : o.value(QStringLiteral("weights")).toArray()) {
            mesh.weights.push_back(float(w.toDouble()));
        }
        for (const QJsonValue &pv : o.value(QStringLiteral("primitives")).toArray()) {
            const QJsonObject po = pv.toObject();
            if (po.value(QStringLiteral("mode")).toInt(4) != 4) {
                scene.notes << QStringLiteral("mesh %1: a primitive not made of triangles is left out").arg(mesh.name);
                continue;
            }
            const QJsonObject attributes = po.value(QStringLiteral("attributes")).toObject();
            Primitive p;
            if (!r.floats(attributes.value(QStringLiteral("POSITION")).toInt(-1), 3, p.positions)) {
                return fail(QStringLiteral("mesh %1: its positions could not be read").arg(mesh.name));
            }
            const size_t count = p.vertexCount();
            const auto optional = [&](const char *name, int components, std::vector<float> &out) {
                if (!attributes.contains(QLatin1String(name))) {
                    return true;
                }
                return r.floats(attributes.value(QLatin1String(name)).toInt(-1), components, out) && out.size() == count * size_t(components);
            };
            if (!optional("NORMAL", 3, p.normals) || !optional("TEXCOORD_0", 2, p.uv0) || !optional("TEXCOORD_1", 2, p.uv1)
                || !optional("TANGENT", 4, p.tangents)) {
                return fail(QStringLiteral("mesh %1: an attribute could not be read").arg(mesh.name));
            }
            if (p.uv0.empty()) {
                p.uv0.assign(count * 2, 0.0f);
            }
            if (p.uv1.empty()) {
                p.uv1 = p.uv0;
            }
            if (po.contains(QStringLiteral("indices"))) {
                std::vector<double> indices;
                int n = 0;
                if (!r.accessor(po.value(QStringLiteral("indices")).toInt(), indices, &n) || n != 1) {
                    return fail(QStringLiteral("mesh %1: its indices could not be read").arg(mesh.name));
                }
                p.indices.reserve(indices.size());
                for (const double i : indices) {
                    if (i < 0 || size_t(i) >= count) {
                        return fail(QStringLiteral("mesh %1: an index past its vertices").arg(mesh.name));
                    }
                    p.indices.push_back(uint32_t(i));
                }
            } else {
                for (uint32_t i = 0; i < uint32_t(count); ++i) {
                    p.indices.push_back(i);
                }
            }
            p.indices.resize(p.indices.size() / 3 * 3);
            if (p.normals.empty()) {
                flatNormals(p);
            }
            p.material = po.value(QStringLiteral("material")).toInt(-1);
            if (p.material >= int(scene.materials.size())) {
                return fail(QStringLiteral("mesh %1: its material is not there").arg(mesh.name));
            }
            for (const QJsonValue &tv : po.value(QStringLiteral("targets")).toArray()) {
                const QJsonObject to = tv.toObject();
                MorphTarget target;
                if ((to.contains(QStringLiteral("POSITION")) && !r.floats(to.value(QStringLiteral("POSITION")).toInt(), 3, target.positions))
                    || (to.contains(QStringLiteral("NORMAL")) && !r.floats(to.value(QStringLiteral("NORMAL")).toInt(), 3, target.normals))
                    || (!target.positions.empty() && target.positions.size() != count * 3)
                    || (!target.normals.empty() && target.normals.size() != count * 3)) {
                    return fail(QStringLiteral("mesh %1: a morph target could not be read").arg(mesh.name));
                }
                p.targets.push_back(std::move(target));
            }
            mesh.primitives.push_back(std::move(p));
        }
        scene.meshes.push_back(std::move(mesh));
    }

    // Lights (KHR_lights_punctual): directional ones are drawn.
    for (const QJsonValue &v : j.value(QStringLiteral("extensions")).toObject().value(QStringLiteral("KHR_lights_punctual")).toObject().value(QStringLiteral("lights")).toArray()) {
        const QJsonObject o = v.toObject();
        Light light;
        const QString type = o.value(QStringLiteral("type")).toString();
        light.kind = type == QLatin1String("point") ? Light::Kind::Point : type == QLatin1String("spot") ? Light::Kind::Spot : Light::Kind::Directional;
        light.colour = vec3(o.value(QStringLiteral("color")), light.colour);
        light.intensity = float(o.value(QStringLiteral("intensity")).toDouble(1.0));
        if (light.kind != Light::Kind::Directional) {
            scene.notes << QStringLiteral("a %1 light is left out (only directional lights are drawn)").arg(type);
        }
        scene.lights.push_back(light);
    }

    // Nodes and the default scene.
    for (const QJsonValue &v : j.value(QStringLiteral("nodes")).toArray()) {
        const QJsonObject o = v.toObject();
        Node node;
        node.name = o.value(QStringLiteral("name")).toString();
        node.mesh = o.value(QStringLiteral("mesh")).toInt(-1);
        if (node.mesh >= int(scene.meshes.size())) {
            return fail(QStringLiteral("node %1: its mesh is not there").arg(node.name));
        }
        node.light = o.value(QStringLiteral("extensions")).toObject().value(QStringLiteral("KHR_lights_punctual")).toObject().value(QStringLiteral("light")).toInt(-1);
        for (const QJsonValue &c : o.value(QStringLiteral("children")).toArray()) {
            node.children.push_back(c.toInt());
        }
        node.translation = vec3(o.value(QStringLiteral("translation")), node.translation);
        node.rotation = vec4(o.value(QStringLiteral("rotation")), node.rotation);
        node.scale = vec3(o.value(QStringLiteral("scale")), node.scale);
        if (const QJsonArray matrix = o.value(QStringLiteral("matrix")).toArray(); matrix.size() == 16) {
            Mat4 m;
            for (int i = 0; i < 16; ++i) {
                m.m[size_t(i)] = float(matrix[i].toDouble());
            }
            node.matrix = m;
        }
        for (const QJsonValue &w : o.value(QStringLiteral("weights")).toArray()) {
            node.weights.push_back(float(w.toDouble()));
        }
        scene.nodes.push_back(std::move(node));
    }
    scene.parents.assign(scene.nodes.size(), -1);
    for (size_t i = 0; i < scene.nodes.size(); ++i) {
        for (const int c : scene.nodes[i].children) {
            if (c < 0 || c >= int(scene.nodes.size()) || scene.parents[size_t(c)] != -1 || c == int(i)) {
                return fail(QStringLiteral("the nodes do not form a tree"));
            }
            scene.parents[size_t(c)] = int(i);
        }
    }
    const QJsonArray scenes = j.value(QStringLiteral("scenes")).toArray();
    const int sceneIndex = j.value(QStringLiteral("scene")).toInt(0);
    if (sceneIndex >= 0 && sceneIndex < scenes.size()) {
        for (const QJsonValue &n : scenes[sceneIndex].toObject().value(QStringLiteral("nodes")).toArray()) {
            const int i = n.toInt(-1);
            if (i < 0 || i >= int(scene.nodes.size()) || scene.parents[size_t(i)] != -1) {
                return fail(QStringLiteral("the scene lists a node that is not a root"));
            }
            scene.roots.push_back(i);
        }
    }

    // Animations.
    for (const QJsonValue &v : j.value(QStringLiteral("animations")).toArray()) {
        const QJsonObject o = v.toObject();
        Animation animation;
        animation.name = o.value(QStringLiteral("name")).toString();
        const QJsonArray animSamplers = o.value(QStringLiteral("samplers")).toArray();
        for (const QJsonValue &cv : o.value(QStringLiteral("channels")).toArray()) {
            const QJsonObject co = cv.toObject();
            const QJsonObject target = co.value(QStringLiteral("target")).toObject();
            const QString path = target.value(QStringLiteral("path")).toString();
            Channel channel;
            if (path == QLatin1String("pointer")) {
                const QString pointer = target.value(QStringLiteral("extensions")).toObject().value(QStringLiteral("KHR_animation_pointer")).toObject().value(QStringLiteral("pointer")).toString();
                if (!resolvePointer(pointer, channel)) {
                    scene.notes << QStringLiteral("animation %1: %2 is not animated").arg(animation.name, pointer);
                    continue;
                }
            } else if (!resolvePointer(QStringLiteral("/nodes/%1/%2").arg(target.value(QStringLiteral("node")).toInt(-1)).arg(path), channel)) {
                scene.notes << QStringLiteral("animation %1: path %2 is not animated").arg(animation.name, path);
                continue;
            }
            // The target exists.
            const bool nodeTarget = channel.target <= Channel::Target::Weights;
            const bool lightTarget = channel.target == Channel::Target::LightColour || channel.target == Channel::Target::LightIntensity;
            const size_t limit = nodeTarget ? scene.nodes.size() : lightTarget ? scene.lights.size() : scene.materials.size();
            if (channel.index < 0 || size_t(channel.index) >= limit || channel.slot < 0) {
                scene.notes << QStringLiteral("animation %1: a channel's target is not there").arg(animation.name);
                continue;
            }
            const int s = co.value(QStringLiteral("sampler")).toInt(-1);
            if (s < 0 || s >= animSamplers.size()) {
                return fail(QStringLiteral("animation %1: a channel without its sampler").arg(animation.name));
            }
            const QJsonObject so = animSamplers[s].toObject();
            const QString interpolation = so.value(QStringLiteral("interpolation")).toString(QStringLiteral("LINEAR"));
            channel.interpolation = interpolation == QLatin1String("STEP")  ? Channel::Interpolation::Step
                : interpolation == QLatin1String("CUBICSPLINE")             ? Channel::Interpolation::CubicSpline
                                                                            : Channel::Interpolation::Linear;
            std::vector<double> times, values;
            int n = 0, valueComponents = 0;
            if (!r.accessor(so.value(QStringLiteral("input")).toInt(-1), times, &n) || n != 1 || times.empty()
                || !r.accessor(so.value(QStringLiteral("output")).toInt(-1), values, &valueComponents)) {
                return fail(QStringLiteral("animation %1: its keys could not be read").arg(animation.name));
            }
            int weights = 0;
            if (channel.target == Channel::Target::Weights) {
                const Node &node = scene.nodes[size_t(channel.index)];
                weights = node.mesh >= 0 && !scene.meshes[size_t(node.mesh)].primitives.empty()
                    ? int(scene.meshes[size_t(node.mesh)].primitives.front().targets.size())
                    : 0;
            }
            channel.components = targetComponents(channel.target, weights);
            const size_t perKey = size_t(channel.components) * (channel.interpolation == Channel::Interpolation::CubicSpline ? 3 : 1);
            if (channel.components <= 0 || values.size() != times.size() * perKey) {
                return fail(QStringLiteral("animation %1: its values do not match its keys").arg(animation.name));
            }
            channel.times.assign(times.begin(), times.end());
            channel.values.assign(values.begin(), values.end());
            animation.duration = std::max(animation.duration, channel.times.back());
            animation.channels.push_back(std::move(channel));
        }
        if (!animation.channels.empty()) {
            scene.animations.push_back(std::move(animation));
        }
    }
    return scene;
}

void Scene::sampleChannel(const Channel &c, float t, float *out) const
{
    const int n = c.components;
    const size_t keys = c.times.size();
    const bool cubic = c.interpolation == Channel::Interpolation::CubicSpline;
    const auto value = [&](size_t key) {
        return c.values.data() + key * size_t(n) * (cubic ? 3 : 1) + (cubic ? size_t(n) : 0);
    };
    if (keys == 1 || t <= c.times.front()) {
        std::copy_n(value(0), n, out);
        return;
    }
    if (t >= c.times.back()) {
        std::copy_n(value(keys - 1), n, out);
        return;
    }
    const size_t k = size_t(std::upper_bound(c.times.begin(), c.times.end(), t) - c.times.begin()) - 1;
    const float t0 = c.times[k], t1 = c.times[k + 1];
    const float dt = t1 - t0;
    const float s = dt > 0.0f ? (t - t0) / dt : 0.0f;
    const float *a = value(k);
    const float *b = value(k + 1);
    switch (c.interpolation) {
    case Channel::Interpolation::Step:
        std::copy_n(a, n, out);
        return;
    case Channel::Interpolation::CubicSpline: {
        const float *outTangent = c.values.data() + k * size_t(n) * 3 + size_t(2 * n);
        const float *inTangent = c.values.data() + (k + 1) * size_t(n) * 3;
        const float s2 = s * s, s3 = s2 * s;
        for (int i = 0; i < n; ++i) {
            out[i] = (2 * s3 - 3 * s2 + 1) * a[i] + (s3 - 2 * s2 + s) * dt * outTangent[i] + (-2 * s3 + 3 * s2) * b[i] + (s3 - s2) * dt * inTangent[i];
        }
        if (c.target == Channel::Target::Rotation) {
            normalizeQuat(out);
        }
        return;
    }
    case Channel::Interpolation::Linear:
        if (c.target == Channel::Target::Rotation) {
            // Spherical: the shorter way round.
            float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
            float bb[4] = {b[0], b[1], b[2], b[3]};
            if (d < 0.0f) {
                d = -d;
                for (float &x : bb) {
                    x = -x;
                }
            }
            if (d > 0.9995f) {
                for (int i = 0; i < 4; ++i) {
                    out[i] = a[i] + s * (bb[i] - a[i]);
                }
            } else {
                const float theta = std::acos(d);
                const float wa = std::sin((1 - s) * theta) / std::sin(theta);
                const float wb = std::sin(s * theta) / std::sin(theta);
                for (int i = 0; i < 4; ++i) {
                    out[i] = wa * a[i] + wb * bb[i];
                }
            }
            normalizeQuat(out);
            return;
        }
        for (int i = 0; i < n; ++i) {
            out[i] = a[i] + s * (b[i] - a[i]);
        }
        return;
    }
}

void Scene::evaluate(double seconds, SceneState &out) const
{
    out.materials = materials;
    out.lights = lights;
    std::vector<std::array<float, 3>> translation(nodes.size()), scale(nodes.size());
    std::vector<std::array<float, 4>> rotation(nodes.size());
    out.weights.assign(nodes.size(), {});
    for (size_t i = 0; i < nodes.size(); ++i) {
        translation[i] = nodes[i].translation;
        rotation[i] = nodes[i].rotation;
        scale[i] = nodes[i].scale;
        if (nodes[i].mesh >= 0) {
            const Mesh &mesh = meshes[size_t(nodes[i].mesh)];
            const size_t targets = mesh.primitives.empty() ? 0 : mesh.primitives.front().targets.size();
            std::vector<float> w = !nodes[i].weights.empty() ? nodes[i].weights : mesh.weights;
            w.resize(targets, 0.0f);
            out.weights[i] = std::move(w);
        }
    }
    float value[64];
    std::vector<float> many;
    for (const Animation &a : animations) {
        if (a.duration <= 0.0f) {
            continue;
        }
        const auto t = float(std::fmod(seconds * double(a.timeScale), double(a.duration)));
        for (const Channel &c : a.channels) {
            float *v = value;
            if (c.components > 64) {
                many.resize(size_t(c.components));
                v = many.data();
            }
            sampleChannel(c, t, v);
            const auto i = size_t(c.index);
            switch (c.target) {
            case Channel::Target::Translation:
                translation[i] = {v[0], v[1], v[2]};
                break;
            case Channel::Target::Rotation:
                rotation[i] = {v[0], v[1], v[2], v[3]};
                break;
            case Channel::Target::Scale:
                scale[i] = {v[0], v[1], v[2]};
                break;
            case Channel::Target::Weights:
                out.weights[i].assign(v, v + c.components);
                break;
            case Channel::Target::BaseColor:
                out.materials[i].baseColor = {v[0], v[1], v[2], v[3]};
                break;
            case Channel::Target::Metallic:
                out.materials[i].metallic = v[0];
                break;
            case Channel::Target::Roughness:
                out.materials[i].roughness = v[0];
                break;
            case Channel::Target::Emissive:
                out.materials[i].emissive = {v[0], v[1], v[2]};
                break;
            case Channel::Target::EmissiveStrength:
                out.materials[i].emissiveStrength = v[0];
                break;
            case Channel::Target::NormalScale:
                out.materials[i].normalScale = v[0];
                break;
            case Channel::Target::OcclusionStrength:
                out.materials[i].occlusionStrength = v[0];
                break;
            case Channel::Target::AlphaCutoff:
                out.materials[i].alphaCutoff = v[0];
                break;
            case Channel::Target::TextureOffset:
                if (TextureRef *t2 = slotOf(out.materials[i], c.slot)) {
                    t2->offset = {v[0], v[1]};
                }
                break;
            case Channel::Target::TextureScale:
                if (TextureRef *t2 = slotOf(out.materials[i], c.slot)) {
                    t2->scale = {v[0], v[1]};
                }
                break;
            case Channel::Target::TextureRotation:
                if (TextureRef *t2 = slotOf(out.materials[i], c.slot)) {
                    t2->rotation = v[0];
                }
                break;
            case Channel::Target::LightColour:
                out.lights[i].colour = {v[0], v[1], v[2]};
                break;
            case Channel::Target::LightIntensity:
                out.lights[i].intensity = v[0];
                break;
            }
        }
    }
    out.world.assign(nodes.size(), Mat4{});
    const std::function<void(int, const Mat4 &)> walk = [&](int i, const Mat4 &parent) {
        const Node &node = nodes[size_t(i)];
        const Mat4 local = node.matrix ? *node.matrix : Mat4::fromTrs(translation[size_t(i)], rotation[size_t(i)], scale[size_t(i)]);
        out.world[size_t(i)] = parent * local;
        for (const int c : node.children) {
            walk(c, out.world[size_t(i)]);
        }
    };
    for (const int root : roots) {
        walk(root, Mat4{});
    }
}

int Scene::triangleCount() const
{
    std::vector<bool> drawn(nodes.size(), false);
    const std::function<void(int)> mark = [&](int i) {
        drawn[size_t(i)] = true;
        for (const int c : nodes[size_t(i)].children) {
            mark(c);
        }
    };
    for (const int root : roots) {
        mark(root);
    }
    long long count = 0;
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (drawn[i] && nodes[i].mesh >= 0) {
            for (const Primitive &p : meshes[size_t(nodes[i].mesh)].primitives) {
                count += (long long)(p.indices.size() / 3);
            }
        }
    }
    return int(count);
}

float Scene::nearestAbove(float belowY) const
{
    SceneState state;
    evaluate(0.0, state);
    float nearest = std::numeric_limits<float>::infinity();
    std::vector<bool> drawn(nodes.size(), false);
    const std::function<void(int)> mark = [&](int i) {
        drawn[size_t(i)] = true;
        for (const int c : nodes[size_t(i)].children) {
            mark(c);
        }
    };
    for (const int root : roots) {
        mark(root);
    }
    for (size_t n = 0; n < nodes.size(); ++n) {
        if (!drawn[n] || nodes[n].mesh < 0) {
            continue;
        }
        const Mat4 &world = state.world[n];
        for (const Primitive &p : meshes[size_t(nodes[n].mesh)].primitives) {
            for (size_t i = 0; i + 2 < p.indices.size(); i += 3) {
                Vec3 v[3];
                for (int k = 0; k < 3; ++k) {
                    const float *q = &p.positions[size_t(p.indices[i + size_t(k)]) * 3];
                    v[k] = world.transformPoint({q[0], q[1], q[2]});
                }
                const Vec3 c = closestToOrigin(v[0], v[1], v[2]);
                if (c[1] >= belowY) {
                    nearest = std::min(nearest, length(c));
                } else {
                    for (const Vec3 &corner : v) {
                        if (corner[1] >= belowY) {
                            nearest = std::min(nearest, length(corner));
                        }
                    }
                }
            }
        }
    }
    return nearest;
}

QStringList Scene::keepMotionComfortable()
{
    // The brief's limits, as seen from the eyes (the origin).
    constexpr float kLargeDegrees = 10.0f; //!< bigger than this across: a large thing
    constexpr float kLargeSpeed = 2.0f; //!< degrees a second
    constexpr float kSmallSpeed = 30.0f;
    constexpr float kApproach = 0.5f; //!< metres a second
    constexpr float kDegrees = 57.29578f;
    QStringList slowed;
    // Each mesh's bounds (centre, radius) in its own space, and how many metres one unit of its texture coordinates
    // spans (for textures that move).
    struct Bounds {
        Vec3 centre{0, 0, 0};
        float radius = 0.0f;
        float metresPerUv = 0.0f;
        float nearest = 1e9f; //!< its vertex nearest the eyes at the start
    };
    std::vector<Bounds> bounds(meshes.size());
    for (size_t m = 0; m < meshes.size(); ++m) {
        Vec3 lo{1e9f, 1e9f, 1e9f}, hi{-1e9f, -1e9f, -1e9f};
        std::vector<float> ratios;
        for (const Primitive &p : meshes[m].primitives) {
            for (size_t v = 0; v < p.vertexCount(); ++v) {
                for (int k = 0; k < 3; ++k) {
                    lo[size_t(k)] = std::min(lo[size_t(k)], p.positions[v * 3 + size_t(k)]);
                    hi[size_t(k)] = std::max(hi[size_t(k)], p.positions[v * 3 + size_t(k)]);
                }
            }
            for (size_t i = 0; i + 2 < p.indices.size() && ratios.size() < 4000; i += 3 * std::max<size_t>(1, p.indices.size() / 12000)) {
                const size_t a = p.indices[i], b = p.indices[i + 1];
                const float dx = p.positions[a * 3] - p.positions[b * 3], dy = p.positions[a * 3 + 1] - p.positions[b * 3 + 1],
                            dz = p.positions[a * 3 + 2] - p.positions[b * 3 + 2];
                const float du = p.uv0[a * 2] - p.uv0[b * 2], dv = p.uv0[a * 2 + 1] - p.uv0[b * 2 + 1];
                const float uv = std::sqrt(du * du + dv * dv);
                if (uv > 1e-6f) {
                    ratios.push_back(std::sqrt(dx * dx + dy * dy + dz * dz) / uv);
                }
            }
        }
        bounds[m].centre = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
        bounds[m].radius = length(sub(hi, lo)) / 2;
        if (!ratios.empty()) {
            std::nth_element(ratios.begin(), ratios.begin() + std::ptrdiff_t(ratios.size() / 2), ratios.end());
            bounds[m].metresPerUv = ratios[ratios.size() / 2];
        }
    }
    SceneState start;
    evaluate(0.0, start);
    for (size_t n = 0; n < nodes.size(); ++n) {
        if (nodes[n].mesh < 0) {
            continue;
        }
        for (const Primitive &p : meshes[size_t(nodes[n].mesh)].primitives) {
            for (size_t v = 0; v < p.vertexCount(); v += std::max<size_t>(1, p.vertexCount() / 4000)) {
                const Vec3 w = start.world[n].transformPoint({p.positions[v * 3], p.positions[v * 3 + 1], p.positions[v * 3 + 2]});
                bounds[size_t(nodes[n].mesh)].nearest = std::min(bounds[size_t(nodes[n].mesh)].nearest, length(w));
            }
        }
    }
    for (Animation &a : animations) {
        if (a.duration <= 0.0f) {
            continue;
        }
        float worst = 1.0f; // the most this animation's speed is over its limit
        QString why;
        const int steps = std::clamp(int(a.duration * 8.0f), 16, 4000);
        const float dt = a.duration / float(steps);
        Animation only = a;
        only.timeScale = 1.0f;
        Scene one = *this;
        one.animations = {only};
        SceneState before, after;
        one.evaluate(0.0, before);
        for (int s = 1; s <= steps; ++s) {
            // Up to just before the loop's end: going back to the start is a jump, not motion (a tiling texture's
            // offset returns by whole repeats, which shows nothing).
            one.evaluate(std::min(double(dt) * s, double(a.duration) - 1e-3), after);
            // Objects: their bounds' centre as seen from the eyes.
            for (size_t n = 0; n < nodes.size(); ++n) {
                if (nodes[n].mesh < 0) {
                    continue;
                }
                const Bounds &b = bounds[size_t(nodes[n].mesh)];
                const Vec3 p0 = before.world[n].transformPoint(b.centre), p1 = after.world[n].transformPoint(b.centre);
                const float d0 = length(p0), d1 = length(p1);
                if (d0 < 1e-3f || d1 < 1e-3f) {
                    continue;
                }
                const float cosAngle = std::clamp(dot(p0, p1) / (d0 * d1), -1.0f, 1.0f);
                const float speed = std::acos(cosAngle) * kDegrees / dt;
                const float size = 2.0f * std::atan(b.radius / std::max(d1, 1e-3f)) * kDegrees;
                const float limit = size > kLargeDegrees ? kLargeSpeed : kSmallSpeed;
                if (speed / limit > worst) {
                    worst = speed / limit;
                    why = QStringLiteral("%1 moves %2 degrees a second").arg(nodes[n].name).arg(double(speed), 0, 'f', 1);
                }
                const float approach = (d0 - d1) / dt;
                if (approach / kApproach > worst) {
                    worst = approach / kApproach;
                    why = QStringLiteral("%1 comes nearer at %2 m/s").arg(nodes[n].name).arg(double(approach), 0, 'f', 2);
                }
            }
            for (const Channel &c : a.channels) {
                // Shapes changing: their vertices' speed, at their distance.
                if (c.target == Channel::Target::Weights) {
                    const auto n = size_t(c.index);
                    const Mesh &mesh = meshes[size_t(nodes[n].mesh)];
                    float fastest = 0.0f;
                    for (const Primitive &p : mesh.primitives) {
                        for (size_t v = 0; v < p.vertexCount(); v += std::max<size_t>(1, p.vertexCount() / 2000)) {
                            Vec3 moved{0, 0, 0};
                            for (size_t t = 0; t < p.targets.size() && t < after.weights[n].size(); ++t) {
                                if (p.targets[t].positions.empty()) {
                                    continue;
                                }
                                const float dw = after.weights[n][t] - before.weights[n][t];
                                for (int k = 0; k < 3; ++k) {
                                    moved[size_t(k)] += dw * p.targets[t].positions[v * 3 + size_t(k)];
                                }
                            }
                            const Vec3 at = before.world[n].transformPoint({p.positions[v * 3], p.positions[v * 3 + 1], p.positions[v * 3 + 2]});
                            fastest = std::max(fastest, length(moved) / std::max(length(at), 0.5f));
                        }
                    }
                    const float speed = fastest * kDegrees / dt;
                    if (speed / kLargeSpeed > worst) {
                        worst = speed / kLargeSpeed;
                        why = QStringLiteral("%1's shape moves %2 degrees a second").arg(nodes[n].name).arg(double(speed), 0, 'f', 1);
                    }
                }
                // A texture sliding across a surface: as fast as its pattern moves over the nearest part.
                if (c.target == Channel::Target::TextureOffset) {
                    const auto mi = size_t(c.index);
                    const TextureRef *t0 = slotOf(before.materials[mi], c.slot);
                    const TextureRef *t1 = slotOf(after.materials[mi], c.slot);
                    const float du = t1->offset[0] - t0->offset[0], dv = t1->offset[1] - t0->offset[1];
                    for (size_t n = 0; n < nodes.size(); ++n) {
                        if (nodes[n].mesh < 0) {
                            continue;
                        }
                        const Mesh &mesh = meshes[size_t(nodes[n].mesh)];
                        if (std::none_of(mesh.primitives.begin(), mesh.primitives.end(), [&](const Primitive &p) {
                                return p.material == int(mi);
                            })) {
                            continue;
                        }
                        const Bounds &b = bounds[size_t(nodes[n].mesh)];
                        const float scaleUv = std::max(std::fabs(t1->scale[0]), std::fabs(t1->scale[1]));
                        const float metres = std::sqrt(du * du + dv * dv) / std::max(scaleUv, 1e-6f) * b.metresPerUv;
                        const float speed = metres / std::max(b.nearest, 0.5f) * kDegrees / dt;
                        if (speed / kLargeSpeed > worst) {
                            worst = speed / kLargeSpeed;
                            why = QStringLiteral("%1's texture slides %2 degrees a second").arg(nodes[n].name).arg(double(speed), 0, 'f', 1);
                        }
                    }
                }
            }
            std::swap(before, after);
        }
        if (worst > 1.0f) {
            a.timeScale = 1.0f / worst;
            slowed << QStringLiteral("%1 slowed to %2 % (%3)").arg(a.name).arg(int(std::lround(100.0f / worst))).arg(why);
        }
    }
    return slowed;
}

} // namespace RiftHome::Room

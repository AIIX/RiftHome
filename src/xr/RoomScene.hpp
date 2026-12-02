// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>

#include <array>
#include <optional>
#include <vector>

namespace RiftHome::Room
{

/*!
 * A room's 3D scene: standard glTF 2.0 (a .glb) as data, played as a glTF viewer plays it. What a room may use:
 * meshes of triangles with morph targets; metallic-roughness and unlit (KHR_materials_unlit) materials, emissive with
 * KHR_materials_emissive_strength, KHR_materials_ior, alpha MASK and BLEND, texture placement (KHR_texture_transform);
 * directional lights (KHR_lights_punctual); animations of nodes, morph weights and material and light values
 * (KHR_animation_pointer), each looping. No code of any kind.
 */

//! Column-major 4x4, as glTF and GLSL store it.
struct Mat4 {
    std::array<float, 16> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    Mat4 operator*(const Mat4 &o) const;
    std::array<float, 3> transformPoint(const std::array<float, 3> &p) const;
    static Mat4 fromTrs(const std::array<float, 3> &t, const std::array<float, 4> &r, const std::array<float, 3> &s);
};

//! A texture as a material uses it: which texture, which set of coordinates, where it sits (KHR_texture_transform).
struct TextureRef {
    int texture = -1;
    int texCoord = 0;
    std::array<float, 2> offset{0.0f, 0.0f};
    std::array<float, 2> scale{1.0f, 1.0f};
    float rotation = 0.0f;
    //! uv' = M * (u, v, 1): the transform's two rows (glTF's offset * rotation * scale).
    std::array<float, 6> matrix() const;
};

enum class AlphaMode { Opaque, Mask, Blend };

struct Material {
    QString name;
    std::array<float, 4> baseColor{1.0f, 1.0f, 1.0f, 1.0f}; //!< linear
    float metallic = 1.0f;
    float roughness = 1.0f;
    std::array<float, 3> emissive{0.0f, 0.0f, 0.0f};
    float emissiveStrength = 1.0f;
    float normalScale = 1.0f;
    float occlusionStrength = 1.0f;
    float ior = 1.5f;
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5f;
    bool doubleSided = false;
    bool unlit = false;
    TextureRef baseColorTexture;
    TextureRef metallicRoughnessTexture;
    TextureRef normalTexture;
    TextureRef occlusionTexture;
    TextureRef emissiveTexture;
};

struct Texture {
    int image = -1;
    //! glTF's wrap modes: 10497 repeat, 33071 clamp, 33648 mirrored repeat.
    int wrapS = 10497;
    int wrapT = 10497;
    bool nearest = false; //!< magnification by the nearest texel (glTF 9728)
};

//! How a picture is stored on the GPU: colour (sRGB) or data (linear: normals, metal and roughness, occlusion).
enum class ImageUse { Unused, Colour, Data };

struct Image {
    QString name;
    QImage image; //!< RGBA8888, straight alpha
    ImageUse use = ImageUse::Unused;
    bool alphaTested = false; //!< the base colour of a MASK material: its mip levels keep their coverage
    float alphaCutoff = 0.5f;
};

struct MorphTarget {
    std::vector<float> positions; //!< 3 a vertex (deltas), or empty
    std::vector<float> normals; //!< 3 a vertex (deltas), or empty
};

struct Primitive {
    std::vector<float> positions; //!< 3 a vertex
    std::vector<float> normals; //!< 3 a vertex (made flat from the triangles when the file has none)
    std::vector<float> uv0; //!< 2 a vertex (0 when none)
    std::vector<float> uv1;
    std::vector<float> tangents; //!< 4 a vertex, or empty: made from the coordinates where they are needed
    std::vector<uint32_t> indices;
    int material = -1;
    std::vector<MorphTarget> targets;
    size_t vertexCount() const
    {
        return positions.size() / 3;
    }
};

struct Mesh {
    QString name;
    std::vector<Primitive> primitives;
    std::vector<float> weights; //!< the morph targets' default weights
};

struct Light {
    enum class Kind { Directional, Point, Spot } kind = Kind::Directional;
    std::array<float, 3> colour{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f; //!< directional: lux
};

struct Node {
    QString name;
    int mesh = -1;
    int light = -1;
    std::vector<int> children;
    std::array<float, 3> translation{0.0f, 0.0f, 0.0f};
    std::array<float, 4> rotation{0.0f, 0.0f, 0.0f, 1.0f}; //!< x, y, z, w
    std::array<float, 3> scale{1.0f, 1.0f, 1.0f};
    std::optional<Mat4> matrix; //!< instead of the three above (not animated)
    std::vector<float> weights; //!< overrides the mesh's
};

//! One animated value: a node's translation, rotation, scale or morph weights, or a material or light value.
struct Channel {
    enum class Target {
        Translation,
        Rotation,
        Scale,
        Weights,
        BaseColor,
        Metallic,
        Roughness,
        Emissive,
        EmissiveStrength,
        NormalScale,
        OcclusionStrength,
        AlphaCutoff,
        TextureOffset,
        TextureScale,
        TextureRotation,
        LightColour,
        LightIntensity,
    } target = Target::Translation;
    int index = -1; //!< the node, material or light
    int slot = 0; //!< the texture (TextureOffset/Scale/Rotation): 0 base colour, 1 metal/roughness, 2 normal, 3 occlusion, 4 emissive
    enum class Interpolation { Linear, Step, CubicSpline } interpolation = Interpolation::Linear;
    std::vector<float> times;
    std::vector<float> values; //!< components a key (three times that for cubic splines: in-tangent, value, out-tangent)
    int components = 1;
};

struct Animation {
    QString name;
    std::vector<Channel> channels;
    float duration = 0.0f; //!< seconds; it loops
    float timeScale = 1.0f; //!< below 1 when slowed for comfort
};

//! The scene at a moment: where each node is, its morph weights, the materials' and lights' values.
struct SceneState {
    std::vector<Mat4> world; //!< a node
    std::vector<std::vector<float>> weights; //!< a node (its mesh's morph targets), empty when it has none
    std::vector<Material> materials;
    std::vector<Light> lights;
};

class Scene
{
public:
    //! The scene in a .glb; nothing (and @p error) when it cannot be read or needs what Rift Home does not play.
    static std::optional<Scene> fromGlb(const QByteArray &glb, QString *error);

    std::vector<Node> nodes;
    std::vector<int> roots; //!< the default scene's
    std::vector<Mesh> meshes;
    std::vector<Material> materials;
    std::vector<Texture> textures;
    std::vector<Image> images;
    std::vector<Light> lights;
    std::vector<Animation> animations;
    std::vector<int> parents; //!< a node's parent, -1 for a root
    QStringList notes; //!< what was left out (unsupported pointers, primitive modes), for the log

    //! The scene at @p seconds since the room opened (each animation looping on its own).
    void evaluate(double seconds, SceneState &out) const;
    int triangleCount() const;
    /*!
     * The nearest point of solid geometry to the eyes (the origin), metres, ignoring what lies below @p belowY (the
     * ground and the water, at the floor): what windows must stay in front of. At the scene's start.
     */
    float nearestAbove(float belowY) const;
    /*!
     * Comfort (the brief's rules): each animation's motion as seen from the eyes, sampled over its loop; one going
     * faster is slowed (timeScale). Returns what was slowed, for the log.
     */
    QStringList keepMotionComfortable();

private:
    void sampleChannel(const Channel &channel, float t, float *out) const;
};

} // namespace RiftHome::Room

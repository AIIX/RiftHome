#version 450
// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
// A room's scene (standard glTF): a node's mesh with its morph targets blended, in the room's place, for one eye.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv0;
layout(location = 3) in vec2 inUv1;
layout(location = 4) in vec4 inTangent; // w 0: the file has none, made in the fragment shader

layout(set = 0, binding = 0) uniform Frame {
    mat4 viewProjection[4]; // the eyes, then their mirror images under the room's mirror (its water)
    vec4 eye[4]; // the eyes' positions, then their mirror images'
    mat4 skyFromWorld; // directions from the room's space into the sky picture's
    vec4 irradiance[9]; // the sky's diffuse light, spherical harmonics
    vec4 lightDirection[2]; // where directional lights shine towards (world), w: on
    vec4 lightColour[2]; // their light falling on a surface facing them
    vec4 params; // x: brightness (Settings, cinema), y: the sky picture's width, z: its mip levels
    vec4 mirror; // the mirror's plane: normal (xyz), dot(normal, a point on it) (w)
    vec4 eyeRight[2]; // an eye's right (xyz) and its picture's width a radian (w, in texture coordinates)
    vec4 eyeUp[2]; // its up and its height a radian
    vec4 params2; // xy: one pixel in texture coordinates; z: a mirror is drawn
} frame;

layout(std430, set = 0, binding = 1) readonly buffer Nodes {
    mat4 matrices[]; // a node: its world matrix, then its normals' matrix
} nodes;

layout(std430, set = 0, binding = 3) readonly buffer Morph {
    vec4 deltas[]; // a target, a vertex: position, then normal
} morph;

layout(push_constant) uniform Push {
    int eye;
    int node;
    int material;
    int firstVertex;
    int morphBase;
    int vertexCount;
    int targetCount;
    int pass; // 0 drawn, 1 the mirror itself (the water: its reflection from the mirror image), 2 into the mirror image
    ivec4 targets[2];
    vec4 weights[2];
} pc;

layout(location = 0) out vec3 worldPosition;
layout(location = 1) out vec3 worldNormal;
layout(location = 2) out vec4 worldTangent;
layout(location = 3) out vec2 uv0;
layout(location = 4) out vec2 uv1;

void main()
{
    vec3 position = inPosition;
    vec3 normal = inNormal;
    const int vertex = gl_VertexIndex - pc.firstVertex;
    for (int k = 0; k < pc.targetCount; ++k) {
        const int target = pc.targets[k / 4][k % 4];
        const float weight = pc.weights[k / 4][k % 4];
        const int at = pc.morphBase + (target * pc.vertexCount + vertex) * 2;
        position += weight * morph.deltas[at].xyz;
        normal += weight * morph.deltas[at + 1].xyz;
    }
    const mat4 world = nodes.matrices[pc.node * 2];
    const mat3 normals = mat3(nodes.matrices[pc.node * 2 + 1]);
    const vec4 p = world * vec4(position, 1.0);
    worldPosition = p.xyz;
    worldNormal = normalize(normals * normal);
    worldTangent = vec4(inTangent.w != 0.0 ? normalize(mat3(world) * inTangent.xyz) : vec3(0.0), inTangent.w);
    uv0 = inUv0;
    uv1 = inUv1;
    gl_Position = frame.viewProjection[pc.eye] * p;
}

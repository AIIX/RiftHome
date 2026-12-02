#version 450
// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
// A room's scene, shaded as glTF 2.0 says: unlit (KHR_materials_unlit) baked colour, or metallic-roughness lit by the
// room's own sky (its reflection, sampled sharp at the picture's own size, and its diffuse light) and directional
// lights; normal maps, occlusion, emission (KHR_materials_emissive_strength), KHR_materials_ior, texture placement
// (KHR_texture_transform); alpha MASK through alpha to coverage (smooth edges with 4x multisampling), BLEND
// premultiplied. Linear light out, times the room's brightness (Settings, dimmed in cinema).

layout(location = 0) in vec3 worldPosition;
layout(location = 1) in vec3 worldNormal;
layout(location = 2) in vec4 worldTangent;
layout(location = 3) in vec2 uv0;
layout(location = 4) in vec2 uv1;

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

struct Material {
    vec4 baseColor;
    vec4 emissive; // rgb, strength
    vec4 pbr; // metallic, roughness, normal scale, occlusion strength
    vec4 misc; // alpha cutoff, ior, alpha mode (0 opaque, 1 mask, 2 blend), unlit
    vec4 textures[10]; // a texture slot: its transform's two rows; [2k].w its coordinate set
};

layout(std430, set = 0, binding = 2) readonly buffer Materials {
    Material materials[];
};

layout(set = 0, binding = 4) uniform sampler2D sky;
layout(set = 0, binding = 5) uniform sampler2DArray reflection; // the mirror image, an eye a layer
layout(set = 1, binding = 0) uniform sampler2D baseColorTexture;
layout(set = 1, binding = 1) uniform sampler2D metallicRoughnessTexture;
layout(set = 1, binding = 2) uniform sampler2D normalTexture;
layout(set = 1, binding = 3) uniform sampler2D occlusionTexture;
layout(set = 1, binding = 4) uniform sampler2D emissiveTexture;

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

layout(location = 0) out vec4 colour;

const float PI = 3.14159265;

vec2 placed(Material m, int slot)
{
    const vec4 row0 = m.textures[slot * 2];
    const vec4 row1 = m.textures[slot * 2 + 1];
    const vec3 uv = vec3(row0.w > 0.5 ? uv1 : uv0, 1.0);
    return vec2(dot(row0.xyz, uv), dot(row1.xyz, uv));
}

// The sky picture at a direction (world), at a mip level: equirectangular, straight ahead (-Z) its middle.
vec3 skyAt(vec3 direction, float level)
{
    const vec3 d = normalize(mat3(frame.skyFromWorld) * direction);
    const vec2 uv = vec2(atan(d.x, -d.z) / (2.0 * PI) + 0.5, acos(clamp(d.y, -1.0, 1.0)) / PI);
    return textureLod(sky, uv, level).rgb;
}

vec3 diffuseLight(vec3 n)
{
    const vec3 d = normalize(mat3(frame.skyFromWorld) * n);
    const float basis[9] = float[9](0.282095, 0.488603 * d.y, 0.488603 * d.z, 0.488603 * d.x, 1.092548 * d.x * d.y,
                                    1.092548 * d.y * d.z, 0.315392 * (3.0 * d.z * d.z - 1.0), 1.092548 * d.x * d.z,
                                    0.546274 * (d.x * d.x - d.y * d.y));
    vec3 light = vec3(0.0);
    for (int k = 0; k < 9; ++k) {
        light += frame.irradiance[k].rgb * basis[k];
    }
    return max(light, vec3(0.0));
}

// Image-based lighting's split sum, analytically (Karis, "Physically Based Shading on Mobile").
vec2 environmentBrdf(float roughness, float nDotV)
{
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    const vec4 r = roughness * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * nDotV)) * r.x + r.y;
    return vec2(-1.04, 1.04) * a004 + r.zw;
}

void main()
{
    const Material m = materials[pc.material];
    if (pc.pass == 2 && dot(frame.mirror.xyz, worldPosition) < frame.mirror.w) {
        discard; // under the water: not in its reflection
    }
    vec4 base = m.baseColor * texture(baseColorTexture, placed(m, 0));
    const int alphaMode = int(m.misc.z + 0.5);
    float alpha = base.a;
    if (alphaMode == 1 && pc.pass == 2) {
        if (base.a < m.misc.x) {
            discard; // the mirror image is drawn without multisampling
        }
        alpha = 1.0;
    } else if (alphaMode == 1) {
        // Alpha to coverage, sharpened to about a pixel: cut-outs (leaves) with smooth, steady edges.
        alpha = clamp((base.a - m.misc.x) / max(fwidth(base.a), 1e-4) + 0.5, 0.0, 1.0);
    } else if (alphaMode == 0) {
        alpha = 1.0;
    }
    vec3 shaded;
    if (m.misc.w > 0.5) {
        shaded = base.rgb; // baked: as it is
    } else {
        vec3 n = normalize(worldNormal);
        if (!gl_FrontFacing) {
            n = -n; // double-sided: the side seen
        }
        const vec3 v = normalize(frame.eye[pc.eye].xyz - worldPosition);
        // The normal map, in the tangent frame of the file or made from the coordinates' change across the pixel.
        const vec2 nuv = placed(m, 2);
        vec3 t, b;
        if (worldTangent.w != 0.0) {
            t = normalize(worldTangent.xyz - n * dot(n, worldTangent.xyz));
            b = cross(n, t) * worldTangent.w;
        } else {
            const vec3 dp1 = dFdx(worldPosition), dp2 = dFdy(worldPosition);
            const vec2 duv1 = dFdx(nuv), duv2 = dFdy(nuv);
            const vec3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
            t = dp2perp * duv1.x + dp1perp * duv2.x;
            b = dp2perp * duv1.y + dp1perp * duv2.y;
            const float invMax = inversesqrt(max(max(dot(t, t), dot(b, b)), 1e-20));
            t *= invMax;
            b *= invMax;
        }
        vec3 tn = texture(normalTexture, nuv).xyz * 2.0 - 1.0;
        tn.xy *= m.pbr.z;
        n = normalize(mat3(t, b, n) * tn);
        const vec4 mr = texture(metallicRoughnessTexture, placed(m, 1));
        const float metallic = clamp(m.pbr.x * mr.b, 0.0, 1.0);
        const float roughness = clamp(m.pbr.y * mr.g, 0.02, 1.0);
        const float occlusion = mix(1.0, texture(occlusionTexture, placed(m, 3)).r, m.pbr.w);
        const float dielectric = pow((m.misc.y - 1.0) / (m.misc.y + 1.0), 2.0);
        const vec3 f0 = mix(vec3(dielectric), base.rgb, metallic);
        const float nDotV = clamp(dot(n, v), 1e-4, 1.0);
        // The sky reflected: as sharp as the surface's roughness and the pixel's footprint allow, never sharper than
        // the picture (no shimmer), never softer (the mountains stay sharp in calm water).
        vec3 r = reflect(-v, n);
        const float texelAngle = 2.0 * PI / frame.params.y;
        const float footprint = max(length(dFdx(r)), length(dFdy(r)));
        const float blur = roughness * roughness * 2.0;
        const float level = clamp(log2(max(max(footprint, blur) / texelAngle, 1.0)), 0.0, frame.params.z - 1.0);
        const vec2 brdf = environmentBrdf(roughness, nDotV);
        vec3 reflected = skyAt(r, level);
        if (pc.pass == 1) {
            // The mirror (the water): the scene's mirror image where it has something (the trees, the shore), moved as
            // the ripples turn the reflection; the sky elsewhere.
            const vec3 still = reflect(-v, frame.mirror.xyz); // the reflection from still water
            const vec3 turned = r - still;
            const vec2 at = gl_FragCoord.xy * frame.params2.xy
                + vec2(dot(turned, frame.eyeRight[pc.eye].xyz) * frame.eyeRight[pc.eye].w, -dot(turned, frame.eyeUp[pc.eye].xyz) * frame.eyeUp[pc.eye].w);
            // Past the mirror image's edge (a ripple pointing out of the view): the sky's reflection, not its edge
            // stretched.
            const vec2 inside = step(vec2(0.0), at) * step(at, vec2(1.0));
            const vec4 image = texture(reflection, vec3(clamp(at, vec2(0.0), vec2(1.0)), float(pc.eye))) * (inside.x * inside.y);
            reflected = image.rgb + (1.0 - image.a) * reflected;
        }
        vec3 lit = reflected * (f0 * brdf.x + brdf.y) * occlusion;
        lit += diffuseLight(n) * base.rgb * (1.0 - metallic) * occlusion;
        for (int i = 0; i < 2; ++i) {
            if (frame.lightDirection[i].w < 0.5) {
                continue;
            }
            const vec3 l = -normalize(frame.lightDirection[i].xyz);
            const float nDotL = clamp(dot(n, l), 0.0, 1.0);
            if (nDotL <= 0.0) {
                continue;
            }
            const vec3 h = normalize(l + v);
            const float a = roughness * roughness;
            const float a2 = a * a;
            const float nDotH = clamp(dot(n, h), 0.0, 1.0);
            const float d = a2 / (PI * pow(nDotH * nDotH * (a2 - 1.0) + 1.0, 2.0));
            const float k = a / 2.0;
            const float g = (nDotV / (nDotV * (1.0 - k) + k)) * (nDotL / (nDotL * (1.0 - k) + k));
            const vec3 f = f0 + (1.0 - f0) * pow(1.0 - clamp(dot(v, h), 0.0, 1.0), 5.0);
            const vec3 specular = d * g * f / max(4.0 * nDotV * nDotL, 1e-4);
            const vec3 diffuse = (1.0 - f) * (1.0 - metallic) * base.rgb / PI;
            lit += (diffuse + specular) * frame.lightColour[i].rgb * nDotL;
        }
        shaded = lit;
    }
    shaded += m.emissive.rgb * m.emissive.w * texture(emissiveTexture, placed(m, 4)).rgb;
    if (pc.pass != 2) {
        shaded *= frame.params.x; // the mirror image is lit when it is shown
    }
    colour = alphaMode == 2 ? vec4(shaded * alpha, alpha) : vec4(shaded, alpha);
}

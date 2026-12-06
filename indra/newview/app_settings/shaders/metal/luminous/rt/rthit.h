// The lighting of a traced hit: the raster's deferred and forward lighting ported to a point that has no G-buffer.
// Every function takes its inputs explicitly. Positions and directions are in scene space unless named eye space;
// the probe functions work in the frame's eye space, as the raster's do.

#ifndef LUMINOUS_RT_HIT_H
#define LUMINOUS_RT_HIT_H

#include <metal_stdlib>
#include <metal_raytracing>
#include "rtshared.h"
#include "rtutil.h"

using namespace metal;
using namespace metal::raytracing;

namespace luminous_rt
{
constexpr sampler kProbeSampler(filter::linear, mip_filter::linear, address::clamp_to_edge);
constexpr sampler kLookupSampler(filter::linear, address::clamp_to_edge);
constexpr sampler kProjectorSampler(filter::linear, mip_filter::linear, address::clamp_to_edge);
// the terrain's alpha ramp, clamped as the terrain pool binds it
constexpr sampler kRampSampler(filter::linear, address::clamp_to_edge);

constant int kRefSampleCount = 32; // REF_SAMPLE_COUNT
constant float kPi = 3.14159265358979;
constant float kDeferredLightFalloff = 0.5; // pipeline.cpp's DEFERRED_LIGHT_FALLOFF: the table's falloff is the raw one x this
constant uint kForwardLightUnits = 8u;      // light units a forward pass has; the table's first ones are flagged forward

/// The raster's probe system and lookups at the shade stage.
struct HitTextures
{
    texturecube_array<float> probes;
    texturecube_array<float> irradiance;
    texture2d<float> brdf;
    texture2d<float> lightFunc;
};

/// The hit's surface: position, normals and tangent from its triangle.
struct HitPoint
{
    float3 P;     ///< scene space
    float3 Ng;    ///< geometric normal, toward the ray's origin
    float3 N;     ///< interpolated vertex normal, unflipped (the geometric one where none)
    float4 T;     ///< tangent xyz, w its sign; w 0: none
    float front;  ///< 1 front face, -1 back face: the raster's gl_FrontFacing
    float4 colour; ///< the vertex colour, 0-1; white where the geometry has none
    bool ok;
};

/// The hit's material as the raster's programs read it.
struct HitMaterial
{
    float3 base;         ///< linear
    float alpha;         ///< texture alpha times the factor's
    float3 N;            ///< shaded normal, normal map included, flipped for back faces
    float rough;
    float metal;
    float ao;
    float3 emissive;     ///< PBR: linear emissive
    float4 spec;         ///< legacy: rgb specular (linear), a glossiness
    float env;           ///< legacy: environment intensity
    float emissiveMask;  ///< legacy: the share of the colour that is its own (getEmissive)
    float texAlpha;      ///< the base texture's alpha alone (the glow pass's mask)
    bool discarded;      ///< the drawn program discards the fragment here (terrain materials below their minimum alpha)
};

inline float3 linearToSrgb(float3 c)
{
    c = max(c, float3(0.0));
    return select(1.055 * pow(c, float3(1.0 / 2.4)) - 0.055, c * 12.92, c < float3(0.0031308));
}

inline float3 eyeVector(constant RTFrameConstants& k, float3 v)
{
    return (k.viewFromScene * float4(v, 0.0)).xyz;
}

inline float3 eyePoint(constant RTFrameConstants& k, float3 p)
{
    return (k.viewFromScene * float4(p, 1.0)).xyz;
}

/// deferredUtil.glsl's clampHDRRange.
inline float3 clampHDRRange(float3 c)
{
    c = select(c, float3(1.0), isinf(c));
    c = select(c, float3(0.0), isnan(c));
    return clamp(c, float3(0.0), float3(11.2));
}

/// The hit triangle's corners by index, the position at the barycentric coordinates, the geometric normal toward
/// the ray's origin, and the vertex normal and tangent interpolated, through the instance's transforms.
inline HitPoint hitGeometry(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, thread const RTHit& hit,
                            float3 dir)
{
    HitPoint h;
    h.ok = false;
    h.P = float3(0.0);
    h.Ng = -dir;
    h.N = -dir;
    h.T = float4(0.0);
    h.front = (hit.flags & RT_HIT_FRONT) != 0 ? 1.0 : -1.0;
    h.colour = float4(1.0);
    if (inst.mesh >= scene.meshCount)
    {
        return h;
    }
    const device RTMeshRecord& mesh = scene.meshes[inst.mesh];
    if (hit.geometry >= mesh.geometryCount)
    {
        return h;
    }
    const device RTGeometryRecord& g = scene.geometries[mesh.firstGeometry + hit.geometry];
    if (g.positions == nullptr || g.indices == nullptr || hit.primitive >= g.triangleCount)
    {
        return h;
    }
    uint3 i;
    if ((g.flags & RT_GEOMETRY_INDEX32) != 0)
    {
        const device uint* ix = (const device uint*)g.indices + hit.primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    else
    {
        const device ushort* ix = (const device ushort*)g.indices + hit.primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    if (max(i.x, max(i.y, i.z)) >= g.vertexCount)
    {
        return h;
    }
    const float3 w = float3(1.0 - hit.bary.x - hit.bary.y, hit.bary.x, hit.bary.y);
    const float3 p0 = g.positions[i.x].xyz;
    const float3 p1 = g.positions[i.y].xyz;
    const float3 p2 = g.positions[i.z].xyz;
    const float4 po = float4(p0 * w.x + p1 * w.y + p2 * w.z, 1.0);
    h.P = float3(dot(inst.objectToScene[0], po), dot(inst.objectToScene[1], po), dot(inst.objectToScene[2], po));
    const float3 n_object = cross(p1 - p0, p2 - p0);
    float3 ng = float3(dot(inst.normalToScene[0].xyz, n_object), dot(inst.normalToScene[1].xyz, n_object),
                       dot(inst.normalToScene[2].xyz, n_object));
    ng = dot(ng, ng) > 0.0 ? normalize(ng) : -dir;
    h.Ng = dot(ng, dir) > 0.0 ? -ng : ng;
    h.N = h.Ng;
    if (g.normals != nullptr)
    {
        const float3 n = g.normals[i.x].xyz * w.x + g.normals[i.y].xyz * w.y + g.normals[i.z].xyz * w.z;
        const float3 ns = float3(dot(inst.normalToScene[0].xyz, n), dot(inst.normalToScene[1].xyz, n),
                                 dot(inst.normalToScene[2].xyz, n));
        if (dot(ns, ns) > 0.0)
        {
            h.N = normalize(ns);
        }
        else
        {
            h.N = h.Ng * h.front;
        }
    }
    else
    {
        h.N = h.Ng * h.front; // unflipped: the flip below turns it toward the origin again
    }
    if (g.tangents != nullptr)
    {
        const float4 t = g.tangents[i.x] * w.x + g.tangents[i.y] * w.y + g.tangents[i.z] * w.z;
        const float3 ts = float3(dot(inst.normalToScene[0].xyz, t.xyz), dot(inst.normalToScene[1].xyz, t.xyz),
                                 dot(inst.normalToScene[2].xyz, t.xyz));
        if (dot(ts, ts) > 0.0)
        {
            h.T = float4(normalize(ts), g.tangents[i.x].w < 0.0 ? -1.0 : 1.0);
        }
    }
    if (g.colors != nullptr)
    {
        h.colour = (float4(g.colors[i.x]) * w.x + float4(g.colors[i.y]) * w.y + float4(g.colors[i.z]) * w.z) / 255.0;
    }
    h.ok = all(isfinite(h.P));
    return h;
}

/// A role's texture level at the hit: the footprint's major axis, or with anisotropic filtering the sampler's rule
/// (the major axis over the anisotropy, at least the minor one), with the texel size across the hit triangle's plane.
inline float hitLevel(constant RTFrameConstants& k, constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                      const device RTFaceRecord& face, uint role, uint slot, thread const RTHit& hit)
{
    const float major = hit.footprint;
    const float minor = as_type<float>(hit.spare);
    float footprint = major;
    if (k.anisotropy > 1u && minor > 0.0 && isfinite(minor))
    {
        footprint = max(major / float(k.anisotropy), minor);
    }
    float3 p0;
    float3 e1;
    float3 e2;
    const float3 n = sceneTriangle(scene, inst, hit.geometry, hit.primitive, p0, e1, e2) ? cross(e1, e2) : float3(0.0);
    return textureLevel(scene, inst, face, role, slot, hit.number, footprint, n);
}

/// The footprint's axes in the hit surface's texture coordinates, for anisotropic filtering (anisotropy above 1; not
/// ok otherwise): through the hit triangle's texture coordinates, or the scene's x and y for the ground.
inline HitFootprint hitFootprint(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                                 const device RTInstanceRecord& inst, const device RTFaceRecord& face,
                                 thread const RTHit& hit)
{
    HitFootprint f;
    f.major = float2(0.0);
    f.minor = float2(0.0);
    f.ok = false;
    float3 p0;
    float3 e1;
    float3 e2;
    if (k.anisotropy <= 1u || !sceneTriangle(scene, inst, hit.geometry, hit.primitive, p0, e1, e2))
    {
        return f;
    }
    const float3 n = cross(e1, e2);
    float3 major;
    float3 minor;
    if (!footprintAxes(hit, n, major, minor))
    {
        return f;
    }
    if ((face.flags & RT_FACE_TERRAIN) != 0)
    {
        f.major = major.xy;
        f.minor = minor.xy;
    }
    else
    {
        const device RTTriangle* tri = triangleRecord(scene, inst, hit.geometry, hit.primitive);
        if (tri == nullptr)
        {
            return f;
        }
        const float2 du1 = float2(tri->uv1) - float2(tri->uv0);
        const float2 du2 = float2(tri->uv2) - float2(tri->uv0);
        const float4 r0 = float4(1.0, 0.0, 0.0, 0.0);
        const float4 r1 = float4(0.0, 1.0, 0.0, 0.0);
        f.major = texelStep(major, e1, e2, n, du1, du2, r0, r1, float2(1.0));
        f.minor = texelStep(minor, e1, e2, n, du1, du2, r0, r1, float2(1.0));
    }
    f.ok = all(isfinite(f.major)) && all(isfinite(f.minor));
    return f;
}

/// A role's texture at the hit: filtered over the footprint where anisotropic filtering is on and the footprint is
/// known, else at the role's level.
inline float4 hitSample(constant RTFrameConstants& k, constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                        const device RTFaceRecord& face, uint role, uint slot, thread const RTHit& hit,
                        thread const HitFootprint& fp)
{
    const float2 uv = transformUV(face, role, hit.uv);
    float4 c;
    if (footprintSample(scene, slot, uv, face.xform[role][0], face.xform[role][1], fp, k.anisotropy, c))
    {
        return c;
    }
    return sampleTexture(scene, slot, uv, hitLevel(k, scene, inst, face, role, slot, hit));
}

inline float3 decodedColour(constant RTSceneArgs& scene, uint slot, float3 c)
{
    return (scene.textureInfo[slot] & RT_TEX_SRGB_FORMAT) != 0 ? c : srgbToLinear(c);
}

/// The tangent frame's normal: pbropaqueF.glsl and materialF.glsl's getNormal (vN, vT, vB = sign x cross(vN, vT)).
inline float3 tangentNormal(thread const HitPoint& h, float3 nt)
{
    if (h.T.w == 0.0)
    {
        return h.N;
    }
    const float3 t = h.T.xyz;
    const float3 b = h.T.w * cross(h.N, t);
    const float3 n = nt.x * t + nt.y * b + nt.z * h.N;
    return dot(n, n) > 0.0 ? normalize(n) : h.N;
}

/// The tangent frame of a normal map under a texture transform (textureUtilV.glsl's tangent_space_transform): the
/// tangent turned to the surface direction in which the map's u grows while its v stays, and its sign flipped where
/// the transform mirrors. The frame as it is under an even transform or without a tangent.
inline HitPoint normalMapFrame(thread const HitPoint& h, const device RTFaceRecord& face)
{
    const float4 r0 = face.xform[RT_ROLE_NORMAL][0];
    const float4 r1 = face.xform[RT_ROLE_NORMAL][1];
    const float det = r0.x * r1.y - r0.y * r1.x;
    if (h.T.w == 0.0 || !(abs(det) > 0.0) || !isfinite(det))
    {
        return h;
    }
    // u' = r0.x u + r0.y v: the direction with du' = 1, dv' = 0 is (r1.y, -r1.x) / det in (tangent, bitangent)
    const float3 b = h.T.w * cross(h.N, h.T.xyz);
    const float3 t = (r1.y * h.T.xyz - r1.x * b) * sign(det);
    if (!(dot(t, t) > 0.0))
    {
        return h;
    }
    HitPoint o = h;
    o.T = float4(normalize(t), h.T.w * sign(det));
    return o;
}

/// The level of a terrain texture at the hit: the footprint (as hitLevel takes it) in texels of a texture repeated
/// `per_metre` times a metre.
inline float terrainLevel(constant RTFrameConstants& k, thread const RTHit& hit, texture2d<float> tex, float per_metre)
{
    const float major = hit.footprint;
    const float minor = as_type<float>(hit.spare);
    float footprint = major;
    if (k.anisotropy > 1u && minor > 0.0 && isfinite(minor))
    {
        footprint = max(major / float(k.anisotropy), minor);
    }
    float lod = 0.0;
    if (footprint > 0.0 && per_metre > 0.0)
    {
        lod = 0.5 * log2(float(tex.get_width()) * float(tex.get_height())) + log2(footprint * per_metre);
        lod = isfinite(lod) ? clamp(lod, 0.0, float(max(tex.get_num_mip_levels(), 1u) - 1u)) : 0.0;
    }
    return lod;
}

/// A ground texture at uv (the transform rows r0 and r1 of the hit's scene x, y): filtered over the footprint where
/// anisotropic filtering is on and the footprint is known, else at terrainLevel.
inline float4 terrainSample(constant RTFrameConstants& k, constant RTSceneArgs& scene, thread const RTHit& hit,
                            thread const HitFootprint& fp, uint slot, float2 uv, float4 r0, float4 r1, float per_metre)
{
    float4 c;
    if (footprintSample(scene, slot, uv, r0, r1, fp, k.anisotropy, c))
    {
        return c;
    }
    return sampleTexture(scene, slot, uv, terrainLevel(k, hit, scene.textures[slot].tex, per_metre));
}

/// The ground's material (terrainF.glsl): the four detail textures at the detail coordinates (RT_ROLE_BASE's
/// transform of the hit's scene x, y), mixed by the alpha ramp at the triangle's composition value, then linearised as
/// the lighting linearises the G-buffer's diffuse; the vertex normal; no specular, environment or emissive share.
inline HitMaterial terrainMaterial(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                                   const device RTFaceRecord& face, thread const RTHit& hit, thread const HitPoint& h,
                                   thread const HitFootprint& fp)
{
    HitMaterial m;
    m.alpha = 1.0;
    m.texAlpha = 1.0;
    m.emissive = float3(0.0);
    m.spec = float4(0.0);
    m.env = 0.0;
    m.emissiveMask = 0.0;
    m.rough = 1.0;
    m.metal = 0.0;
    m.ao = 1.0;
    m.discarded = false;
    m.N = h.N * h.front;
    const float2 uv = transformUV(face, RT_ROLE_BASE, h.P.xy);
    // the level: the footprint in detail texels, the transform's scale per metre
    const float per_metre = length(face.xform[RT_ROLE_BASE][0].xy);
    const uint slots[4] = { face.texBase, face.texNormal, face.texORM, face.texEmissive };
    float4 c[4];
    for (uint j = 0; j < 4; ++j)
    {
        const uint slot = textureSlot(scene, slots[j], RT_STANDIN_WHITE);
        c[j] = terrainSample(k, scene, hit, fp, slot, uv, face.xform[RT_ROLE_BASE][0], face.xform[RT_ROLE_BASE][1],
                             per_metre);
        // mixed as the raster mixes them: in the values the G-buffer holds
        if ((scene.textureInfo[slot] & RT_TEX_SRGB_FORMAT) != 0)
        {
            c[j].rgb = linearToSrgb(c[j].rgb);
        }
    }
    const uint ramp_slot = textureSlot(scene, face.texExtra, RT_STANDIN_WHITE);
    const texture2d<float> ramp = scene.textures[ramp_slot].tex;
    const float2 t = hit.uv;
    const float a1 = ramp.sample(kRampSampler, t, level(0.0)).a;
    const float a2 = ramp.sample(kRampSampler, t - float2(2.0, 0.0), level(0.0)).a;
    const float af = ramp.sample(kRampSampler, t - float2(1.0, 0.0), level(0.0)).a;
    const float4 mixed = mix(mix(c[3], c[2], a2), mix(c[1], c[0], a1), af);
    m.base = srgbToLinear(mixed.rgb);
    return m;
}

/// The ground drawn with terrain materials (pbrterrainF.glsl and pbrterrainUtilF.glsl with the height-and-noise mix
/// and TERRAIN_PLANAR_TEXTURE_SAMPLE_COUNT 1). Face 0 is the ground's record (the alpha ramp in texExtra; legacy.z 1
/// where the drawn detail reads normal maps, legacy.w 1 where it reads occlusion); faces 1-4 are the materials. The
/// ramp's three taps at the triangle's composition value give the four weights (get_terrain_mix_weights); each
/// material in use is sampled once at its transform of the hit's scene x, y, where the raster may blend three planar
/// samples; times its factors; its normal map in the tangent frame its transform turns (terrain_tangent_space_transform,
/// then mikktspace). The weighted sums are what the G-buffer holds for the PBR lighting. Below the materials' mixed
/// minimum alpha the raster discards the fragment: the material says so.
inline HitMaterial pbrTerrainMaterial(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                                      const device RTInstanceRecord& inst, const device RTFaceRecord& face,
                                      thread const RTHit& hit, thread const HitPoint& h, thread const HitFootprint& fp)
{
    HitMaterial m;
    m.alpha = 1.0;
    m.texAlpha = 1.0;
    m.spec = float4(0.0);
    m.env = 0.0;
    m.emissiveMask = 0.0;
    m.discarded = false;

    const uint ramp_slot = textureSlot(scene, face.texExtra, RT_STANDIN_WHITE);
    const texture2d<float> ramp = scene.textures[ramp_slot].tex;
    const float2 t = hit.uv;
    const float a1 = ramp.sample(kRampSampler, t, level(0.0)).a;
    const float a2 = ramp.sample(kRampSampler, t - float2(2.0, 0.0), level(0.0)).a;
    const float af = ramp.sample(kRampSampler, t - float2(1.0, 0.0), level(0.0)).a;
    float4 weight = mix(mix(float4(0.0, 0.0, 0.0, 1.0), float4(0.0, 0.0, 1.0, 0.0), a2),
                        mix(float4(0.0, 1.0, 0.0, 0.0), float4(1.0, 0.0, 0.0, 0.0), a1), af);
    weight -= 0.1; // TERRAIN_RAMP_MIX_THRESHOLD
    const float4 usage = max(float4(0.0), ceil(weight));
    weight *= usage;
    weight /= weight.x + weight.y + weight.z + weight.w;

    // the terrain's vertex tangent (gen_terrain_tangents: u = x over the region's width): the direction of x across
    // the hit triangle's plane, made orthogonal to the vertex normal; its sign 1
    const float3 vn = h.N;
    const float3 along_x = float3(1.0, 0.0, abs(h.Ng.z) > 1e-6 ? -h.Ng.x / h.Ng.z : 0.0);
    float3 tangent = along_x - vn * dot(vn, along_x);
    tangent = dot(tangent, tangent) > 0.0 ? normalize(tangent) : float3(1.0, 0.0, 0.0);
    const float3 bitangent = cross(vn, tangent);
    const bool normals = face.legacy.z > 0.5;
    const bool occlusion = face.legacy.w > 0.5;

    float4 colour = float4(0.0);
    float3 orm = float3(0.0);
    float3 vnt = float3(0.0);
    float3 emissive = float3(0.0);
    float minimum = 0.0;
    for (uint i = 0; i < 4u; ++i)
    {
        const device RTFaceRecord& mat = faceOf(scene, inst, 1u + i);
        minimum += mat.alphaCutoff * weight[i];
        if (!(usage[i] > 0.0))
        {
            continue;
        }
        const float4 r0 = mat.xform[RT_ROLE_BASE][0];
        const float4 r1 = mat.xform[RT_ROLE_BASE][1];
        const float2 uv = transformUV(mat, RT_ROLE_BASE, h.P.xy);
        const float per_metre = max(length(r0.xy), length(r1.xy));

        const uint base_slot = textureSlot(scene, mat.texBase, RT_STANDIN_WHITE);
        float4 c = terrainSample(k, scene, hit, fp, base_slot, uv, r0, r1, per_metre);
        c.rgb = decodedColour(scene, base_slot, c.rgb);
        colour += c * mat.baseColor * weight[i];

        const uint orm_slot = textureSlot(scene, mat.texORM, RT_STANDIN_WHITE);
        float3 o = terrainSample(k, scene, hit, fp, orm_slot, uv, r0, r1, per_metre).xyz;
        o.x = occlusion ? o.x : 1.0;
        orm += o * float3(1.0, mat.roughness, mat.metallic) * weight[i];

        if (normals)
        {
            const uint normal_slot = textureSlot(scene, mat.texNormal, RT_STANDIN_FLAT_NORMAL);
            float3 nt = terrainSample(k, scene, hit, fp, normal_slot, uv, r0, r1, per_metre).xyz * 2.0 - 1.0;
            if ((scene.textureInfo[normal_slot] & RT_TEX_BC5) != 0)
            {
                nt.z = sqrt(max(0.0, 1.0 - dot(nt.xy, nt.xy)));
            }
            // the tangent turned by the transform's rotation and its scales' signs: (cos r sx, -sin r sy) are the
            // first row of the transform over its columns' lengths; the sign flipped where the transform mirrors
            const float cx = length(float2(r0.x, r1.x));
            const float cy = length(float2(r0.y, r1.y));
            const float2 w = cx > 0.0 && cy > 0.0 ? float2(r0.x / cx, r0.y / cy) : float2(1.0, 0.0);
            const float3 ti = normalize(w.x * tangent + w.y * bitangent);
            const float si = sign(r0.x * r1.y - r0.y * r1.x);
            const float3 bi = si * cross(vn, ti);
            const float3 n = nt.x * ti + nt.y * bi + nt.z * vn;
            vnt += (dot(n, n) > 0.0 ? normalize(n) : vn) * h.front * weight[i];
        }

        if (any(mat.emissive.rgb != 0.0))
        {
            const uint emissive_slot = textureSlot(scene, mat.texEmissive, RT_STANDIN_WHITE);
            const float3 e = terrainSample(k, scene, hit, fp, emissive_slot, uv, r0, r1, per_metre).rgb;
            emissive += decodedColour(scene, emissive_slot, e) * mat.emissive.rgb * weight[i];
        }
    }
    m.discarded = colour.a < minimum;
    m.base = max(colour.rgb, float3(0.0));
    orm = max(orm, float3(0.0));
    m.ao = orm.x;
    m.rough = orm.y;
    m.metal = orm.z;
    m.emissive = max(emissive, float3(0.0));
    m.N = (normals && dot(vnt, vnt) > 0.0 ? normalize(vnt) : vn) * h.front;
    return m;
}

/// The material at the hit (pbropaqueF.glsl 72-108; materialF.glsl 224-279 and 416-435 with softenLightF.glsl's
/// linearising; bumpF.glsl for a bump without a material; terrainF.glsl for the ground). Masked faces are decided by
/// the intersection functions already. Faces drawn with their vertex colours take them into the base colour and alpha.
inline HitMaterial hitMaterial(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                               const device RTInstanceRecord& inst, const device RTFaceRecord& face,
                               thread const RTHit& hit, thread const HitPoint& h)
{
    const HitFootprint fp = hitFootprint(k, scene, inst, face, hit);
    if ((face.flags & RT_FACE_TERRAIN_PBR) != 0)
    {
        return pbrTerrainMaterial(k, scene, inst, face, hit, h, fp);
    }
    if ((face.flags & RT_FACE_TERRAIN) != 0)
    {
        return terrainMaterial(k, scene, face, hit, h, fp);
    }
    HitMaterial m;
    const uint base_slot = textureSlot(scene, face.texBase, RT_STANDIN_WHITE);
    const float4 tex = hitSample(k, scene, inst, face, RT_ROLE_BASE, base_slot, hit, fp);
    const bool decoded = (scene.textureInfo[base_slot] & RT_TEX_SRGB_FORMAT) != 0;
    const bool pbr = (face.flags & RT_FACE_PBR) != 0;
    const float4 colour = (face.flags & RT_FACE_VERTEX_COLOUR) != 0 ? face.baseColor * h.colour : face.baseColor;
    m.alpha = tex.a * colour.a;
    m.texAlpha = tex.a;
    m.emissive = float3(0.0);
    m.spec = float4(0.0);
    m.env = 0.0;
    m.emissiveMask = 0.0;
    m.rough = 1.0;
    m.metal = 0.0;
    m.ao = 1.0;
    m.discarded = false;

    const uint normal_slot = textureSlot(scene, face.texNormal, RT_STANDIN_FLAT_NORMAL);
    const float4 nt = hitSample(k, scene, inst, face, RT_ROLE_NORMAL, normal_slot, hit, fp);
    const uint orm_slot = textureSlot(scene, face.texORM, RT_STANDIN_WHITE);
    const float4 orm = hitSample(k, scene, inst, face, RT_ROLE_ORM, orm_slot, hit, fp);
    if (pbr)
    {
        m.base = (decoded ? tex.rgb : srgbToLinear(tex.rgb)) * colour.rgb;
        float3 n = nt.xyz * 2.0 - 1.0;
        if ((scene.textureInfo[normal_slot] & RT_TEX_BC5) != 0)
        {
            n.z = sqrt(max(0.0, 1.0 - dot(n.xy, n.xy)));
        }
        m.N = tangentNormal(normalMapFrame(h, face), n) * h.front;
        m.ao = orm.r;
        m.rough = orm.g * face.roughness;
        m.metal = orm.b * face.metallic;
        const uint emissive_slot = textureSlot(scene, face.texEmissive, RT_STANDIN_WHITE);
        const float3 e = hitSample(k, scene, inst, face, RT_ROLE_EMISSIVE, emissive_slot, hit, fp).rgb;
        m.emissive = face.emissive.rgb * decodedColour(scene, emissive_slot, e);
    }
    else
    {
        // the G-buffer holds sRGB diffuse and specular; the lighting linearises both
        m.base = decoded ? tex.rgb * srgbToLinear(colour.rgb) : srgbToLinear(tex.rgb * colour.rgb);
        // a bump without a material (bumpF.glsl) writes the vertex alpha as its gloss; the bump image's alpha is not it
        const float gloss = (face.flags & RT_FACE_LEGACY_BUMP) != 0 ? face.specular.a : face.specular.a * nt.a;
        m.N = tangentNormal(h, nt.xyz * 2.0 - 1.0) * h.front;
        // the specular map times the specular colour, linearised as the diffuse is
        const bool spec_decoded = (scene.textureInfo[orm_slot] & RT_TEX_SRGB_FORMAT) != 0;
        const float3 spec_rgb = spec_decoded ? orm.rgb * srgbToLinear(face.specular.rgb)
                                             : srgbToLinear(orm.rgb * face.specular.rgb);
        m.spec = float4(spec_rgb, gloss);
        m.env = face.envIntensity * orm.a;
        // materialF.glsl's getEmissive: the diffuse texture's alpha alone
        m.emissiveMask = (face.flags & RT_FACE_EMISSIVE_MASK) != 0 ? max(tex.a, face.legacy.x) : face.legacy.x;
    }
    return m;
}

// ---- the sky's light (atmosphericsFuncs.glsl 137-165) ----

inline float ambientLighting(float3 norm, float3 light_dir)
{
    float ambient = min(abs(dot(norm, light_dir)), 1.0);
    ambient *= 0.5;
    ambient *= ambient;
    return 1.0 - ambient;
}

/// calcAtmosphericVarsLinear from the frame's sunlit and amblit, then softenLightF.glsl's classic boost.
inline void hitSkyLight(constant RTFrameConstants& k, float3 norm, float3 light_dir, thread float3& sunlit,
                        thread float3& amblit)
{
    sunlit = k.sunlit.rgb;
    amblit = k.amblit.rgb * ambientLighting(norm, light_dir);
    if (k.classicMode < 1u)
    {
        amblit = srgbToLinear(amblit);
        amblit = float3(dot(amblit, float3(0.2126, 0.7152, 0.0722)));
        sunlit = srgbToLinear(sunlit);
    }
    sunlit *= k.sunlit.w;
    amblit *= k.amblit.w;
    if (k.classicMode > 0u)
    {
        sunlit *= 1.35;
    }
}

// ---- PBR (deferredUtil.glsl 370-628) ----

inline void calcDiffuseSpecular(float3 base, float metallic, thread float3& diffuse_colour, thread float3& specular_colour)
{
    const float3 f0 = float3(0.04);
    diffuse_colour = base * (float3(1.0) - f0) * (1.0 - metallic);
    specular_colour = mix(f0, base, metallic);
}

inline void pbrPunctual(float3 diffuse_colour, float3 specular_colour, float perceptual_roughness, float3 n, float3 v,
                        float3 l, thread float& nl, thread float3& diff, thread float3& spec)
{
    perceptual_roughness = max(perceptual_roughness, 8.0 / 255.0);
    const float alpha = perceptual_roughness * perceptual_roughness;
    const float reflectance = max(max(specular_colour.r, specular_colour.g), specular_colour.b);
    const float3 r90 = float3(clamp(reflectance * 25.0, 0.0, 1.0));
    const float3 h = normalize(l + v);
    const float NdotL = clamp(dot(n, l), 0.001, 1.0);
    const float NdotV = clamp(abs(dot(n, v)), 0.001, 1.0);
    const float NdotH = clamp(dot(n, h), 0.0, 1.0);
    const float VdotH = clamp(dot(v, h), 0.0, 1.0);
    const float3 F = specular_colour + (r90 - specular_colour) * pow(clamp(1.0 - VdotH, 0.0, 1.0), 5.0);
    const float r2 = alpha * alpha;
    const float gl = 2.0 * NdotL / (NdotL + sqrt(r2 + (1.0 - r2) * (NdotL * NdotL)));
    const float gv = 2.0 * NdotV / (NdotV + sqrt(r2 + (1.0 - r2) * (NdotV * NdotV)));
    const float f = (NdotH * r2 - NdotH) * NdotH + 1.0;
    const float D = r2 / (kPi * f * f);
    nl = NdotL;
    diff = (1.0 - F) * (diffuse_colour / kPi);
    spec = F * gl * gv * D / (4.0 * NdotL * NdotV);
}

/// pbrIbl's split-sum weight of the radiance: (F0 x A + B) x ao, and the irradiance's diffuse.
inline float3 pbrIblWeight(thread const HitTextures& t, float3 specular_colour, float nv, float perceptual_rough, float ao)
{
    const float2 brdf = t.brdf.sample(kLookupSampler, float2(clamp(nv, 0.0, 1.0), 1.0 - perceptual_rough), level(0.0)).rg;
    return (specular_colour * brdf.x + brdf.y) * ao;
}

/// pbrBaseLight without its radiance term (added by the caller with pbrIblWeight): ambient diffuse, sun, emissive.
inline float3 pbrBaseLightDirect(constant RTFrameConstants& k, float3 diffuse_colour, float3 specular_colour, float3 v,
                                 float3 norm, float perceptual_roughness, float3 light_dir, float3 sunlit, float scol,
                                 float3 irradiance, float3 emissive, float ao, thread float3& sun_term)
{
    float3 colour = irradiance * diffuse_colour * ao;
    float nl = 0.0;
    float3 diff = float3(0.0);
    float3 spec = float3(0.0);
    pbrPunctual(diffuse_colour, specular_colour, perceptual_roughness, norm, v, normalize(light_dir), nl, diff, spec);
    if (k.classicMode > 0u)
    {
        const float3 irr = srgbToLinear(irradiance * 0.9);
        const float da = pow(nl, 1.2);
        float3 sun_contrib = float3(min(da, scol));
        sun_contrib = srgbToLinear(linearToSrgb(sun_contrib) * sunlit * 0.7) * kPi;
        const float3 final_ambient = irr * diffuse_colour;
        const float3 final_sun = clamp(sun_contrib * ((diff + spec) * scol), float3(0.0), float3(10.0));
        colour = srgbToLinear(linearToSrgb(final_ambient) + linearToSrgb(final_sun) * 1.1);
        sun_term = final_sun;
    }
    else
    {
        sun_term = clamp(nl * (diff + spec), float3(0.0), float3(10.0)) * sunlit * 3.0;
        colour += sun_term * scol;
    }
    return colour + emissive;
}

// ---- reflection probes (reflectionProbeF.glsl 99-262, 302-317, 389-415, 486-703, 854-936) ----

struct ProbeSet
{
    int index[kRefSampleCount];
    int count;
    bool automatic; ///< sample_automatic
};

inline bool shouldSampleProbe(device const RTProbeData& pd, int i, float3 pos, thread bool& automatic)
{
    i = clamp(i, 0, 255);
    if (pd.refIndex[i][3] < 0)
    {
        const float4 v = pd.refBox[i] * float4(pos, 1.0);
        if (abs(v.x) > 1.0 || abs(v.y) > 1.0 || abs(v.z) > 1.0)
        {
            return false;
        }
        automatic = false;
    }
    else
    {
        if (pd.refIndex[i][3] == 0 && !automatic)
        {
            return false;
        }
        const float3 delta = pos - pd.refSphere[i].xyz;
        const float r2 = pd.refSphere[i].w * pd.refSphere[i].w;
        if (dot(delta, delta) > r2)
        {
            return false;
        }
    }
    return true;
}

/// The view-depth bucket's first probe: the raster's start, for points on screen.
inline int bucketStart(device const RTProbeData& pd, float3 pos)
{
    const int idx = clamp(int(floor(-pos.z)), 0, 255);
    return clamp(pd.refBucket[idx][0], 1, pd.refmapCount + 1);
}

/// preProbeSample from `start` (1 for hits: no view-depth bucket, so points behind the camera find their probes).
inline ProbeSet preProbeSample(constant RTFrameConstants& k, device const RTProbeData& pd, float3 pos, int start)
{
    ProbeSet s;
    s.count = 0;
    s.automatic = true;
    if (k.probeLevel > 0u)
    {
        const int count = min(pd.refmapCount, 256);
        for (int i = start; i < count && s.count < kRefSampleCount; ++i)
        {
            if (!shouldSampleProbe(pd, i, pos, s.automatic))
            {
                continue;
            }
            s.index[s.count++] = i;
            const int neighbour = pd.refIndex[i][1];
            if (neighbour != -1)
            {
                const int n = pd.refIndex[i][2];
                for (int c = 0; c < n && s.count < kRefSampleCount; ++c)
                {
                    const int idx = pd.refNeighbor[clamp(neighbour * 4 + c, 0, 4095)];
                    if (shouldSampleProbe(pd, idx, pos, s.automatic))
                    {
                        s.index[s.count++] = clamp(idx, 0, 255);
                    }
                }
                break;
            }
        }
        if (s.automatic && s.count < kRefSampleCount)
        {
            s.index[s.count++] = 0; // the probe that smooths the automatic ones
        }
    }
    else
    {
        s.index[s.count++] = 0;
    }
    return s;
}

inline float3 sphereIntersect(float3 origin, float3 dir, float3 centre, float radius2)
{
    const float3 L = centre - origin;
    const float tca = dot(L, dir);
    const float d2 = dot(L, L) - tca * tca;
    const float thc = sqrt(radius2 - d2);
    return origin + dir * (tca + thc);
}

inline float3 boxIntersect(float3 origin, float3 dir, float4x4 m, thread float& d, float scale)
{
    const float3 ray_ls = float3x3(m[0].xyz, m[1].xyz, m[2].xyz) * dir;
    const float3 pos_ls = (m * float4(origin, 1.0)).xyz;
    d = 1.0 - max(max(abs(pos_ls.x), abs(pos_ls.y)), abs(pos_ls.z));
    const float3 first = (float3(scale) - pos_ls) / ray_ls;
    const float3 second = (float3(-scale) - pos_ls) / ray_ls;
    const float3 furthest = max(first, second);
    const float distance = min(furthest.x, min(furthest.y, furthest.z));
    return origin + dir * distance;
}

inline float sphereWeight(float3 pos, float3 origin, float r, float4 params, thread float& dw)
{
    const float r1 = r * 0.5;
    const float d2 = max(length(pos - origin), 0.001);
    const float atten = 1.0 - max(d2 - r1, 0.0) / max(r - r1, 0.001);
    float w = 1.0 / d2;
    w *= params.z;
    dw = w * atten * max(r, 1.0) * 4.0;
    return w * atten;
}

inline float3 envDirection(constant RTFrameConstants& k, float3 v)
{
    return float3(dot(k.envMat[0].xyz, v), dot(k.envMat[1].xyz, v), dot(k.envMat[2].xyz, v));
}

/// tapRefMap (irradiance false) and tapIrradianceMap (irradiance true).
inline float3 tapProbe(constant RTFrameConstants& k, device const RTProbeData& pd, thread const HitTextures& t, float3 pos,
                       float3 dir, thread float& w, thread float& dw, float lod, int i, bool irradiance, float3 amblit)
{
    const float3 c = pd.refSphere[i].xyz;
    float3 v;
    dw = 0.0;
    if (pd.refIndex[i][3] < 0)
    {
        float d = 0.0;
        v = boxIntersect(pos, dir, pd.refBox[i], d, irradiance ? 3.0 : 1.0);
        w = max(d, 0.001);
    }
    else
    {
        const float r = pd.refSphere[i].w;
        v = sphereIntersect(pos, dir, c, pd.refIndex[i][3] < 1 ? 4096.0 * 4096.0 : r * r);
        w = sphereWeight(pos, c, r, pd.refParams[i], dw);
    }
    v = envDirection(k, v - c);
    const uint layer = uint(max(pd.refIndex[i][0], 0));
    if (irradiance)
    {
        const float3 col = t.irradiance.sample(kProbeSampler, v, layer, level(0.0)).rgb * pd.refParams[i].x;
        return mix(amblit, col, min(pd.refParams[i].x, 1.0));
    }
    return t.probes.sample(kProbeSampler, v, layer, level(lod)).rgb * pd.refParams[i].y;
}

/// sampleProbes (irradiance false) and sampleProbeAmbient (irradiance true) over a probe set.
inline float3 sampleProbeSet(constant RTFrameConstants& k, device const RTProbeData& pd, thread const HitTextures& t,
                             thread const ProbeSet& s, float3 pos, float3 dir, float lod, bool irradiance, float3 amblit)
{
    float wsum[2] = { 0.0, 0.0 };
    float dwsum[2] = { 0.0, 0.0 };
    float3 col[2] = { float3(0.0), float3(0.0) };
    for (int idx = 0; idx < s.count; ++idx)
    {
        const int i = s.index[idx];
        const int p = clamp(abs(pd.refIndex[i][3]), 0, 1);
        if (p == 0 && !s.automatic)
        {
            continue;
        }
        float w = 0.0;
        float dw = 0.0;
        const float3 c = tapProbe(k, pd, t, pos, dir, w, dw, lod, i, irradiance, amblit);
        col[p] += c * w;
        wsum[p] += w;
        dwsum[p] += dw;
    }
    if (s.automatic && wsum[0] > 0.0)
    {
        col[0] *= 1.0 / wsum[0];
        if (wsum[1] > 0.0)
        {
            col[1] *= 1.0 / wsum[1];
            col[1] = mix(col[0], col[1], min(dwsum[1], 1.0));
            col[0] = float3(0.0);
        }
    }
    else if (wsum[1] > 0.0)
    {
        col[1] *= 1.0 / wsum[1];
        col[0] = float3(0.0);
    }
    return col[1] + col[0];
}

/// softenLightF.glsl 270-290: the legacy Blinn-Phong highlight of the sun, with the light function's lookup.
inline float3 legacyHighlight(thread const HitTextures& t, float3 light_dir, float3 n, float3 v, float4 spec, float scol,
                              float3 sunlit)
{
    const float3 l = normalize(light_dir);
    const float3 h = normalize(l + v);
    const float eps = 0.000001;
    const float nh = clamp(dot(n, h), eps, 1.0);
    const float nl = clamp(dot(n, l), eps, 1.0);
    const float nv = clamp(dot(n, v), eps, 1.0);
    const float vh = clamp(dot(v, h), eps, 1.0);
    if (!(nl > 0.0 && nh > 0.0))
    {
        return float3(0.0);
    }
    const float lit = min(nl * 6.0, 1.0);
    const float fres = pow(1.0 - vh, 5.0) * 0.4 + 0.5;
    const float gtdenom = 2.0 * nh;
    const float gt = max(0.0, min(gtdenom * nv / vh, gtdenom * nl / vh));
    const float s = scol * fres * t.lightFunc.sample(kLookupSampler, float2(nh, spec.a), level(0.0)).r * gt / (nh * nl);
    return lit * s * sunlit * spec.rgb;
}

inline void applyGlossEnv(thread float3& colour, float3 glossenv, float4 spec, float3 pos, float3 norm)
{
    glossenv *= 0.5;
    float fresnel = clamp(1.0 + dot(normalize(pos), norm), 0.3, 1.0);
    fresnel *= fresnel;
    fresnel *= spec.a;
    glossenv *= spec.rgb * fresnel;
    glossenv *= float3(1.0) - colour;
    colour += glossenv * 0.5;
}

inline void applyLegacyEnv(thread float3& colour, float3 legacyenv, float3 pos, float3 norm, float env)
{
    float fresnel = 1.0 + dot(normalize(pos), norm);
    fresnel *= fresnel;
    fresnel = min(fresnel + env, 1.0);
    colour = mix(colour, legacyenv * (env * fresnel) * 0.5, env);
}

// ---- the shadow ray (the shadow pass's alpha rule is the intersection functions') ----

/// `toward` turned to a point of the disc each frame's soft shadow filter spreads round it (k.shadowDirection.w - 1,
/// a tangent radius), hashed from the pixel, the ray, the frame and `salt`; as it is without a spread.
inline float3 fillDirection(constant RTFrameConstants& k, float3 toward, uint pixel, uint ray_index, uint salt)
{
    const float fill = k.shadowDirection.w - 1.0;
    if (!(fill > 0.0))
    {
        return toward;
    }
    const uint h0 = hash32(pixel ^ hash32((ray_index * 0x85ebca6bu) ^ (k.frameIndex * 0x9e3779b9u) ^ salt));
    const uint h1 = hash32(h0 ^ 0x68e31da4u);
    const float radius = fill * sqrt(float(h0 >> 8) * (1.0 / 16777216.0));
    const float angle = 6.28318531 * float(h1 >> 8) * (1.0 / 16777216.0);
    const float3 side = normalize(abs(toward.z) < 0.9 ? cross(float3(0.0, 0.0, 1.0), toward)
                                                      : cross(float3(1.0, 0.0, 0.0), toward));
    const float3 up = cross(toward, side);
    return normalize(toward + (side * cos(angle) + up * sin(angle)) * radius);
}

/// One ray toward this frame's point on the sun's disc: 1 lit, 0 behind a solid caster, the payload's transmission
/// behind half-shadowing layers. 1 past the drawn shadows' distance, when sun shadows are off, or at the cap.
/// Casters nearer along the light than the drawn lookup's depth bias and shadow offset reach cast nothing, as there.
/// `unfolded` is the eye-space point the camera sees the hit at through the reflections (see shadeHit): the drawn
/// view of a reflection lights the hit from the cascades of a camera that sees it there, so the far distance, the
/// fade, the cascade and its depth per metre are taken at that point; the ray itself starts at the hit.
inline float hitShadow(constant RTFrameConstants& k, constant RTSceneArgs& scene, instance_acceleration_structure accel,
                       FunctionTable functions, device atomic_uint* counters, float3 P, float3 Ng, float eye_distance,
                       float3 unfolded, float n_dot_l, bool rigged, uint pixel, uint ray_index)
{
    // shadowUtil.glsl: lit beyond the far distance; in the last cascade the shadow is lifted linearly from halfway
    // between its split and the far distance to none at the far distance, both by the eye depth
    const float eye_depth = -unfolded.z;
    if (k.shadowDirection.w < 0.5 || eye_depth > k.shadowDistance)
    {
        return 1.0;
    }
    const float fade_span = k.shadowDistance - k.shadowSplit;
    const float fade = fade_span > 0.0 ? max((eye_depth - k.shadowSplit) / fade_span * 2.0 - 1.0, 0.0) : 0.0;
    float start = k.shadowStart + k.startBiasPerMetre * eye_distance + (rigged ? k.shadowStartRigged : 0.0);
    Payload payload = {};
    payload.pixel = pixel;
    payload.ray = ray_index;
    payload.frameKey = scene.frameKey;
    payload.kind = RT_RAY_SHADOW;
    payload.transmit = 1.0;
    payload.alphaStep = -1.0;
    payload.alphaStepBack = -1.0;
    Intersector isect;
    isect.set_triangle_front_facing_winding(winding::clockwise);
    isect.set_triangle_cull_mode(triangle_cull_mode::none);
    isect.assume_geometry_type(geometry_type::triangle);
    isect.accept_any_intersection(true);
    // Within the light each frame's soft shadow filter spreads round the frame's point on the disc (w - 1, a
    // tangent radius): a point of a disc, hashed from the pixel, the ray and the frame
    const float3 toward = fillDirection(k, normalize(k.shadowDirection.xyz), pixel, ray_index, 0x2c1b3c6du);
    // shadowUtil.glsl compares the receiver moved toward the light by 2 x shadow_bias in its cascade's depth and by
    // (1 - N.L) x 2 x shadow_offset: casters nearer than that along the light do not shadow it. The cascade is the
    // one whose split the unfolded eye depth lies before (the middle of the drawn cross-fade); its depth per metre
    // toward the light is taken at the unfolded point as luminousSunShadow takes it at a receiver (a warped
    // cascade's varies across it), and the skip is at most 2 m. The start off the surface already covers its own
    // share along the light, so the ray passes over only what the skip adds beyond it.
    const uint cascade = eye_depth < k.shadowClip.x ? 0u : eye_depth < k.shadowClip.y ? 1u
                       : eye_depth < k.shadowSplit ? 2u : 3u;
    const float4 row_z = k.shadowRows[cascade * 2u];
    const float4 row_w = k.shadowRows[cascade * 2u + 1u];
    const float4 pe = float4(unfolded, 1.0);
    const float4 pl = pe + float4(normalize(eyeVector(k, k.sunDirection.xyz)), 0.0);
    const float depth_per_m = dot(row_z, pe) / dot(row_w, pe) - dot(row_z, pl) / dot(row_w, pl);
    const float bias_skip = depth_per_m > 0.0 ? min(k.shadowClip.w / depth_per_m, 2.0) : 0.0;
    const float skip = bias_skip + (1.0 - saturate(n_dot_l)) * k.shadowClip.z;
    const float t_min = max(skip - start * max(dot(Ng, toward), 0.0), 0.0);
    const ray r(P + Ng * start, toward, t_min, max(k.shadowDistance, t_min));
    const Result res = isect.intersect(r, accel, k.rayMaskReflection & RT_RAY_MASK_SHADOW, functions, payload);
    atomic_fetch_add_explicit(&counters[RT_COUNTER_SHADOW_RAYS], 1u, memory_order_relaxed);
    if (payload.capped != 0)
    {
        return 1.0;
    }
    const float shadow = res.type == intersection_type::triangle ? 0.0 : saturate(payload.transmit);
    return min(shadow + fade, 1.0);
}

/// One of the two projectors the raster draws shadows for (RTLight::shadowSlot 0 or 1): spotLightF.glsl's shadow, the
/// map's value plus the fade (1 - the light's fade in), clamped. The map's value is one shadow ray toward the
/// projector's origin, spread as the sun's: 1 lit, 0 behind a solid caster, the payload's transmission behind
/// half-shadowing layers. The drawn map begins at the projector's near plane, so what lies between it and the origin
/// (the light's own prim) casts nothing. 1 for every other light, where its shadow has faded out, outside the light's
/// reach or projection (where it lights nothing), and with the projector shadows left out.
inline float projectorShadow(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                             instance_acceleration_structure accel, FunctionTable functions,
                             device atomic_uint* counters, device const RTLight& L, device const RTProjector& pj,
                             float3 P, float3 Ng, float eye_distance, bool rigged, uint pixel, uint ray_index)
{
    if (L.shadowSlot > 1u || !(L.shadowFade > 0.0) || (k.leaveOut & RT_LEAVE_PROJECTOR_SHADOWS) != 0u ||
        !(length(L.centreSize.xyz - P) < L.centreSize.w))
    {
        return 1.0;
    }
    const float4 tc = pj.sceneToProjector * float4(P, 1.0);
    if (!(tc.z > 0.0) || !(tc.w > 0.0) || any(tc.xy <= 0.0) || any(tc.xy >= tc.w))
    {
        return 1.0;
    }
    const float start = k.shadowStart + k.startBiasPerMetre * eye_distance + (rigged ? k.shadowStartRigged : 0.0);
    const float3 from = P + Ng * start;
    const float3 to_light = pj.originFocus.xyz - from;
    const float dist = length(to_light);
    if (!(dist > 0.0))
    {
        return 1.0;
    }
    const float3 toward = fillDirection(k, to_light / dist, pixel, ray_index, 0x3c6ef372u + L.shadowSlot);
    float t_max = dist;
    const float along = dot(toward, pj.normalRange.xyz);
    if (along < -1e-4)
    {
        // the near plane, 1 cm in as the shadow camera's near clip
        t_max = min(t_max, dot(pj.nearP.xyz - from, pj.normalRange.xyz) / along - 0.01);
    }
    if (!(t_max > 0.0))
    {
        return 1.0;
    }
    Payload payload = {};
    payload.pixel = pixel;
    payload.ray = ray_index;
    payload.frameKey = scene.frameKey;
    payload.kind = RT_RAY_SHADOW;
    payload.transmit = 1.0;
    payload.alphaStep = -1.0;
    payload.alphaStepBack = -1.0;
    Intersector isect;
    isect.set_triangle_front_facing_winding(winding::clockwise);
    isect.set_triangle_cull_mode(triangle_cull_mode::none);
    isect.assume_geometry_type(geometry_type::triangle);
    isect.accept_any_intersection(true);
    const ray r(from, toward, 0.0, t_max);
    const Result res = isect.intersect(r, accel, k.rayMaskReflection & RT_RAY_MASK_SHADOW, functions, payload);
    atomic_fetch_add_explicit(&counters[RT_COUNTER_SHADOW_RAYS], 1u, memory_order_relaxed);
    if (payload.capped != 0)
    {
        return 1.0;
    }
    const float s = res.type == intersection_type::triangle ? 0.0 : saturate(payload.transmit);
    return saturate(s + 1.0 - saturate(L.shadowFade));
}

// ---- lamps (multiPointLightF.glsl, pointLightF.glsl and spotLightF.glsl for deferred hits; deferredUtil.glsl's
// pbrCalcPointLightOrSpotLight, alphaF.glsl's and materialF.glsl's calcPointLightOrSpotLight for forward hits).
// Lights and points are in scene space: the raster's eye space differs from it by a rigid motion only. ----

/// The lights' table at the shade stage (scene buffers RT_SLOT_LIGHTS, RT_SLOT_LIGHT_GRID, RT_SLOT_PROJECTORS).
struct HitLightTable
{
    device const RTLight* lights;
    device const uint* grid;              ///< RTLightGrid, then (first, count) per cell, then the cells' light indices
    device const RTProjector* projectors;
};

inline HitLightTable hitLightTable(device const uint* grid, device const RTLight* lights,
                                   device const RTProjector* projectors)
{
    HitLightTable lt;
    lt.lights = lights;
    lt.grid = grid;
    lt.projectors = projectors;
    return lt;
}

/// The table's entries: 0 without a table.
inline uint lightTableCount(thread const HitLightTable& lt)
{
    if (lt.grid == nullptr || lt.lights == nullptr)
    {
        return 0u;
    }
    return ((const device RTLightGrid*)lt.grid)->lightCount;
}

/// The grid cell that holds P: `first` the word of its first light index in the grid buffer, `count` its lights.
/// False outside the grid or for an empty cell.
inline bool lightCell(device const uint* grid_words, float3 P, thread uint& first, thread uint& count)
{
    first = 0u;
    count = 0u;
    if (grid_words == nullptr)
    {
        return false;
    }
    const device RTLightGrid& grid = *(const device RTLightGrid*)grid_words;
    if (grid.lightCount == 0u || !(grid.origin.w > 0.0))
    {
        return false;
    }
    const float3 dims = float3(float(grid.dims[0]), float(grid.dims[1]), float(grid.dims[2]));
    const float3 c = floor((P - grid.origin.xyz) / grid.origin.w);
    if (any(isnan(c)) || any(c < float3(0.0)) || any(c >= dims))
    {
        return false;
    }
    const uint3 cell = uint3(c);
    const uint head = uint(sizeof(RTLightGrid) / sizeof(uint));
    const uint cells = grid.dims[0] * grid.dims[1] * grid.dims[2];
    const uint at = cell.x + grid.dims[0] * (cell.y + grid.dims[1] * cell.z);
    const uint2 entry = ((const device uint2*)(grid_words + head))[at];
    first = head + 2u * cells + entry.x;
    count = entry.y;
    return count > 0u;
}

inline float3 finiteOrZero(float3 c)
{
    return select(c, float3(0.0), isnan(c) || isinf(c));
}

/// deferredUtil.glsl's calcLegacyDistanceAttenuation.
inline float calcLegacyDistanceAttenuation(float distance, float falloff)
{
    float dist_atten = 1.0 - clamp((distance + falloff) / (1.0 + falloff), 0.0, 1.0);
    dist_atten *= dist_atten;
    dist_atten *= 2.0; // the pre-environment attenuation's match
    return dist_atten;
}

/// deferredUtil.glsl's calcHalfVectors: lv unnormalised toward the light, v toward the viewer.
struct HalfVectors
{
    float3 h;
    float3 l;
    float nh;
    float nl;
    float nv;
    float vh;
    float lightDist;
};

inline HalfVectors calcHalfVectors(float3 lv, float3 n, float3 v)
{
    HalfVectors r;
    r.l = normalize(lv);
    r.h = normalize(r.l + v);
    const float eps = 0.000001;
    r.nh = clamp(dot(n, r.h), eps, 1.0);
    r.nl = clamp(dot(n, r.l), eps, 1.0);
    r.nv = clamp(dot(n, v), eps, 1.0);
    r.vh = clamp(dot(v, r.h), eps, 1.0);
    r.lightDist = length(lv);
    return r;
}

/// The lamp passes' legacy highlight factor: fres x the light function x gt / (nh x nl).
inline float legacyLampSpec(thread const HitTextures& t, float nh, float nl, float nv, float vh, float gloss)
{
    const float fres = pow(1.0 - vh, 5.0) * 0.4 + 0.5;
    const float gtdenom = 2.0 * nh;
    const float gt = max(0.0, min(gtdenom * nv / vh, gtdenom * nl / vh));
    return fres * t.lightFunc.sample(kLookupSampler, float2(nh, gloss), level(0.0)).r * gt / (nh * nl);
}

/// What the lamp programs read of the surface, as their G-buffer or forward inputs hold it.
struct LampSurface
{
    float3 P;              ///< scene space
    float3 n;              ///< the normal the program lights with
    float3 v;              ///< toward the ray's origin: the raster's -normalize(pos)
    float3 dir;            ///< the ray's direction: the raster's normalize(pos)
    bool pbr;
    float3 diffuseColour;  ///< PBR: calcDiffuseSpecular's
    float3 specularColour;
    float rough;
    float metal;
    float3 diffuse;        ///< legacy: linear diffuse
    float4 spec;           ///< legacy: linear specular, a glossiness
    float env;             ///< legacy: environment intensity
};

inline LampSurface lampSurface(float3 P, float3 n, float3 dir)
{
    LampSurface s;
    s.P = P;
    s.n = n;
    s.v = -dir;
    s.dir = dir;
    s.pbr = false;
    s.diffuseColour = float3(0.0);
    s.specularColour = float3(0.0);
    s.rough = 1.0;
    s.metal = 0.0;
    s.diffuse = float3(0.0);
    s.spec = float4(0.0);
    s.env = 0.0;
    return s;
}

/// One tap of a projector's texture, linear (getTexture2DLod*'s srgb_to_linear unless the format decodes it).
inline float4 projectorTap(constant RTSceneArgs& scene, uint slot, float2 tc, float lod)
{
    float4 c = scene.textures[slot].tex.sample(kProjectorSampler, tc, level(max(lod, 0.0)));
    c.rgb = decodedColour(scene, slot, c.rgb);
    return c;
}

/// getTexture2DLodAmbient: faded toward a circle round the projection's centre.
inline float4 projectorAmbientTap(constant RTSceneArgs& scene, uint slot, float2 tc, float lod)
{
    float4 ret = projectorTap(scene, slot, tc, lod);
    const float2 dist = tc - float2(0.5);
    const float d = dot(dist, dist);
    ret *= min(clamp((0.25 - d) / 0.25, 0.0, 1.0), 1.0);
    return ret;
}

/// getTexture2DLodDiffuse: faded toward the frustum's edges, the more the blurrier the level.
inline float4 projectorDiffuseTap(constant RTSceneArgs& scene, uint slot, float2 tc, float lod, float proj_lod)
{
    float4 ret = projectorTap(scene, slot, tc, lod);
    const float2 dist = float2(0.5) - abs(tc - float2(0.5));
    const float det = proj_lod > 0.0 ? min(lod / (proj_lod * 0.5), 1.0) : 0.0;
    const float d = min(dist.x, dist.y);
    const float edge = 0.25 * det;
    ret *= edge > 0.0 ? clamp(d / edge, 0.0, 1.0) : (d > 0.0 ? 1.0 : 0.0);
    return ret;
}

/// texture2DLodSpecular, with its extra edge factor.
inline float4 projectorSpecularTap(constant RTSceneArgs& scene, uint slot, float2 tc, float lod, float proj_lod)
{
    float4 ret = projectorTap(scene, slot, tc, lod);
    const float2 dist = float2(0.5) - abs(tc - float2(0.5));
    const float det = proj_lod > 0.0 ? min(lod / (proj_lod * 0.5), 1.0) : 0.0;
    float d = min(dist.x, dist.y);
    d *= min(1.0, d * (proj_lod - lod));
    const float edge = 0.25 * det;
    ret *= edge > 0.0 ? clamp(d / edge, 0.0, 1.0) : (d > 0.0 ? 1.0 : 0.0);
    return ret;
}

/// getProjectedLightDiffuseColor: the light's colour through the projection, blurred beyond the focus.
inline float3 projectedDiffuse(constant RTSceneArgs& scene, uint slot, device const RTProjector& pj, float3 colour,
                               float light_distance, float2 uv)
{
    const float diff = clamp((light_distance - pj.originFocus.w) / max(pj.normalRange.w, 1e-6), 0.0, 1.0);
    const float lod = diff * pj.lod;
    const float4 plcol = projectorDiffuseTap(scene, slot, uv, lod, pj.lod);
    return colour * plcol.rgb * plcol.a;
}

/// getProjectedLightAmbiance. Its tap takes the projection's whole level range (proj_lod), as spotLightF.glsl does:
/// the separate ambient level setupSpotLight computes is not read by the program.
inline float3 projectedAmbiance(constant RTSceneArgs& scene, uint slot, device const RTProjector& pj, float3 colour,
                                float amb_da, float attenuation, float lit, float nl, float noise, float2 uv)
{
    const float4 amb_plcol = projectorAmbientTap(scene, slot, uv, pj.lod);
    const float3 amb_rgb = amb_plcol.rgb * amb_plcol.a;
    amb_da += pj.ambiance;
    amb_da += (nl * nl * 0.5 + 0.5) * pj.ambiance;
    amb_da *= attenuation * noise;
    amb_da = min(amb_da, 1.0 - lit);
    return amb_da * colour * amb_rgb;
}

/// A point light at a deferred hit: multiPointLightF.glsl's loop body (PBR and legacy branches).
inline float3 deferredPointLamp(thread const HitTextures& t, device const RTLight& L, thread const LampSurface& s)
{
    const float3 colour = L.colourFalloff.rgb;
    const float falloff = L.colourFalloff.a;
    float3 lv = L.centreSize.xyz - s.P;
    const float light_dist = length(lv);
    const float dist = light_dist / L.centreSize.w;
    if (!(dist <= 1.0))
    {
        return float3(0.0);
    }
    if (s.pbr)
    {
        lv /= max(light_dist, 1e-6);
        const float dist_atten = calcLegacyDistanceAttenuation(dist, falloff);
        const float3 intensity = dist_atten * colour * 3.25;
        float nl = 0.0;
        float3 diff = float3(0.0);
        float3 spec = float3(0.0);
        pbrPunctual(s.diffuseColour, s.specularColour, s.rough, s.n, s.v, lv, nl, diff, spec);
        return intensity * clamp(nl * (diff + spec), float3(0.0), float3(10.0));
    }
    if (!(dot(s.n, lv) > 0.0))
    {
        return float3(0.0);
    }
    const HalfVectors hv = calcHalfVectors(lv, s.n, s.v);
    const float dist_atten = calcLegacyDistanceAttenuation(dist, falloff);
    float lit = hv.nl * dist_atten;
    float3 col = colour * lit * s.diffuse;
    if (s.spec.a > 0.0)
    {
        lit = min(hv.nl * 6.0, 1.0) * dist_atten;
        if (hv.nh > 0.0)
        {
            col += lit * legacyLampSpec(t, hv.nh, hv.nl, hv.nv, hv.vh, s.spec.a) * colour * s.spec.rgb;
        }
    }
    return col;
}

/// A projector at a deferred hit: spotLightF.glsl with its shadow (projectorShadow's) and without contact shadows.
inline float3 deferredSpotLamp(constant RTSceneArgs& scene, thread const HitTextures& t, device const RTLight& L,
                               device const RTProjector& pj, thread const LampSurface& s, float shadow)
{
    const float3 colour = L.colourFalloff.rgb;
    const float size = L.centreSize.w;
    // clipProjectedLightVars
    float3 lv = L.centreSize.xyz - s.P;
    float dist = length(lv);
    if (!(dist < size))
    {
        return float3(0.0);
    }
    dist /= size;
    const float l_dist = -dot(lv, pj.normalRange.xyz);
    float4 proj_tc = pj.sceneToProjector * float4(s.P, 1.0);
    if (proj_tc.z < 0.0)
    {
        return float3(0.0);
    }
    proj_tc.xyz /= proj_tc.w;

    const float dist_atten = calcLegacyDistanceAttenuation(dist, L.colourFalloff.a);
    if (dist_atten <= 0.0)
    {
        return float3(0.0);
    }
    lv = pj.originFocus.xyz - s.P;
    const HalfVectors hv = calcHalfVectors(lv, s.n, s.v);
    float nl = hv.nl;
    const uint slot = textureSlot(scene, pj.texture, RT_STANDIN_WHITE);
    const bool inside = proj_tc.x > 0.0 && proj_tc.x < 1.0 && proj_tc.y > 0.0 && proj_tc.y < 1.0;
    float3 final_colour = float3(0.0);
    float3 dlit = float3(0.0);

    if (s.pbr)
    {
        if (inside)
        {
            const float lit = 0.0;
            float amb_da = 0.0;
            const float3 l = normalize(lv);
            float3 diff = float3(0.0);
            float3 spec = float3(0.0);
            if (nl > 0.0)
            {
                amb_da += (nl * 0.5 + 0.5) * pj.ambiance;
                dlit = projectedDiffuse(scene, slot, pj, colour, l_dist, proj_tc.xy);
                const float3 intensity = dist_atten * dlit * 3.25 * shadow;
                pbrPunctual(s.diffuseColour, s.specularColour, s.rough, s.n, s.v, l, nl, diff, spec);
                final_colour += intensity * clamp(nl * (diff + spec), float3(0.0), float3(10.0));
            }
            const float3 amb_rgb = projectedAmbiance(scene, slot, pj, colour, amb_da, dist_atten, lit, nl, 1.0,
                                                     proj_tc.xy) * 3.25;
            pbrPunctual(s.diffuseColour, s.specularColour, s.rough, s.n, s.v, l, nl, diff, spec);
            final_colour += amb_rgb * clamp(nl * (diff + spec), float3(0.0), float3(10.0));
        }
        return max(final_colour, float3(0.0));
    }

    if (proj_tc.z > 0.0 && inside)
    {
        float amb_da = 0.0;
        float lit = 0.0;
        if (nl > 0.0)
        {
            lit = nl * dist_atten;
            dlit = projectedDiffuse(scene, slot, pj, colour, l_dist, proj_tc.xy);
            final_colour = dlit * lit * s.diffuse * shadow;
            amb_da += (nl * 0.5 + 0.5) * pj.ambiance;
        }
        const float3 amb_rgb = projectedAmbiance(scene, slot, pj, colour, amb_da, dist_atten, lit, nl, 1.0, proj_tc.xy);
        final_colour += s.diffuse * amb_rgb * max(dot(-normalize(lv), s.n), 0.0);
    }
    if (s.spec.a > 0.0)
    {
        dlit *= min(nl * 6.0, 1.0) * dist_atten;
        if (hv.nh > 0.0)
        {
            const float scol = legacyLampSpec(t, hv.nh, nl, hv.nv, hv.vh, s.spec.a);
            final_colour += clamp(dlit * scol * s.spec.rgb * shadow, float3(0.0), float3(1.0));
        }
    }
    if (s.env > 0.0)
    {
        // the projection seen in the surface's mirror direction, met at the projector's near plane
        const float3 ref = reflect(s.dir, s.n);
        const float3 pdelta = pj.nearP.xyz - s.P;
        const float ds = dot(ref, pj.normalRange.xyz);
        if (ds < 0.0)
        {
            const float3 pfinal = s.P + ref * dot(pdelta, pj.normalRange.xyz) / ds;
            float4 stc = pj.sceneToProjector * float4(pfinal, 1.0);
            if (stc.z > 0.0)
            {
                stc /= stc.w;
                if (stc.x < 1.0 && stc.y < 1.0 && stc.x > 0.0 && stc.y > 0.0)
                {
                    final_colour += colour * projectorSpecularTap(scene, slot, stc.xy, (1.0 - s.spec.a) * (pj.lod * 0.6),
                                                                  pj.lod).rgb * shadow * s.env;
                }
            }
        }
    }
    return max(final_colour, float3(0.0));
}

/// The lamps at a deferred hit: every light its grid cell lists, as the light passes add them after the lighting
/// pass (final_scale 0.9 in the lamps' classic mode). The two projectors the raster shadows cast their shadows by a
/// ray each (projectorShadow); the rest are unshadowed, as in the raster; no ambient occlusion at hits. Ng, the eye
/// distance, rigged, the pixel and the ray start those rays as the sun's.
inline float3 hitLamps(constant RTFrameConstants& k, constant RTSceneArgs& scene, thread const HitLightTable& lt,
                       thread const HitTextures& t, thread const LampSurface& s,
                       instance_acceleration_structure accel, FunctionTable functions, device atomic_uint* counters,
                       float3 Ng, float eye_distance, bool rigged, uint pixel, uint ray_index)
{
    const uint lights = lightTableCount(lt);
    uint first = 0u;
    uint count = 0u;
    if (lights == 0u || !lightCell(lt.grid, s.P, first, count))
    {
        return float3(0.0);
    }
    float3 sum = float3(0.0);
    for (uint e = 0u; e < min(count, lights); ++e)
    {
        const uint i = lt.grid[first + e];
        if (i >= lights)
        {
            continue;
        }
        const device RTLight& L = lt.lights[i];
        float3 c = float3(0.0);
        if (L.projector == RT_NO_PROJECTOR)
        {
            c = deferredPointLamp(t, L, s);
        }
        else if (lt.projectors != nullptr)
        {
            device const RTProjector& pj = lt.projectors[L.projector];
            const float shadow = projectorShadow(k, scene, accel, functions, counters, L, pj, s.P, Ng, eye_distance,
                                                 rigged, pixel, ray_index);
            c = deferredSpotLamp(scene, t, L, pj, s, shadow);
        }
        sum += max(finiteOrZero(c), float3(0.0));
    }
    return sum * (k.lampClassicMode > 0u ? 0.9 : 1.0);
}

/// deferredUtil.glsl's pbrCalcPointLightOrSpotLight (pbralphaF.glsl's light loop), before its final_scale.
inline float3 forwardPbrLamp(device const RTLight& L, thread const LampSurface& s)
{
    const bool point = L.projector == RT_NO_PROJECTOR;
    const float is_pointlight = point ? 1.0 : 0.0;
    const float3 ld = point ? float3(0.0) : L.axis.xyz; // the spot direction setupHWLights sends
    float3 lv = L.centreSize.xyz - s.P;
    const float light_dist = length(lv);
    const float dist = light_dist / L.centreSize.w;
    if (!(dist <= 1.0))
    {
        return float3(0.0);
    }
    lv /= max(light_dist, 1e-6);
    const float dist_atten = calcLegacyDistanceAttenuation(dist, L.colourFalloff.a);
    const float spot = max(dot(-ld, lv), is_pointlight);
    const float spot_atten = spot * spot; // GL_SPOT_EXPONENT 2
    const float3 intensity = spot_atten * dist_atten * L.colourFalloff.rgb * 3.0;
    float nl = 0.0;
    float3 diff = float3(0.0);
    float3 spec = float3(0.0);
    pbrPunctual(s.diffuseColour, s.specularColour, s.rough, s.n, s.v, lv, nl, diff, spec);
    return intensity * clamp(nl * (diff + spec), float3(0.0), float3(10.0));
}

/// alphaF.glsl's calcPointLightOrSpotLight (material false: diffuse only) and materialF.glsl's (material true: with
/// the highlight), before their final_scale. setupHWLights' terms are rebuilt from the table: linear attenuation
/// la = 3 (1 + 2 raw falloff) / size, quadratic fa = falloff + 1, so the programs' inverted la is the size again.
inline float3 forwardLegacyLamp(thread const HitTextures& t, device const RTLight& L, thread const LampSurface& s,
                                bool material)
{
    const float3 light_col = L.colourFalloff.rgb;
    const float size = L.centreSize.w;
    const float falloff = L.colourFalloff.a;
    const float la = 3.0 * (1.0 + (falloff / kDeferredLightFalloff) * 2.0) / size;
    const float fa = falloff + 1.0;
    const bool point = L.projector == RT_NO_PROJECTOR;
    const float is_pointlight = point ? 1.0 : 0.0;
    const float3 ln = point ? float3(0.0) : L.axis.xyz;

    const float falloff_factor = 12.0 * fa - 9.0;
    const float inverted_la = falloff_factor / la;
    float3 col = float3(0.0);
    float3 lv = L.centreSize.xyz - s.P;
    float dist = length(lv);
    float da = 1.0;
    if (!(dist > 0.0 && inverted_la > 0.0))
    {
        return col;
    }
    dist /= inverted_la;
    lv = normalize(lv);
    float dist_atten = clamp(1.0 - (dist - 1.0 * (1.0 - fa)) / fa, 0.0, 1.0);
    dist_atten *= dist_atten;
    dist_atten *= 2.0;
    if (dist_atten <= 0.0)
    {
        return col;
    }
    const float spot = max(dot(-ln, lv), is_pointlight);
    da *= spot * spot; // GL_SPOT_EXPONENT 2
    da *= dot(s.n, lv);
    if (!material)
    {
        da = max(0.0, da);
        if (da > 0.0)
        {
            col = clamp(da * dist_atten, 0.0, 1.0) * light_col * s.diffuse;
        }
        return col;
    }
    float lit = 0.0;
    if (da >= 0.0)
    {
        lit = clamp(da * dist_atten, 0.0, 1.0);
        col = lit * light_col * s.diffuse;
    }
    if (s.spec.a > 0.0)
    {
        const float3 npos = s.v;
        const float3 h = normalize(lv + npos);
        const float nh = dot(s.n, h);
        const float nv = dot(s.n, npos);
        const float vh = dot(npos, h);
        const float fres = pow(max(1.0 - dot(h, npos), 0.0), 5.0) * 0.4 + 0.5;
        const float gtdenom = 2.0 * nh;
        const float gt = max(0.0, min(gtdenom * nv / vh, gtdenom * da / vh));
        if (nh > 0.0)
        {
            const float scol = fres * t.lightFunc.sample(kLookupSampler, float2(nh, s.spec.a), level(0.0)).r * gt /
                               (nh * da);
            col += clamp(lit * scol * light_col * s.spec.rgb, float3(0.0), float3(1.0));
        }
    }
    return col;
}

/// The forward pass's local lights at a blended hit: the table's lights flagged forward (setupHWLights' units 2-7,
/// the nearest to the camera), wherever the hit is, as the forward programs' light loops take them (final_scale 0.9
/// in classic mode). Unshadowed.
inline float3 forwardLamps(constant RTFrameConstants& k, thread const HitLightTable& lt, thread const HitTextures& t,
                           thread const LampSurface& s, uint kind)
{
    const uint lights = min(lightTableCount(lt), kForwardLightUnits);
    float3 sum = float3(0.0);
    for (uint i = 0u; i < lights; ++i)
    {
        const device RTLight& L = lt.lights[i];
        if ((L.flags & RT_LIGHT_FORWARD) == 0u)
        {
            continue;
        }
        float3 c;
        if (kind == RT_SHADE_FORWARD_PBR)
        {
            c = forwardPbrLamp(L, s);
        }
        else
        {
            c = forwardLegacyLamp(t, L, s, kind == RT_SHADE_FORWARD_MATERIAL);
        }
        sum += max(finiteOrZero(c * (k.classicMode > 0u ? 0.9 : 1.0)), float3(0.0));
    }
    return sum;
}

// ---- one hit's light ----

/// What one hit gives: `direct` all of its light but its own gloss; the gloss is `weight` x (the bounce's answer x
/// `share` + `probe` x (1 - share)), or `weight` x `probe` without a bounce. `bounce` false: the hit sends none.
struct HitLight
{
    float3 direct;
    float3 weight;
    float3 probe;
    float3 lamps;     ///< added after the lighting pass's clamp, as the lamps' own passes add
    float finalScale;
    float share;      ///< the traced share of the bounce's answer (the fade at the hit's roughness)
    bool bounce;
    bool answered;
    uint reason;
    float3 N;         ///< for the bounce
    float rough;
    float glow;       ///< the face's glow as the glow pass draws it (the glow times the base texture's alpha)
};

/// The hit's light by its raster program: the deferred programs for opaque faces (softenLightF.glsl and the lamp
/// passes), the forward programs for blended ones (pbralphaF.glsl, alphaF.glsl, materialF.glsl in blend mode), the
/// full-bright programs as drawn. Where the raster's lighting reads the camera-to-point direction, the ray's
/// direction stands in (the hit is seen from the ray's origin); positions stay the hit's own. `unfolded` is the
/// eye-space point the camera would see the hit at with its path straightened: the origin pixel's view direction
/// times the whole path's length from the camera. For a flat mirror it is the hit's mirror image, the point a
/// camera mirrored in it sees the hit at; the sun shadow's cascade rules are taken there (hitShadow).
inline HitLight shadeHit(constant RTFrameConstants& k, constant RTSceneArgs& scene, instance_acceleration_structure accel,
                         FunctionTable functions, device atomic_uint* counters, device const RTProbeData& pd,
                         thread const HitLightTable& lt, thread const HitTextures& t, const device RTInstanceRecord& inst,
                         const device RTFaceRecord& face, thread const RTHit& hit, thread const HitPoint& h, float3 dir,
                         float3 unfolded, uint pixel, uint ray_index)
{
    HitLight out;
    out.direct = float3(0.0);
    out.weight = float3(0.0);
    out.probe = float3(0.0);
    out.lamps = float3(0.0);
    out.finalScale = k.classicMode > 0u ? 1.1 : 1.0;
    out.share = 0.0;
    out.bounce = false;
    out.answered = false;
    out.reason = RT_REASON_NOT_SHADEABLE;
    out.N = h.N;
    out.rough = 1.0;
    out.glow = 0.0;

    const uint kind = face.shadeKind;
    if (kind >= RT_SHADE_NONE)
    {
        return out;
    }
    const bool forward = kind == RT_SHADE_FORWARD_PBR || kind == RT_SHADE_FORWARD_LEGACY ||
                         kind == RT_SHADE_FORWARD_MATERIAL;
    const HitMaterial m = hitMaterial(k, scene, inst, face, hit, h);
    if (m.discarded)
    {
        // no surface here in the drawn picture, and the ray does not go on through it: no answer
        return out;
    }
    // the glow pass adds the face's glow times its texture's alpha to the frame's glow mask
    out.glow = saturate(face.emissive.a * m.texAlpha);
    // the vertex normal, turned as the material's normal is, for the programs that read no normal map
    const float3 vertex_n = h.N * h.front;
    const float3 n = kind == RT_SHADE_FORWARD_LEGACY || kind == RT_SHADE_FULLBRIGHT_SHINY ? vertex_n : m.N;
    const float3 v = -dir;
    const float3 Pe = eyePoint(k, h.P);
    const float3 look = normalize(eyeVector(k, dir)); // the raster's normalize(pos) in eye space
    const float3 Ne = normalize(eyeVector(k, n));
    const float3 light_dir = normalize(k.sunDirection.xyz);
    const float eye_distance = length(Pe);
    const ProbeSet probes = preProbeSample(k, pd, Pe, 1);
    const float3 refl = normalize(reflect(look, Ne));
    const bool want_lamps = k.shadeTerm == 0u || k.shadeTerm == 4u;

    if (kind == RT_SHADE_FULLBRIGHT || kind == RT_SHADE_FULLBRIGHT_SHINY)
    {
        // the base colour at the hit triangle's own texture level, as every other kind takes it
        float3 colour = m.base;
        if (kind == RT_SHADE_FULLBRIGHT_SHINY)
        {
            // fullbrightShinyF.glsl's strength is the vertex alpha, which for these faces (no material, not in the
            // alpha pool) holds the shininess: the draw's environment intensity
            const float3 legacyenv = sampleProbeSet(k, pd, t, probes, Pe, refl, 0.0, false, float3(0.0));
            applyLegacyEnv(colour, legacyenv, look, Ne, face.envIntensity);
        }
        out.direct = k.shadeTerm == 0u || k.shadeTerm == 1u || k.shadeTerm == 7u ? colour : float3(0.0);
        out.finalScale = 1.0;
        out.answered = true;
        out.reason = RT_REASON_ANSWERED;
        return out;
    }

    float3 sunlit, amblit;
    hitSkyLight(k, n, light_dir, sunlit, amblit);
    const bool need_shadow = k.shadeTerm == 0u || k.shadeTerm == 3u;
    float shadow = need_shadow ? hitShadow(k, scene, accel, functions, counters, h.P, h.Ng, eye_distance, unfolded,
                                           dot(n, light_dir), (hit.flags & RT_HIT_RIGGED) != 0, pixel, ray_index)
                               : 1.0;
    shadow = mix(shadow, 1.0, k.shadowLift);
    LampSurface s = lampSurface(h.P, n, dir);
    const bool rigged = (hit.flags & RT_HIT_RIGGED) != 0;

    if (kind == RT_SHADE_DEFERRED_PBR || kind == RT_SHADE_FORWARD_PBR)
    {
        // softenLightF.glsl 184-214 and pbralphaF.glsl 238-345: the same probes (transparent changes only the
        // screen-space reflections, which hits do not have), pbrBaseLight, then the lamps
        float3 irradiance = amblit;
        if (k.classicMode == 0u)
        {
            irradiance = sampleProbeSet(k, pd, t, probes, Pe, Ne, 0.0, true, amblit);
        }
        const float gloss = 1.0 - m.rough;
        out.probe = sampleProbeSet(k, pd, t, probes, Pe, refl, (1.0 - gloss) * k.maxProbeLod, false,
                                   float3(0.0));
        float3 diffuse_colour, specular_colour;
        calcDiffuseSpecular(m.base, m.metal, diffuse_colour, specular_colour);
        const float nv = clamp(abs(dot(m.N, v)), 0.001, 1.0);
        out.weight = pbrIblWeight(t, specular_colour, nv, m.rough, m.ao);
        float3 sun_term = float3(0.0);
        out.direct = pbrBaseLightDirect(k, diffuse_colour, specular_colour, v, m.N, m.rough, light_dir, sunlit, shadow,
                                        irradiance, m.emissive, m.ao, sun_term);
        if (want_lamps)
        {
            s.pbr = true;
            s.diffuseColour = diffuse_colour;
            s.specularColour = specular_colour;
            s.rough = m.rough;
            s.metal = m.metal;
            // the forward pass adds its lights before its final_scale; the light passes add theirs after the clamp
            out.lamps = forward ? forwardLamps(k, lt, t, s, kind) * out.finalScale
                                : hitLamps(k, scene, lt, t, s, accel, functions, counters, h.Ng, eye_distance, rigged,
                                           pixel, ray_index);
        }
        switch (k.shadeTerm)
        {
        case 1u: out.direct = m.base; out.weight = float3(0.0); break;
        case 2u: out.direct = sun_term; out.weight = float3(0.0); break;
        case 3u: out.direct = float3(shadow); out.weight = float3(0.0); break;
        case 4u: out.direct = float3(0.0); out.weight = float3(0.0); break;
        case 5u: out.direct = irradiance * diffuse_colour * m.ao; out.weight = float3(0.0); break;
        case 6u: out.direct = float3(0.0); break;
        case 7u: out.direct = m.emissive; out.weight = float3(0.0); break;
        default: break;
        }
        out.rough = m.rough;
        const float span = max(k.roughLimit - k.roughFade, 1e-4);
        out.share = m.rough <= k.roughFade ? 1.0 : saturate((k.roughLimit - m.rough) / span);
        out.bounce = !forward && m.rough <= k.bounceRoughLimit && face.alphaMode != RT_ALPHA_BLEND &&
                     any(out.weight > 0.0);
        out.N = m.N;
        out.answered = true;
        out.reason = RT_REASON_ANSWERED;
        return out;
    }

    // legacy: softenLightF.glsl 232-301 (deferred), materialF.glsl 439-571 (forward material: the sun's shadow alone,
    // not lifted by the emissive share) and alphaF.glsl 283-420 (forward legacy: the vertex normal, irradiance only,
    // no highlight, environment or emissive share)
    const bool deferred = kind == RT_SHADE_DEFERRED_LEGACY;
    const bool plain = kind == RT_SHADE_FORWARD_LEGACY;
    const float4 spec = plain ? float4(0.0) : m.spec;
    const float env = plain ? 0.0 : m.env;
    const float emissive = plain ? 0.0 : m.emissiveMask;
    const float scol = deferred ? max(shadow, emissive) : shadow;
    float da = clamp(dot(n, light_dir), 0.0, 1.0);
    float3 irradiance = amblit;
    if (k.classicMode == 0u)
    {
        irradiance = sampleProbeSet(k, pd, t, probes, Pe, Ne, 0.0, true, amblit);
    }
    float3 glossenv = float3(0.0);
    float3 legacyenv = float3(0.0);
    if (spec.a > 0.0)
    {
        glossenv = sampleProbeSet(k, pd, t, probes, Pe, refl, (1.0 - spec.a) * k.maxProbeLod, false, float3(0.0));
    }
    if (env > 0.0)
    {
        legacyenv = sampleProbeSet(k, pd, t, probes, Pe, refl, 0.0, false, float3(0.0));
    }
    glossenv = clamp(glossenv, float3(0.0), float3(10.0));
    float3 sun_linear = sunlit;
    float3 colour = irradiance;
    float3 sun_term;
    if (k.classicMode > 0u)
    {
        da = pow(da, 1.2);
        const float3 sun_contrib = float3(min(da, scol));
        sun_term = linearToSrgb(sun_contrib) * sun_linear * 0.7;
        colour = srgbToLinear(colour * 0.9 + sun_term);
        sun_linear = srgbToLinear(sun_linear);
    }
    else
    {
        sun_term = min(da, scol) * sun_linear;
        colour += sun_term;
    }
    colour *= m.base;
    const float3 ambient = irradiance * m.base;
    float3 highlight = float3(0.0);
    if (spec.a > 0.0)
    {
        highlight = legacyHighlight(t, light_dir, n, v, spec, scol, sun_linear);
        colour += highlight;
        applyGlossEnv(colour, glossenv, spec, look, Ne);
    }
    colour = mix(colour, m.base, emissive);
    if (env > 0.0)
    {
        applyLegacyEnv(colour, legacyenv, look, Ne, env);
    }
    if (want_lamps)
    {
        s.diffuse = m.base;
        s.spec = spec;
        s.env = env;
        out.lamps = deferred ? hitLamps(k, scene, lt, t, s, accel, functions, counters, h.Ng, eye_distance, rigged,
                                        pixel, ray_index)
                             : forwardLamps(k, lt, t, s, kind) * out.finalScale;
    }
    switch (k.shadeTerm)
    {
    case 1u: colour = m.base; break;
    case 2u: colour = da * sunlit * m.base + highlight; break;
    case 3u: colour = float3(scol); break;
    case 4u: colour = float3(0.0); break;
    case 5u: colour = ambient; break;
    case 6u: colour = glossenv; break;
    case 7u: colour = m.base * emissive; break;
    default: break;
    }
    out.direct = colour;
    out.N = n;
    out.answered = true;
    out.reason = RT_REASON_ANSWERED;
    return out;
}
} // namespace luminous_rt

#endif // LUMINOUS_RT_HIT_H

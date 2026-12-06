// Helpers of the ray-traced reflection kernels: the G-buffer as the lighting shaders read it, rays from the
// camera and from a surface, the intersector's settings and a hit's flat base colour.
//
// Every target has GL's row order (memory row 0 is GL's bottom row), so pixel p is GL's texel p and its
// texture coordinate is (p + 0.5) / size.

#ifndef LUMINOUS_RT_UTIL_H
#define LUMINOUS_RT_UTIL_H

#include <metal_stdlib>
#include <metal_raytracing>
#include "rtshared.h"

using namespace metal;
using namespace metal::raytracing;

namespace luminous_rt
{
typedef intersector<triangle_data, instancing> Intersector;
typedef intersection_result<triangle_data, instancing> Result;
typedef intersection_function_table<triangle_data, instancing> FunctionTable;

/// Texture reads at a hit: an explicit level, as compute has no implicit one; repeat, as the raster samples.
constexpr sampler kSurface(filter::linear, mip_filter::linear, address::repeat);
/// Texture reads at a hit with anisotropic filtering: explicit gradients; the anisotropy the raster's setting allows
/// is kept by the gradients themselves (anisotropicGradients).
constexpr sampler kSurfaceAnisotropic(filter::linear, mip_filter::linear, address::repeat, max_anisotropy(16));

constant float GBUFFER_FLAG_SKIP_ATMOS = 0.0; ///< the sky: its colour as it is
constant float GBUFFER_FLAG_HAS_PBR = 0.67;
constant float GBUFFER_FLAG_HAS_HDRI = 1.0;   ///< an HDRI sky: its colour as it is

inline bool hasFlag(float data, float flag)
{
    return abs(data - flag) < 0.1;
}

inline uint packPixel(uint2 p)
{
    return p.x | (p.y << 16);
}

inline uint2 unpackPixel(uint p)
{
    return uint2(p & 0xFFFFu, p >> 16);
}

/// The key of a frame pixel (packed) as a pixel of the whole frame, x | y << 16 modulo 65536 each (an overlap outside
/// the whole frame has negative coordinates). Every hash and sample sequence keyed to a pixel takes it, so a render in
/// pieces sends the rays one piece would send; the frame's own pixel still addresses its targets. In one piece it is
/// the packed pixel itself.
inline uint wholePixel(constant RTFrameConstants& k, uint packed)
{
    const int2 q = int2(unpackPixel(packed)) + int2(k.pieceX, k.pieceY);
    return (uint(q.x) & 0xFFFFu) | ((uint(q.y) & 0xFFFFu) << 16);
}

inline float2 texCoord(uint2 p, constant RTFrameConstants& k)
{
    return (float2(p) + 0.5) / float2(k.frameWidth, k.frameHeight);
}

/// The eye-space position of GL depth d at tc, as deferredUtil.glsl's getPositionWithDepth.
inline float3 eyePosition(constant RTFrameConstants& k, float2 tc, float d)
{
    const float4 p = k.invProj * float4(tc * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
    return p.xyz / p.w;
}

inline float3 toScene(constant RTFrameConstants& k, float3 p)
{
    return (k.sceneFromView * float4(p, 1.0)).xyz;
}

inline float3 toSceneDirection(constant RTFrameConstants& k, float3 v)
{
    return (k.sceneFromView * float4(v, 0.0)).xyz;
}

/// What a ray carries into the intersection functions.
struct Payload
{
    uint candidates; ///< intersection-function calls so far
    uint capped;     ///< 1: the cap ended the search
    uint pixel;      ///< the ray's origin pixel in the whole frame (wholePixel): the key of its hashes
    uint ray;        ///< the ray's index within its pixel
    uint frameKey;
    float coneWidth;  ///< the ray's cone width at its origin, metres
    float coneSpread; ///< the cone's growth per metre along the ray: the camera pixel's angle, radians
    float3 stepX;     ///< camera rays: the direction's change to the next pixel right, scene space; 0 otherwise
    float3 stepY;     ///< camera rays: the direction's change to the next pixel down, scene space; 0 otherwise
    uint kind;        ///< RT_RAY_REFLECT or RT_RAY_SHADOW
    float transmit;   ///< shadow rays: 1 lit, 0.5 behind a half-shadowing layer
    float alphaStep;  ///< the blended faces' step through the frames, (frameIndex + 0.5) / frames; below 0 off
    float alphaStepBack; ///< the step of back-facing blended candidates (alphaSortStepReversed); below 0 off
    float3 originStepX; ///< the origin's change to the next pixel right, scene space; 0 for camera rays
    float3 originStepY; ///< the origin's change to the next pixel down, scene space; 0 for camera rays
    float lobe;         ///< a rough ray's lobe: its footprint's axes widen by this much per metre; 0 for a mirror ray
    uint anisotropy;    ///< the samplers' anisotropy for the texture levels; 0 or 1 off
};

/// A unit vector as two snorm16 of its octahedral map (x low, y high); 0 never results.
inline uint octEncode(float3 v)
{
    v /= max(abs(v.x) + abs(v.y) + abs(v.z), 1e-20);
    float2 e = v.z >= 0.0 ? v.xy : (1.0 - abs(v.yx)) * select(float2(-1.0), float2(1.0), v.xy >= 0.0);
    const int2 q = int2(round(clamp(e, -1.0, 1.0) * 32767.0));
    return (uint(q.x) & 0xFFFFu) | (uint(q.y) << 16) | (q.x == 0 && q.y == 0 ? 1u : 0u);
}

inline float3 octDecode(uint bits)
{
    const float2 e = float2(float(int(bits << 16) >> 16), float(int(bits) >> 16)) / 32767.0;
    float3 v = float3(e, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
    {
        v.xy = (1.0 - abs(v.yx)) * select(float2(-1.0), float2(1.0), v.xy >= 0.0);
    }
    return normalize(v);
}

/// The angle one pixel of the frame spans at p: the camera ray's cone spread.
inline float pixelSpread(constant RTFrameConstants& k, uint2 p)
{
    const float3 a = normalize(eyePosition(k, texCoord(p, k), 1.0));
    const float3 b = normalize(eyePosition(k, (float2(p) + float2(1.5, 0.5)) / float2(k.frameWidth, k.frameHeight), 1.0));
    return length(b - a);
}

/// globalF.glsl's decodeNormal: the G-buffer's eye-space normal.
inline float3 decodeNormal(float2 enc)
{
    const float2 fenc = enc * 4.0 - 2.0;
    const float f = dot(fenc, fenc);
    const float g = sqrt(max(1.0 - f / 4.0, 0.0));
    return float3(fenc * g, 1.0 - f / 2.0);
}

/// The far plane's depth: the sky and nothing drawn.
inline bool isSky(float d)
{
    return d >= 1.0;
}

inline float srgbToLinear(float c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

inline float3 srgbToLinear(float3 c)
{
    return float3(srgbToLinear(c.r), srgbToLinear(c.g), srgbToLinear(c.b));
}

inline uint hash32(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

/// A value in [0, 1) that stays the same over the frames for one pixel, ray, face and triangle.
inline float blendThreshold(uint pixel, uint ray, uint seed, uint number)
{
    uint h = hash32(pixel ^ 0x9e3779b9u);
    h = hash32(h ^ (ray * 0x85ebca6bu));
    h = hash32(h ^ seed);
    h = hash32(h ^ (number & 0xFFFFFFu));
    return float(h >> 8) * (1.0 / 16777216.0);
}

/// The step of the render's alpha sorting through its frames, (frameIndex + 0.5) / frames as the raster's
/// alphaSortStep gives it; -1 (off) for a render of one frame.
inline float alphaSortStep(constant RTFrameConstants& k)
{
    return k.frames >= 2u && k.frameIndex < k.frames ? (float(k.frameIndex) + 0.5) / float(k.frames) : -1.0;
}

/// The same steps in bit-reversed order, for back-facing candidates of blended faces: frame f takes the f-th value of
/// the bit-reversed sequence over the next power of two of the frame count, values at or above the count skipped, so
/// every step is taken once and a face's coverage over the frames is the same as in frame order. Against the frame
/// order of the front faces, the front and back face of a blended prim walk a two-dimensional stratified set over
/// the frames, and a ray through both stops in close to 1 - (1 - a1)(1 - a2) of the frames at every pixel, the
/// coverage the raster's sorted blending gives the two faces; in one order, their overlap is a random share per
/// pixel that stays the same over the frames. -1 (off) for a render of one frame.
inline float alphaSortStepReversed(constant RTFrameConstants& k)
{
    if (k.frames < 2u || k.frameIndex >= k.frames)
    {
        return -1.0;
    }
    const uint bits = 32u - clz(k.frames - 1u);
    uint frame = k.frameIndex;
    if ((k.frames & (k.frames - 1u)) == 0u)
    {
        frame = reverse_bits(k.frameIndex) >> (32u - bits);
    }
    else
    {
        uint seen = 0u;
        for (uint j = 0u; j < (1u << bits); ++j)
        {
            const uint r = reverse_bits(j) >> (32u - bits);
            if (r < k.frames)
            {
                if (seen == k.frameIndex)
                {
                    frame = r;
                    break;
                }
                ++seen;
            }
        }
    }
    return (float(frame) + 0.5) / float(k.frames);
}

/// Whether a blended face's candidate stops a reflection ray, by the raster's alpha-sort rule (pbralphaF.glsl's
/// luminousCoverage): solid where alpha > fract(offset + step), offset fixed over the frames for the ray's pixel
/// and index, the face and the triangle, so that over the frames each layer covers exactly its alpha; with the step
/// off, where alpha > offset. The step is alphaSortStep's, or alphaSortStepReversed's for a back-facing candidate of
/// a face the raster blends. Below MINIMUM_ALPHA never.
inline bool blendCovers(float alpha, float step, float offset)
{
    const float threshold = step >= 0.0 ? fract(offset + step) : offset;
    return alpha >= 1.0 / 255.0 && alpha > threshold;
}

/// What a candidate of a shadow ray casts by the shadow pass's own rule for its face (shadowAlphaMaskF.glsl,
/// pbrShadowAlphaMaskF.glsl, pbrShadowAlphaBlendF.glsl): 0 nothing, 0.5 half (the pass's stripes), 1 solid.
/// `tex_alpha` is the base texture's alpha alone; the legacy rule tests it against the shadow cutoff before the
/// face's alpha joins it, which full-bright faces do not take.
inline float shadowCast(const device RTFaceRecord& face, float tex_alpha)
{
    const float a = tex_alpha * face.baseColor.a;
    switch (face.shadowRule)
    {
    case RT_SHADOW_OPAQUE:
        return 1.0;
    case RT_SHADOW_LEGACY_ALPHA:
    {
        if (tex_alpha < face.legacy.y)
        {
            return 0.0;
        }
        const float b = (face.flags & RT_FACE_FULLBRIGHT) != 0 ? tex_alpha : a;
        return b < 0.05 ? 0.0 : b < 0.88 ? 0.5 : 1.0;
    }
    case RT_SHADOW_PBR_MASK:
        return a < face.legacy.y ? 0.0 : 1.0;
    case RT_SHADOW_PBR_BLEND:
        return a < 0.05 ? 0.0 : a < 0.88 ? 0.5 : 1.0;
    default:
        return 0.0;
    }
}

// ---- the reflection's directions ----

/// The bits of n mirrored about the binary point: a Hammersley set's second coordinate.
inline float radicalInverse2(uint n)
{
    return float(reverse_bits(n)) * (1.0 / 4294967296.0);
}

/// The 2D sample of ray `index` of `rays` in this frame: point frameIndex x rays + index of a Hammersley set of
/// frames x rays points, shifted modulo 1 (Cranley-Patterson) by two values hashed from the pixel, the frame offset
/// and the layer (0 the pixel's own rays, b the b-th bounce). The render's frames together stay stratified,
/// neighbouring pixels do not share a pattern, and another frame offset gives an independent set.
inline float2 reflectionSample2D(constant RTFrameConstants& k, uint pixel, uint index, uint rays, uint layer)
{
    const uint frames = max(k.frames, 1u);
    const uint n = min(k.frameIndex, frames - 1u) * rays + index;
    const float count = float(frames * rays);
    const float2 u = float2((float(n) + 0.5) / count, radicalInverse2(n));
    const uint h0 = hash32(pixel ^ hash32((k.frameOffset * 0x9e3779b9u) ^ (layer * 0x85ebca6bu) ^ 0x68e31da4u));
    const uint h1 = hash32(h0 ^ 0xb5297a4du);
    const float2 shift = float2(float(h0 >> 8), float(h1 >> 8)) * (1.0 / 16777216.0);
    return fract(u + shift);
}

/// A microfacet normal of the GGX distribution as seen from ve (Heitz 2018, "Sampling the GGX distribution of
/// visible normals"), in the frame whose z is the shaded normal; alpha the raster's alphaRoughness.
inline float3 ggxVisibleNormal(float3 ve, float alpha, float2 u)
{
    const float3 vh = normalize(float3(alpha * ve.x, alpha * ve.y, ve.z));
    const float lensq = vh.x * vh.x + vh.y * vh.y;
    const float3 t1 = lensq > 0.0 ? float3(-vh.y, vh.x, 0.0) * rsqrt(lensq) : float3(1.0, 0.0, 0.0);
    const float3 t2 = cross(vh, t1);
    const float r = sqrt(u.x);
    const float phi = 6.28318530717959 * u.y;
    const float p1 = r * cos(phi);
    const float s = 0.5 * (1.0 + vh.z);
    const float p2 = (1.0 - s) * sqrt(max(1.0 - p1 * p1, 0.0)) + s * r * sin(phi);
    const float3 nh = p1 * t1 + p2 * t2 + sqrt(max(0.0, 1.0 - p1 * p1 - p2 * p2)) * vh;
    return normalize(float3(alpha * nh.x, alpha * nh.y, max(0.0, nh.z)));
}

/// The lobe a reflection ray of roughness `rough` widens its footprint by: alpha = max(rough, 8/255)^2 (the
/// raster's alphaRoughness and floor, deferredUtil.glsl), 0 for the exact mirror below mirrorBelow.
inline float reflectionLobe(constant RTFrameConstants& k, float rough)
{
    const float r = max(rough, 8.0 / 255.0);
    return rough < k.mirrorBelow ? 0.0 : r * r;
}

/// A reflection ray's direction: v toward the viewer, n the shaded normal, ng the geometric normal on v's side,
/// rough the roughness (after the curvature guard), u the 2D sample. Below mirrorBelow the exact mirror direction
/// about n; otherwise the mirror direction about a GGX visible normal of alpha = max(rough, 8/255)^2 in n's frame.
/// A direction under the geometric surface is folded back above it.
inline float3 reflectionDirection(constant RTFrameConstants& k, float3 v, float3 n, float3 ng, float rough, float2 u)
{
    float3 d;
    const float alpha = reflectionLobe(k, rough);
    if (alpha == 0.0)
    {
        d = reflect(-v, n);
    }
    else
    {
        // an orthonormal frame about n (Duff et al. 2017)
        const float sgn = n.z >= 0.0 ? 1.0 : -1.0;
        const float a = -1.0 / (sgn + n.z);
        const float b = n.x * n.y * a;
        const float3 tx = float3(1.0 + sgn * n.x * n.x * a, sgn * b, -sgn * n.x);
        const float3 ty = float3(b, sgn + n.y * n.y * a, -n.y);
        float3 ve = float3(dot(v, tx), dot(v, ty), dot(v, n));
        ve.z = max(ve.z, 1e-4);
        ve = normalize(ve);
        const float3 l = reflect(-ve, ggxVisibleNormal(ve, alpha, u));
        d = l.x * tx + l.y * ty + l.z * n;
    }
    d -= 2.0 * min(dot(d, ng), 0.0) * ng;
    return normalize(d);
}

/// A bounce ray's direction: one sample of the pixel's ray `ray_index` of its `rays`, layer `bounce`, as
/// reflectionDirection; the same points of the set as the pixel's own rays take, so that over the frames each
/// bounce layer covers its whole lobe.
inline float3 bounceSample(constant RTFrameConstants& k, uint pixel, uint ray_index, uint rays, uint bounce, float3 v,
                           float3 n, float3 ng, float rough)
{
    return reflectionDirection(k, v, n, ng, rough, reflectionSample2D(k, pixel, ray_index, rays, bounce));
}

// ---- the depth's surface ----

/// The eye-space position the depth holds at q; w 0 for the sky or outside the frame.
inline float4 depthPoint(constant RTFrameConstants& k, depth2d<float, access::read> depth, int2 q)
{
    if (q.x < 0 || q.y < 0 || q.x >= int(k.frameWidth) || q.y >= int(k.frameHeight))
    {
        return float4(0.0);
    }
    const uint2 c = uint2(q);
    const float z = depth.read(c);
    return isSky(z) ? float4(0.0) : float4(eyePosition(k, texCoord(c, k), z), 1.0);
}

/// Which of a point's two neighbours along one axis (a on the plus side, b on the minus side, w 0 for none) lie on
/// its surface: both where the point lies within the tolerance of their midpoint (one plane through the three),
/// else the one whose distance from the eye is nearer the point's, if within the tolerance. So object edges never
/// count.
inline bool2 sameSurface(float3 p, float4 a, float4 b, float tolerance)
{
    if (a.w > 0.0 && b.w > 0.0 && distance(0.5 * (a.xyz + b.xyz), p) <= tolerance)
    {
        return bool2(true);
    }
    const float da = a.w > 0.0 ? abs(length(a.xyz) - length(p)) : FLT_MAX;
    const float db = b.w > 0.0 ? abs(length(b.xyz) - length(p)) : FLT_MAX;
    return bool2(da <= tolerance && da <= db, db <= tolerance && db < da);
}

/// The surface the depth holds around one pixel.
struct DepthSurface
{
    float3 p;   ///< eye space
    float3 dx;  ///< the step to the next pixel right, eye space; 0 where no neighbour on x lies on the surface
    float3 dy;  ///< the step to the next pixel up (GL's rows); 0 as dx
    bool4 same; ///< the edge neighbours on the surface: +x, -x, +y, -y
    bool ok;    ///< false for the sky
};

/// The depth's surface at q: its point, its steps (central where both neighbours of an axis lie on the surface,
/// one-sided where one does) and which neighbours lie on it, within the check's tolerance.
inline DepthSurface depthSurface(constant RTFrameConstants& k, depth2d<float, access::read> depth, int2 q)
{
    DepthSurface s;
    const float4 c = depthPoint(k, depth, q);
    s.p = c.xyz;
    s.dx = float3(0.0);
    s.dy = float3(0.0);
    s.same = bool4(false);
    s.ok = c.w > 0.0;
    if (!s.ok)
    {
        return s;
    }
    const float tolerance = k.checkTolerance * length(c.xyz) + k.checkToleranceMetres;
    const float4 xp = depthPoint(k, depth, q + int2(1, 0));
    const float4 xm = depthPoint(k, depth, q - int2(1, 0));
    const float4 yp = depthPoint(k, depth, q + int2(0, 1));
    const float4 ym = depthPoint(k, depth, q - int2(0, 1));
    const bool2 sx = sameSurface(c.xyz, xp, xm, tolerance);
    const bool2 sy = sameSurface(c.xyz, yp, ym, tolerance);
    s.same = bool4(sx, sy);
    s.dx = sx.x && sx.y ? 0.5 * (xp.xyz - xm.xyz) : sx.x ? xp.xyz - c.xyz : sx.y ? c.xyz - xm.xyz : float3(0.0);
    s.dy = sy.x && sy.y ? 0.5 * (yp.xyz - ym.xyz) : sy.x ? yp.xyz - c.xyz : sy.y ? c.xyz - ym.xyz : float3(0.0);
    return s;
}

/// The depth-derived normal of a surface, eye space, toward the eye; 0 where an axis has no step.
inline float3 depthNormal(thread const DepthSurface& s)
{
    const float3 n = cross(s.dx, s.dy);
    if (!(dot(n, n) > 0.0))
    {
        return float3(0.0);
    }
    const float3 u = normalize(n);
    return dot(u, s.p) > 0.0 ? -u : u;
}

/// The shaded normal at q (scene space) where q lies in the frame, else n.
inline float3 sceneNormalAt(constant RTFrameConstants& k, texture2d<float, access::read> normals, int2 q, float3 n)
{
    if (q.x < 0 || q.y < 0 || q.x >= int(k.frameWidth) || q.y >= int(k.frameHeight))
    {
        return n;
    }
    return normalize(toSceneDirection(k, decodeNormal(normals.read(uint2(q)).xy)));
}

/// The shaded normal's step to the next pixel along `axis`, from the neighbours on the pixel's surface (`same`:
/// plus side, minus side): central where both are, one-sided where one is, 0 where neither.
inline float3 normalStep(constant RTFrameConstants& k, texture2d<float, access::read> normals, int2 q, int2 axis,
                         bool2 same, float3 n)
{
    if (!same.x && !same.y)
    {
        return float3(0.0);
    }
    const float3 a = same.x ? sceneNormalAt(k, normals, q + axis, n) : n;
    const float3 b = same.y ? sceneNormalAt(k, normals, q - axis, n) : n;
    return (a - b) * (same.x && same.y ? 0.5 : 1.0);
}

/// The reflected direction's step (Igehy 1999): d the incident direction and dd its step, n the normal and dn its.
inline float3 reflectedStep(float3 d, float3 dd, float3 n, float3 dn)
{
    return dd - 2.0 * (dot(d, n) * dn + (dot(dd, n) + dot(d, dn)) * n);
}

/// The test's idle loop: k.spin turns, kept by a store no thread makes.
inline void spin(constant RTFrameConstants& k, device atomic_uint* counters)
{
    uint acc = 1u;
    for (uint i = 0; i < k.spin; ++i)
    {
        acc = acc * 1664525u + 1013904223u;
    }
    if (k.spin != 0 && acc == 0u)
    {
        atomic_fetch_add_explicit(&counters[RT_COUNTER_COUNT - 1], 1u, memory_order_relaxed);
    }
}

/// Second Life's front faces are counter-clockwise in a right-handed frame, which is the intersector's clockwise;
/// facing is decided in each instance's object space. Double-sided instances turn culling off themselves.
inline Result trace(ray r, instance_acceleration_structure accel, uint mask, FunctionTable functions,
                    thread Payload& payload)
{
    Intersector isect;
    isect.set_triangle_front_facing_winding(winding::clockwise);
    isect.set_triangle_cull_mode(triangle_cull_mode::back);
    isect.assume_geometry_type(geometry_type::triangle);
    return isect.intersect(r, accel, mask, functions, payload);
}

inline const device RTInstanceRecord& instanceOf(constant RTSceneArgs& scene, uint instance)
{
    return scene.instances[min(instance, max(scene.instanceCount, 1u) - 1u)];
}

inline const device RTFaceRecord& faceOf(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, uint face)
{
    return scene.faces[min(inst.firstFace + face, max(scene.faceCount, 1u) - 1u)];
}

inline float2 interpolateUV(const device RTTriangle& tri, float2 bary)
{
    return tri.uv0 * (1.0 - bary.x - bary.y) + tri.uv1 * bary.x + tri.uv2 * bary.y;
}

/// A role's texture transform: u' = dot(r0.xy, uv) + r0.z, v' = dot(r1.xy, uv) + r1.z.
inline float2 transformUV(const device RTFaceRecord& face, uint role, float2 uv)
{
    const float4 r0 = face.xform[role][0];
    const float4 r1 = face.xform[role][1];
    return float2(dot(r0.xy, uv) + r0.z, dot(r1.xy, uv) + r1.z);
}

inline uint textureSlot(constant RTSceneArgs& scene, uint slot, uint standin)
{
    return slot < scene.textureCount ? slot : standin;
}

inline float4 sampleTexture(constant RTSceneArgs& scene, uint slot, float2 uv, float lod)
{
    return scene.textures[slot].tex.sample(kSurface, uv, level(lod));
}

/// The level the raster's derivatives would pick for a footprint of `footprint` metres across: log2 of the texels
/// it spans, from the triangle's density (RTTriangle::number bits 24-31, in the structure's space), the instance's
/// scale across the triangle's plane and the role's texture transform; clamped to the texture's levels. `normal` is
/// the triangle's normal in scene space (any length): the plane's area grows by |det M| / |M^T n| (n of unit
/// length, M the instance's 3x3), so a face of a prim scaled unevenly gets its own texel size; a zero normal takes
/// the cube root of the determinant (an even scale). Level 0 where the density is unknown or the footprint is 0.
inline float textureLevel(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                          const device RTFaceRecord& face, uint role, uint slot, uint number, float footprint,
                          float3 normal)
{
    const uint q = number >> 24;
    if (q == 0u || !(footprint > 0.0))
    {
        return 0.0;
    }
    const float3 r0 = inst.objectToScene[0].xyz;
    const float3 r1 = inst.objectToScene[1].xyz;
    const float3 r2 = inst.objectToScene[2].xyz;
    const float scale_det = abs(dot(r0, cross(r1, r2)));
    const float4 t0 = face.xform[role][0];
    const float4 t1 = face.xform[role][1];
    const float uv_det = abs(t0.x * t1.y - t0.y * t1.x);
    if (!(scale_det > 0.0) || !(uv_det > 0.0))
    {
        return 0.0;
    }
    const texture2d<float> tex = scene.textures[slot].tex;
    const float texels = 0.5 * log2(float(tex.get_width()) * float(tex.get_height()));
    // log2 of the scene metres per structure unit across the triangle's plane
    float scale_log = log2(scale_det) / 3.0;
    const float normal_length = length(normal);
    if (normal_length > 0.0)
    {
        const float3 n = normal / normal_length;
        const float across = length(n.x * r0 + n.y * r1 + n.z * r2);
        const float area = scale_det / max(across, 1e-20);
        if (isfinite(area) && area > 0.0)
        {
            scale_log = 0.5 * log2(area);
        }
    }
    const float density = float(q) * 0.125 - 16.0 - scale_log + 0.5 * log2(uv_det);
    const float lod = texels + density + log2(footprint);
    return isfinite(lod) ? clamp(lod, 0.0, float(max(tex.get_num_mip_levels(), 1u) - 1u)) : 0.0;
}

/// The footprint across a candidate's surface for the raster's trilinear sampler: the ray's footprint over |cos| of
/// the angle between the ray and the triangle's plane normal, in scene space, as the raster's derivatives grow across
/// a surface seen at a slant and the sampler takes the longer axis. `direction` is the ray's in the instance's object
/// space, as an intersection function receives it. At most 64 times the footprint (6 levels); the footprint as it is
/// where the triangle cannot be read.
inline float slantFootprint(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, uint geometry,
                            uint primitive, float3 object_direction, float footprint)
{
    if (!(footprint > 0.0) || inst.mesh >= scene.meshCount)
    {
        return footprint;
    }
    const device RTMeshRecord& mesh = scene.meshes[inst.mesh];
    if (geometry >= mesh.geometryCount)
    {
        return footprint;
    }
    const device RTGeometryRecord& g = scene.geometries[mesh.firstGeometry + geometry];
    if (g.positions == nullptr || g.indices == nullptr || primitive >= g.triangleCount)
    {
        return footprint;
    }
    uint3 i;
    if ((g.flags & RT_GEOMETRY_INDEX32) != 0)
    {
        const device uint* ix = (const device uint*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    else
    {
        const device ushort* ix = (const device ushort*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    if (max(i.x, max(i.y, i.z)) >= g.vertexCount)
    {
        return footprint;
    }
    const float3 p0 = g.positions[i.x].xyz;
    const float3 n_object = cross(g.positions[i.y].xyz - p0, g.positions[i.z].xyz - p0);
    const float3 n = float3(dot(inst.normalToScene[0].xyz, n_object), dot(inst.normalToScene[1].xyz, n_object),
                            dot(inst.normalToScene[2].xyz, n_object));
    const float3 direction = float3(dot(inst.objectToScene[0].xyz, object_direction),
                                    dot(inst.objectToScene[1].xyz, object_direction),
                                    dot(inst.objectToScene[2].xyz, object_direction));
    const float lengths = length(n) * length(direction);
    const float c = lengths > 0.0 ? abs(dot(n, direction)) / lengths : 1.0;
    return isfinite(c) ? footprint / max(c, 1.0 / 64.0) : footprint;
}

/// A vector of an instance's object space in scene space.
inline float3 sceneVector(const device RTInstanceRecord& inst, float3 v)
{
    return float3(dot(inst.objectToScene[0].xyz, v), dot(inst.objectToScene[1].xyz, v),
                  dot(inst.objectToScene[2].xyz, v));
}

/// Where rasterLevel cannot read the triangle.
constant float kNoLevel = -1.0e30f;

/// A triangle of an instance in scene space: its first corner and its edges from it. False where it cannot be read.
inline bool sceneTriangle(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, uint geometry,
                          uint primitive, thread float3& p0, thread float3& e1, thread float3& e2)
{
    if (inst.mesh >= scene.meshCount)
    {
        return false;
    }
    const device RTMeshRecord& mesh = scene.meshes[inst.mesh];
    if (geometry >= mesh.geometryCount)
    {
        return false;
    }
    const device RTGeometryRecord& g = scene.geometries[mesh.firstGeometry + geometry];
    if (g.positions == nullptr || g.indices == nullptr || primitive >= g.triangleCount)
    {
        return false;
    }
    uint3 i;
    if ((g.flags & RT_GEOMETRY_INDEX32) != 0)
    {
        const device uint* ix = (const device uint*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    else
    {
        const device ushort* ix = (const device ushort*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    if (max(i.x, max(i.y, i.z)) >= g.vertexCount)
    {
        return false;
    }
    const float3 a = g.positions[i.x].xyz;
    p0 = sceneVector(inst, a) + float3(inst.objectToScene[0].w, inst.objectToScene[1].w, inst.objectToScene[2].w);
    e1 = sceneVector(inst, g.positions[i.y].xyz - a);
    e2 = sceneVector(inst, g.positions[i.z].xyz - a);
    return true;
}

/// Where the rays of the next pixel right and down (directions dir_x and dir_y, starting origin_x and origin_y
/// from the ray's origin; scene space) meet the plane through the hit with normal n, less the hit (`to_hit`, from
/// the ray's origin): the hit's steps across its surface. False where a neighbour's ray runs along the plane.
inline bool planeSteps(float3 to_hit, float3 n, float3 dir_x, float3 dir_y, float3 origin_x, float3 origin_y,
                       thread float3& step_x, thread float3& step_y)
{
    const float cx = dot(dir_x, n);
    const float cy = dot(dir_y, n);
    if (!(abs(cx) > 0.0) || !(abs(cy) > 0.0))
    {
        return false;
    }
    step_x = origin_x + dir_x * (dot(to_hit - origin_x, n) / cx) - to_hit;
    step_y = origin_y + dir_y * (dot(to_hit - origin_y, n) / cy) - to_hit;
    return all(isfinite(step_x)) && all(isfinite(step_y));
}

/// A step v across a triangle (scene space) in texels of a role's texture: e1 and e2 the triangle's edges from its
/// first corner, n = e1 x e2, du1 and du2 the texture coordinates' changes along them, t0 and t1 the role's
/// transform rows, size the texture's level-0 size in texels.
inline float2 texelStep(float3 v, float3 e1, float3 e2, float3 n, float2 du1, float2 du2, float4 t0, float4 t1,
                        float2 size)
{
    const float nn = dot(n, n);
    const float a = dot(cross(v, e2), n) / nn;
    const float b = dot(cross(e1, v), n) / nn;
    const float2 duv = a * du1 + b * du2;
    return float2(dot(t0.xy, duv), dot(t1.xy, duv)) * size;
}

/// What the raster's screen derivatives see where a ray meets a triangle (a camera ray, or a reflection ray that
/// carries its pixel's differentials): the rays of the next pixel right and down (origin + origin_x, direction +
/// step_x; the same for y) are met with the triangle's plane and their texture coordinates found from its corners.
/// x the longer of the two steps, y the shorter, in texels of the texture as it is on the GPU; z texels per metre
/// across the triangle. x is kNoLevel where the triangle cannot be read, 1e30 where a neighbour's ray runs along
/// the plane (the coarsest level).
inline float3 rasterSteps(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                          const device RTFaceRecord& face, uint role, uint slot, const device RTTriangle& tri,
                          uint geometry, uint primitive, float3 object_direction, float distance, float3 step_x,
                          float3 step_y, float3 origin_x, float3 origin_y)
{
    float3 p0;
    float3 e1;
    float3 e2;
    if (!sceneTriangle(scene, inst, geometry, primitive, p0, e1, e2))
    {
        return float3(kNoLevel, 0.0, 0.0);
    }
    const float3 n = cross(e1, e2);
    const float3 direction = sceneVector(inst, object_direction);
    const float3 to_hit = direction * distance;
    if (!(dot(n, n) > 0.0) || !(abs(dot(to_hit, n)) > 0.0))
    {
        return float3(kNoLevel, 0.0, 0.0);
    }
    const float4 t0 = face.xform[role][0];
    const float4 t1 = face.xform[role][1];
    const texture2d<float> tex = scene.textures[slot].tex;
    const float2 size = float2(float(tex.get_width()), float(tex.get_height()));
    const float2 du1 = float2(tri.uv1) - float2(tri.uv0);
    const float2 du2 = float2(tri.uv2) - float2(tri.uv0);
    const float2 tu1 = float2(dot(t0.xy, du1), dot(t1.xy, du1)) * size;
    const float2 tu2 = float2(dot(t0.xy, du2), dot(t1.xy, du2)) * size;
    const float per_metre = sqrt(abs(tu1.x * tu2.y - tu1.y * tu2.x) / sqrt(dot(n, n)));
    float3 vx;
    float3 vy;
    if (!planeSteps(to_hit, n, direction + step_x, direction + step_y, origin_x, origin_y, vx, vy))
    {
        return float3(1e30, 1e30, 0.0);
    }
    const float a = length(texelStep(vx, e1, e2, n, du1, du2, t0, t1, size));
    const float b = length(texelStep(vy, e1, e2, n, du1, du2, t0, t1, size));
    if (!isfinite(a) || !isfinite(b))
    {
        return float3(1e30, 1e30, 0.0);
    }
    return float3(max(a, b), min(a, b), isfinite(per_metre) ? per_metre : 0.0);
}

/// A triangle's record (texture coordinates, face, number) from its geometry's copy; null where it cannot be read.
inline const device RTTriangle* triangleRecord(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                                               uint geometry, uint primitive)
{
    if (inst.mesh >= scene.meshCount)
    {
        return nullptr;
    }
    const device RTMeshRecord& mesh = scene.meshes[inst.mesh];
    if (geometry >= mesh.geometryCount)
    {
        return nullptr;
    }
    const device RTGeometryRecord& g = scene.geometries[mesh.firstGeometry + geometry];
    if (g.triangles == nullptr || primitive >= g.triangleCount)
    {
        return nullptr;
    }
    return g.triangles + primitive;
}

/// The hit's footprint as two steps across the plane with normal n (scene space, any length): the major axis
/// (footprint long, along the hit's axis, else along the ray's direction across the plane) and the minor one at a
/// right angle to it in the plane (spare long). False where either length or the direction is missing.
inline bool footprintAxes(thread const RTHit& hit, float3 n, thread float3& major, thread float3& minor)
{
    const float a = hit.footprint;
    const float b = as_type<float>(hit.spare);
    const float nn = dot(n, n);
    if (!(a > 0.0) || !(b > 0.0) || !isfinite(a) || !isfinite(b) || !(nn > 0.0) || !isfinite(nn))
    {
        return false;
    }
    const uint bits = hit.axis != 0u ? hit.axis : hit.direction;
    if (bits == 0u)
    {
        return false;
    }
    const float3 u = n * rsqrt(nn);
    float3 d = octDecode(bits);
    d -= u * dot(d, u);
    if (!(dot(d, d) > 1e-8))
    {
        return false;
    }
    d = normalize(d);
    major = d * a;
    minor = cross(u, d) * b;
    return true;
}

/// The footprint's two axes as a surface's texture coordinates change along them, before a role's transform.
struct HitFootprint
{
    float2 major;
    float2 minor;
    bool ok;
};

/// Gradients for kSurfaceAnisotropic that filter as a sampler of `anisotropy` (1-16) does: the shorter of the two (in
/// texels of a texture `size` large) made at least the longer over the anisotropy, at a right angle to the longer
/// where it has no length. False where the longer has no length or either is not finite.
inline bool anisotropicGradients(thread float2& gx, thread float2& gy, float2 size, uint anisotropy)
{
    const float2 tx = gx * size;
    const float2 ty = gy * size;
    const float lx = length(tx);
    const float ly = length(ty);
    if (!isfinite(lx) || !isfinite(ly) || !(max(lx, ly) > 0.0))
    {
        return false;
    }
    const float ratio = float(clamp(anisotropy, 1u, 16u));
    const float least = max(lx, ly) / ratio;
    if (lx >= ly)
    {
        if (ly < least)
        {
            gy = ly > 0.0 ? gy * (least / ly) : float2(-tx.y, tx.x) / ratio / size;
        }
    }
    else if (lx < least)
    {
        gx = lx > 0.0 ? gx * (least / lx) : float2(-ty.y, ty.x) / ratio / size;
    }
    return all(isfinite(gx)) && all(isfinite(gy));
}

/// A texture at uv filtered over the footprint, as the raster's anisotropic sampler filters a surface: the
/// footprint's axes through the transform rows t0 and t1 are the gradients. False where the footprint is not known
/// (fp.ok false) or gives no gradients; the caller then samples at its level.
inline bool footprintSample(constant RTSceneArgs& scene, uint slot, float2 uv, float4 t0, float4 t1,
                            thread const HitFootprint& fp, uint anisotropy, thread float4& out)
{
    if (!fp.ok)
    {
        return false;
    }
    const texture2d<float> tex = scene.textures[slot].tex;
    float2 gx = float2(dot(t0.xy, fp.major), dot(t1.xy, fp.major));
    float2 gy = float2(dot(t0.xy, fp.minor), dot(t1.xy, fp.minor));
    if (!anisotropicGradients(gx, gy, float2(float(tex.get_width()), float(tex.get_height())), anisotropy))
    {
        return false;
    }
    out = tex.sample(kSurfaceAnisotropic, uv, gradient2d(gx, gy));
    return true;
}

/// The sampler's level for a footprint's two axes: log2 of the major one; with anisotropic filtering (anisotropy
/// above 1) log2(max(major / anisotropy, minor)), as the sampler's anisotropic rule takes it.
inline float axesFootprint(float major, float minor, uint anisotropy)
{
    return anisotropy > 1u && minor > 0.0 ? max(major / float(anisotropy), minor) : major;
}

/// The base texture's level at a candidate: the raster's rule where the ray carries its pixel's differentials
/// (camera rays, and reflection rays from a pixel), the cone's footprint over the slant otherwise (bounce and
/// shadow rays); a rough ray's lobe widens both axes by distance x lobe; clamped to the levels.
inline float candidateLevel(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                            const device RTFaceRecord& face, const device RTTriangle& tri, uint slot, uint geometry,
                            uint primitive, float3 object_direction, float distance, float cone, float lobe,
                            float3 step_x, float3 step_y, float3 origin_x, float3 origin_y, uint anisotropy)
{
    float lod = kNoLevel;
    const float widen = lobe * distance;
    if (any(step_x != 0.0) || any(step_y != 0.0))
    {
        const float3 s = rasterSteps(scene, inst, face, RT_ROLE_BASE, slot, tri, geometry, primitive,
                                     object_direction, distance, step_x, step_y, origin_x, origin_y);
        if (s.x != kNoLevel)
        {
            const float w = widen * s.z;
            lod = log2(axesFootprint(s.x + w, s.y + w, anisotropy));
        }
    }
    if (lod == kNoLevel)
    {
        const float width = cone + widen;
        const float major = slantFootprint(scene, inst, geometry, primitive, object_direction, width);
        float3 p0;
        float3 e1;
        float3 e2;
        const float3 n = sceneTriangle(scene, inst, geometry, primitive, p0, e1, e2) ? cross(e1, e2) : float3(0.0);
        lod = textureLevel(scene, inst, face, RT_ROLE_BASE, slot, tri.number, axesFootprint(major, width, anisotropy),
                           n);
    }
    const uint levels = max(scene.textures[slot].tex.get_num_mip_levels(), 1u);
    return isnan(lod) ? 0.0 : clamp(lod, 0.0, float(levels - 1u));
}

/// The geometry's vertex colour at the barycentric coordinates of one of its triangles, 0-1; white where the
/// geometry has no colours or the triangle cannot be read.
inline float4 vertexColour(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, uint geometry,
                           uint primitive, float2 bary)
{
    if (inst.mesh >= scene.meshCount)
    {
        return float4(1.0);
    }
    const device RTMeshRecord& mesh = scene.meshes[inst.mesh];
    if (geometry >= mesh.geometryCount)
    {
        return float4(1.0);
    }
    const device RTGeometryRecord& g = scene.geometries[mesh.firstGeometry + geometry];
    if (g.colors == nullptr || g.indices == nullptr || primitive >= g.triangleCount)
    {
        return float4(1.0);
    }
    uint3 i;
    if ((g.flags & RT_GEOMETRY_INDEX32) != 0)
    {
        const device uint* ix = (const device uint*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    else
    {
        const device ushort* ix = (const device ushort*)g.indices + primitive * 3u;
        i = uint3(ix[0], ix[1], ix[2]);
    }
    if (max(i.x, max(i.y, i.z)) >= g.vertexCount)
    {
        return float4(1.0);
    }
    const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    return (float4(g.colors[i.x]) * w.x + float4(g.colors[i.y]) * w.y + float4(g.colors[i.z]) * w.z) / 255.0;
}

/// A candidate's vertex alpha: the geometry's for faces that take their vertex colours, else 1.
inline float candidateVertexAlpha(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                                  const device RTFaceRecord& face, uint geometry, uint primitive, float2 bary)
{
    return (face.flags & RT_FACE_VERTEX_COLOUR) != 0 ? vertexColour(scene, inst, geometry, primitive, bary).a : 1.0;
}

/// The base colour's alpha at a candidate: texture times factor, through the base transform, at level lod.
inline float baseAlpha(constant RTSceneArgs& scene, const device RTFaceRecord& face, uint slot, float2 uv, float lod)
{
    return sampleTexture(scene, slot, transformUV(face, RT_ROLE_BASE, uv), lod).a * face.baseColor.a;
}

/// The hit's base colour, linear, unlit. PBR: srgb_to_linear(tex.rgb) * factor (pbropaqueF.glsl); legacy:
/// srgb_to_linear(tex.rgb * colour) (softenLightF.glsl's conversion of the G-buffer's diffuse). A texture whose
/// format decodes sRGB in the hardware is linear already.
inline float3 flatBaseColour(constant RTSceneArgs& scene, const device RTInstanceRecord& inst,
                             const device RTFaceRecord& face, uint number, float2 uv, float footprint)
{
    const uint slot = textureSlot(scene, face.texBase, RT_STANDIN_WHITE);
    const float lod = textureLevel(scene, inst, face, RT_ROLE_BASE, slot, number, footprint, float3(0.0));
    const float3 tex = sampleTexture(scene, slot, transformUV(face, RT_ROLE_BASE, uv), lod).rgb;
    const bool decoded = (scene.textureInfo[slot] & RT_TEX_SRGB_FORMAT) != 0;
    if ((face.flags & RT_FACE_PBR) != 0)
    {
        return (decoded ? tex : srgbToLinear(tex)) * face.baseColor.rgb;
    }
    return decoded ? tex * srgbToLinear(face.baseColor.rgb) : srgbToLinear(tex * face.baseColor.rgb);
}

/// The closest hit as the shade stage reads it.
inline RTHit makeHit(constant RTSceneArgs& scene, thread const Result& res, thread const Payload& payload)
{
    RTHit h;
    h.candidates = payload.candidates;
    h.flags = payload.capped != 0 ? uint(RT_HIT_CAPPED) : 0u;
    if (res.type != intersection_type::triangle)
    {
        h.distance = 0.0;
        h.instance = RT_HIT_MISS;
        h.geometry = 0;
        h.primitive = 0;
        h.footprint = 0.0;
        h.spare = 0;
        h.uv = float2(0.0);
        h.face = 0;
        h.number = 0;
        h.bary = float2(0.0);
        h.direction = 0;
        h.axis = 0;
        return h;
    }
    const device RTTriangle& tri = *(const device RTTriangle*)res.primitive_data;
    const device RTInstanceRecord& inst = instanceOf(scene, res.instance_id);
    const device RTFaceRecord& face = faceOf(scene, inst, tri.face);
    h.distance = res.distance;
    h.instance = res.instance_id;
    h.geometry = res.geometry_id;
    h.primitive = res.primitive_id;
    h.footprint = payload.coneWidth + payload.coneSpread * res.distance;
    h.spare = 0;
    h.uv = interpolateUV(tri, res.triangle_barycentric_coord);
    h.face = tri.face;
    h.number = tri.number;
    h.bary = res.triangle_barycentric_coord;
    h.direction = 0;
    h.axis = 0;
    h.flags |= res.triangle_front_facing ? uint(RT_HIT_FRONT) : 0u;
    h.flags |= (inst.flags & RT_INST_RIGGED) != 0 ? uint(RT_HIT_RIGGED) : 0u;
    // terrain answers where its record is a shaded ground's (detail textures or terrain materials); a blocker record
    // (shading left out, terrain materials left out or mixed by a paint map) and other faces marked so give no answer
    const bool ground = (face.flags & RT_FACE_TERRAIN) != 0;
    const bool blocks = ((inst.flags & RT_INST_TERRAIN) != 0 && !ground) || (face.flags & RT_FACE_NO_ANSWER) != 0;
    h.flags |= blocks ? uint(RT_HIT_NO_ANSWER) : 0u;
    h.flags |= (face.flags & RT_FACE_FORWARD) != 0 ? uint(RT_HIT_FORWARD) : 0u;
    return h;
}

/// makeHit with the ray's direction (scene space) kept for the shade stage, which needs it at hits and misses alike.
inline RTHit makeHit(constant RTSceneArgs& scene, thread const Result& res, thread const Payload& payload,
                     float3 direction)
{
    RTHit h = makeHit(scene, res, payload);
    h.direction = octEncode(direction);
    return h;
}

/// The hit's footprint across its surface for the shade stage's texture levels: `footprint` the major axis, `spare`
/// the minor (metres, float bits), `axis` the major one's direction. From the pixel's differentials where the ray
/// carries them (the neighbouring rays met with the hit triangle's plane: the longer step is the major axis), else
/// the cone over the slant (the major axis along the ray's direction across the plane); a rough ray's lobe widens
/// both axes by distance x lobe. `direction` is the ray's, scene space.
inline void setFootprint(constant RTSceneArgs& scene, thread RTHit& h, thread const Payload& payload, float3 direction)
{
    if (h.instance == RT_HIT_MISS)
    {
        return;
    }
    const device RTInstanceRecord& inst = instanceOf(scene, h.instance);
    const float widen = payload.lobe * h.distance;
    float3 p0;
    float3 e1;
    float3 e2;
    const float3 n = sceneTriangle(scene, inst, h.geometry, h.primitive, p0, e1, e2) ? cross(e1, e2) : float3(0.0);
    float major = 0.0;
    float minor = 0.0;
    float3 axis = float3(0.0);
    bool done = false;
    if (dot(n, n) > 0.0 && (any(payload.stepX != 0.0) || any(payload.stepY != 0.0)))
    {
        float3 sx;
        float3 sy;
        if (planeSteps(direction * h.distance, n, direction + payload.stepX, direction + payload.stepY,
                       payload.originStepX, payload.originStepY, sx, sy))
        {
            const float a = length(sx);
            const float b = length(sy);
            major = min(max(a, b) + widen, 1e6);
            minor = min(min(a, b) + widen, 1e6);
            axis = a >= b ? sx : sy;
            done = isfinite(major) && isfinite(minor);
        }
    }
    if (!done)
    {
        const float width = payload.coneWidth + payload.coneSpread * h.distance + widen;
        const float lengths = sqrt(dot(n, n));
        const float c = lengths > 0.0 ? abs(dot(n, direction)) / lengths : 1.0;
        major = isfinite(c) ? width / max(c, 1.0 / 64.0) : width;
        minor = width;
        axis = lengths > 0.0 ? direction - n * (dot(n, direction) / (lengths * lengths)) : float3(0.0);
    }
    h.footprint = major;
    h.spare = as_type<uint>(minor);
    h.axis = dot(axis, axis) > 0.0 && all(isfinite(axis)) ? octEncode(axis) : 0u;
}

/// Debug colours: linear, drawn over the lit frame.
inline float4 kindColour(uint kind)
{
    const float3 colours[5] = { float3(0.8, 0.8, 0.8), float3(0.2, 0.5, 0.95), float3(0.95, 0.6, 0.1),
                                float3(0.9, 0.2, 0.8), float3(0.45, 0.3, 0.15) };
    return float4(colours[min(kind, 4u)], 1.0);
}

inline float4 heat(float x)
{
    x = saturate(x);
    return float4(saturate(float3(x * 2.0, x < 0.5 ? x * 2.0 : 2.0 - x * 2.0, 1.0 - x * 2.0)), 1.0);
}
} // namespace luminous_rt

#endif // LUMINOUS_RT_UTIL_H

// Ray-traced reflections: the kernels around the trace, and the debug view's draw.
//
// - luminous_rt_clear: at the start of every traced frame, over the whole frame: the result to no answer, the
//   pixel information to none, the debug view to black, the counters to zero, and with water rays the water's result
//   to "no water ray here" (a new texture holds old memory).
// - luminous_rt_classify: over the core, the pixels that send rays: PBR, roughness up to the limit, reflection
//   weight from 1/255; legacy pixels whose mirror term weighs as much (rtlegacy.h), at the legacy roughness or as
//   mirrors inside the mirror probe's volume. The curvature guard raises a small curved surface's roughness by its
//   normals' spread first. Each gets one entry with its share (the fade toward the limit times the strength), its ray
//   count by roughness band (1, 2 or 4), its guarded roughness, whether it is metal and whether it is legacy.
// - luminous_rt_classify_water: over the core, the pixels whose view ray meets the water plane within the reach and
//   where the water is drawn, or where land hides the plane within the ripples' reach of drawn water: one entry each
//   for one mirror ray about the flat plane (rtwater.h).
// - luminous_rt_shade: per ray, the hit lit as the raster lights it (rthit.h), with a shadow ray toward the sun and
//   up to LuminousRTBounces rays on from PBR hits no rougher than LuminousRTBounceRoughLimit, probes after the last;
//   the water plane met from above lit as the water program lights a flat surface (rtwaterhit.h), with its bounce;
//   no answer for a miss, terrain, the water plane met from below or not shaded, a ray the candidate cap ended, a hit
//   beyond the haze distance and what is not shadeable yet. A water entry's ray starts at the plane's point.
//   A rough pixel's ray without an answer takes the probes in its own direction. Each ray is clamped.
// - luminous_rt_resolve: per entry, its rays' answers into the result: rgb the radiance times the share, a the
//   share. A pixel none of whose rays was traced to an answer keeps 0, which the lighting reads as the
//   untraced reflection. The rays' first hits' glow, by the share and the pixel's reflection weight, goes into the
//   glow texture, which the glow extract adds to the frame's glow mask. A water entry's answer goes to the water's
//   result alone, with how far along its ray it met what it shows in place of the share. With the bounce filter, a
//   one-ray entry's bounce part and its guides go to the filter's targets.
// - luminous_rt_bounce_filter: per entry, after the frame's last resolve: the part of a one-ray entry's answer that
//   came through its first hit's own bounce ray is replaced by its mean over the neighbouring entries whose first hits
//   lie on the same surface, within the blur that bounce's lobe gives there (RTFrameConstants::bounceFilter).
// - luminous_rt_debug: over the core, the views drawn from the pass's own data (pixels with rays, no-answer reasons).
// - luminous_rt_view_fs: draws the debug view over the lit frame.

#include <metal_stdlib>
#include <metal_raytracing>
#include "rtshared.h"
#include "rtutil.h"
#include "rthit.h"
#include "rtlegacy.h"
#include "rtwater.h"
#include "rtwaterhit.h"
#include "luminous/common/fullscreen.h"

using namespace metal;
using namespace luminous_rt;

namespace luminous_rt
{
/// The split-sum table's fit (the specular weight's scale and bias at a view angle and roughness), close enough
/// to decide which pixels' reflection weighs too little to trace.
inline float2 envBRDF(float nv, float roughness)
{
    const float4 c0 = float4(-1.0, -0.0275, -0.572, 0.022);
    const float4 c1 = float4(1.0, 0.0425, 1.04, -0.04);
    const float4 r = roughness * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    return float2(-1.04, 1.04) * a004 + r.zw;
}

/// The weight the lighting gives a PBR pixel's reflection: (F0 x A + B) x occlusion at its own roughness, its largest
/// channel. `o` is the ORM target's occlusion, roughness and metalness.
inline float pbrReflectionWeight(float3 eye_pos, float3 n_eye, float3 o, float3 base)
{
    const float3 f0 = mix(float3(0.04), base, o.b);
    const float nv = clamp(abs(dot(n_eye, -normalize(eye_pos))), 0.001, 1.0);
    const float2 ab = envBRDF(nv, o.g);
    const float3 weight = (f0 * ab.x + ab.y) * o.r;
    return max(weight.r, max(weight.g, weight.b));
}

inline float4 reasonColour(uint reason)
{
    const float3 colours[8] = { float3(0.0, 1.0, 0.0), float3(0.0, 0.0, 0.0), float3(0.45, 0.3, 0.15),
                                float3(0.1, 0.3, 1.0), float3(1.0, 0.0, 1.0), float3(1.0, 0.0, 0.0),
                                float3(0.7, 0.7, 0.8), float3(1.0, 1.0, 0.0) };
    return float4(colours[min(reason, 7u)], 1.0);
}

constant uint kMaxBounces = 3;

/// Why a hit gives no traced answer, before its shading: RT_REASON_ANSWERED when it may be shaded.
inline uint hitReason(thread const RTHit& hit)
{
    if ((hit.flags & RT_HIT_DIAL) != 0)
    {
        return RT_REASON_DIAL;
    }
    if (hit.instance == RT_HIT_MISS)
    {
        return (hit.flags & (RT_HIT_NO_ANSWER | RT_HIT_WATER)) != 0 ? uint(RT_REASON_WATER) : uint(RT_REASON_MISS);
    }
    if ((hit.flags & RT_HIT_CAPPED) != 0)
    {
        return RT_REASON_CAPPED;
    }
    if ((hit.flags & RT_HIT_NO_ANSWER) != 0)
    {
        return RT_REASON_TERRAIN;
    }
    return RT_REASON_ANSWERED;
}

/// One level of a ray's path: a shaded hit.
struct PathLevel
{
    float3 direct;
    float3 weight;
    float3 probe;
    float3 lamps;
    float finalScale;
    float share;
    float path;          ///< metres from the camera to this hit along the path
    float3 directionEye; ///< the ray that reached this hit, eye space
    float glow;          ///< the hit face's glow
    bool water;          ///< the water plane: its colour is clamped to 0-1 as the water program's
};

/// The sky's haze over `path` metres seen along `direction_eye` (calcAtmosphericVars' atten and
/// additive with the frame's folded terms; hazeF.glsl's colour and alpha): x the factor the light keeps (atten.r),
/// rgb of y the linear light the haze adds. No haze where the frame's terms are 0.
struct Haze
{
    float keep;
    float3 add;
};

inline Haze hazeAlong(constant RTFrameConstants& k, float3 direction_eye, float path)
{
    Haze h;
    h.keep = 1.0;
    h.add = float3(0.0);
    if (!(path > 0.0) || !any(k.hazeExtinction.xyz > 0.0))
    {
        return h;
    }
    float3 rel_pos = direction_eye * path;
    const float max_y = k.hazeExtinction.w;
    if (abs(rel_pos.y) > max_y)
    {
        rel_pos *= max_y / rel_pos.y;
    }
    const float len = length(rel_pos);
    const float3 rel_norm = len > 0.0 ? rel_pos / len : float3(0.0);
    const float3 atten = exp(-k.hazeExtinction.xyz * len);
    // the sun's glow: dot with lightnorm as the haze pass has it, damped by the angle to the light
    const float3 light_eye = eyeVector(k, k.sunDirection.xyz);
    float glow = dot(rel_norm, k.hazeLightNorm.xyz) * max(0.0, dot(light_eye, rel_norm));
    glow = max(1.0 - glow, 0.001) * k.hazeGlow.w;
    glow = clamp(pow(max(glow, 1e-30), k.hazeLightNorm.w), -100000.0, 100000.0);
    float3 additive = (k.hazeBase.xyz + k.hazeGlow.xyz * glow) * (1.0 - atten);
    additive = min(additive, float3(10.0));
    h.keep = atten.r;
    h.add = srgbToLinear(additive * 2.0) * k.hazeBase.w;
    return h;
}

/// The curvature guard's spread at q (radians, geometric normals only: normal maps cannot raise it): per axis, the
/// smallest angle between the depth's normals at neighbouring pixels along the five pixels from q - 2 to q + 2 that
/// lie on q's surface, then the larger of the two axes; 0 where q has no normal. A curved surface turns the normal
/// from every pixel to the next; the crease between two flat faces of a faceted mesh turns it across one or two
/// pixels only (the depth's normal there takes in both faces) and not at all beside them, so a large faceted mirror's
/// edges are not roughened into lines that fade to the probes.
inline float curvatureSpread(constant RTFrameConstants& k, depth2d<float, access::read> depth, int2 q)
{
    const DepthSurface s = depthSurface(k, depth, q);
    const float3 n0 = depthNormal(s);
    if (!any(n0 != 0.0))
    {
        return 0.0;
    }
    float spread = 0.0;
    for (uint axis = 0; axis < 2; ++axis)
    {
        const int2 o = axis == 0 ? int2(1, 0) : int2(0, 1);
        // the normals at q - 2o .. q + 2o, each where the surface goes on from the one nearer q; 0 where it does not
        float3 n[5] = { float3(0.0), float3(0.0), n0, float3(0.0), float3(0.0) };
        for (int side = -1; side <= 1; side += 2)
        {
            const uint toward = axis * 2 + (side > 0 ? 0u : 1u); // DepthSurface::same: +x, -x, +y, -y
            if (!s.same[toward])
            {
                continue;
            }
            const DepthSurface s1 = depthSurface(k, depth, q + side * o);
            n[2 + side] = depthNormal(s1);
            if (s1.same[toward] && any(n[2 + side] != 0.0))
            {
                n[2 + 2 * side] = depthNormal(depthSurface(k, depth, q + 2 * side * o));
            }
        }
        float turn = -1.0; // -1: no two neighbouring normals on this axis
        for (uint j = 0; j < 4; ++j)
        {
            if (any(n[j] != 0.0) && any(n[j + 1] != 0.0))
            {
                const float a = acos(clamp(dot(n[j], n[j + 1]), -1.0, 1.0));
                turn = turn < 0.0 ? a : min(turn, a);
            }
        }
        spread = max(spread, turn);
    }
    return spread;
}

/// The luminance weights the clamps and the filter use.
constant float3 kLuminance = float3(0.2126, 0.7152, 0.0722);

/// A unit vector as unorm12 x 2 of its octahedral map (x low), in bits 0-23.
inline uint octEncode12(float3 v)
{
    v /= max(abs(v.x) + abs(v.y) + abs(v.z), 1e-20);
    const float2 e = v.z >= 0.0 ? v.xy : (1.0 - abs(v.yx)) * select(float2(-1.0), float2(1.0), v.xy >= 0.0);
    const uint2 q = uint2(round(saturate(e * 0.5 + 0.5) * 4095.0));
    return q.x | (q.y << 12);
}

inline float3 octDecode12(uint bits)
{
    const float2 e = float2(float(bits & 0xFFFu), float((bits >> 12) & 0xFFFu)) * (2.0 / 4095.0) - 1.0;
    float3 v = float3(e, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0)
    {
        v.xy = (1.0 - abs(v.yx)) * select(float2(-1.0), float2(1.0), v.xy >= 0.0);
    }
    return normalize(v);
}

/// The bounce filter: what it reads at one pixel and how far it reaches.
constant uint kFilterTaps = 24;          ///< taps on the reach's ellipse besides the pixel itself
constant float kFilterMaxAxis = 32.0;    ///< pixels: the longest each axis of the ellipse may be
constant float kFilterMinFactor = 1e-3;  ///< first hits whose reflection weight is smaller are left as they are
constant float kFilterNormal = 0.95;     ///< least cosine between two first hits' normals (one surface)
constant float kFilterPlane = 0.004;     ///< metres a neighbour's first hit may lie off the pixel's first hit's plane,
constant float kFilterPlaneMetres = 0.005; ///< per metre of that hit's distance from its origin, plus this

/// One neighbour's first hit for the bounce filter: its bounce part over its factor, the hit's eye-space point, the
/// blur its bounce's lobe gives there and its interpolated normal. `ok` only at a pixel with an entry this frame whose one ray's
/// first hit sent a bounce ray through a lobe (a mirror-like hit has no blur and is no neighbour).
struct BounceTap
{
    float3 part;
    float3 point;
    float3 normal;
    float blur;
    bool ok;
};

inline BounceTap bounceTap(constant RTFrameConstants& k, depth2d<float, access::read> depth,
                           texture2d<uint, access::read> info, texture2d<float, access::read> bounce,
                           texture2d<float, access::read> bounce_hit, texture2d<uint, access::read> bounce_surface,
                           int2 q)
{
    BounceTap t;
    t.ok = false;
    if (q.x < 0 || q.y < 0 || q.x >= int(k.frameWidth) || q.y >= int(k.frameHeight))
    {
        return t;
    }
    const uint2 c = uint2(q);
    if ((info.read(c).r & RT_PIXEL_ENTRY) == 0u)
    {
        return t;
    }
    const float4 b = bounce.read(c);
    if (!(b.a > 0.0))
    {
        return t;
    }
    const float4 h = bounce_hit.read(c);
    if (!(h.w > 0.0))
    {
        return t;
    }
    t.part = b.rgb;
    t.point = eyePosition(k, texCoord(c, k), depth.read(c)) + h.xyz;
    t.normal = octDecode12(bounce_surface.read(c).r);
    t.blur = h.w;
    t.ok = all(isfinite(t.point)) && all(isfinite(t.part));
    return t;
}

/// Whether neighbour t's first hit lies on the surface of the first hit at `point` with normal n: within `tolerance`
/// metres of its plane and turned alike.
inline bool sameHitSurface(thread const BounceTap& t, float3 point, float3 n, float tolerance)
{
    return abs(dot(n, t.point - point)) <= tolerance && dot(n, t.normal) >= kFilterNormal;
}
} // namespace luminous_rt

/// The batch's count is the culprit buffer's length in words here (2 x the instances), cleared with the rest.
kernel void luminous_rt_clear(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                              device uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                              device uint* culprits [[buffer(RT_SLOT_CULPRITS)]],
                              texture2d<float, access::write> result [[texture(RT_TEXTURE_RESULT)]],
                              texture2d<uint, access::write> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                              texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                              texture2d<float, access::write> glow [[texture(RT_TEXTURE_GLOW)]],
                              texture2d<float, access::write> water [[texture(RT_TEXTURE_WATER)]],
                              uint2 p [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (p.x >= k.frameWidth || p.y >= k.frameHeight)
    {
        return;
    }
    const uint pixels = k.frameWidth * k.frameHeight;
    const uint word = p.y * k.frameWidth + p.x;
    if (word < d.batch.count)
    {
        culprits[word] = 0u;
    }
    if (p.x == 0 && p.y == 0)
    {
        for (uint i = 0; i < RT_COUNTER_COUNT; ++i)
        {
            counters[i] = 0u;
        }
        for (uint i = pixels; i < d.batch.count; ++i)
        {
            culprits[i] = 0u;
        }
    }
    result.write(float4(0.0), p);
    info.write(uint4(0u), p);
    glow.write(float4(0.0), p);
    if (k.waterRays != 0u && p.x < water.get_width() && p.y < water.get_height())
    {
        // no water ray left the pixel: the water program keeps the probes here, and a rippled lookup that lands here
        // keeps its own fragment's answer
        water.write(float4(0.0, 0.0, 0.0, -1.0), p);
    }
    if (k.debugView != RT_VIEW_NONE)
    {
        debug.write(float4(0.0, 0.0, 0.0, 1.0), p);
    }
}

kernel void luminous_rt_classify(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                                 device RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                                 device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                                 device const RTProbeData& probe_data [[buffer(RT_SLOT_PROBES)]],
                                 depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                                 texture2d<float, access::read> normals [[texture(RT_TEXTURE_NORMAL)]],
                                 texture2d<float, access::read> orm [[texture(RT_TEXTURE_ORM)]],
                                 texture2d<float, access::read> albedo [[texture(RT_TEXTURE_ALBEDO)]],
                                 texture2d<uint, access::read_write> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                                 texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                                 uint2 g [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (g.x >= k.coreWidth || g.y >= k.coreHeight)
    {
        return;
    }
    const uint2 p = uint2(k.coreX + g.x, k.coreY + g.y);
    const float z = depth.read(p);
    const float4 n = normals.read(p);
    if (isSky(z))
    {
        return;
    }
    const float3 eye_pos = eyePosition(k, texCoord(p, k), z);
    const float3 n_eye = decodeNormal(n.xy);
    // o: occlusion, roughness, metalness. A legacy pixel (lit by the lighting's legacy branch: neither PBR nor a sky's
    // copied colour) sends rays for its mirror term (legacyenv) when rtlegacy.h finds it weighs enough
    const bool legacy = !hasFlag(n.a, GBUFFER_FLAG_HAS_PBR);
    float3 o = float3(1.0, 1.0, 0.0);
    float legacy_weight = 0.0;
    if (legacy)
    {
        float legacy_rough = 1.0;
        if ((k.leaveOut & RT_LEAVE_LEGACY) != 0u || hasFlag(n.a, GBUFFER_FLAG_SKIP_ATMOS) ||
            hasFlag(n.a, GBUFFER_FLAG_HAS_HDRI) ||
            !legacyOrigin(k, probe_data, eye_pos, n_eye, n.z, legacy_rough, legacy_weight))
        {
            return;
        }
        o = float3(1.0, legacy_rough, 0.0);
    }
    else
    {
        o = orm.read(p).rgb;
    }
    const float roughness = o.g;
    if (roughness > k.roughLimit)
    {
        return;
    }
    // the curvature guard: small curved surfaces (jewellery) count as rougher by their normals' spread, for the
    // limit, the fade and the ray count, so that they fade to the probes rather than speckle
    const float spread = curvatureSpread(k, depth, int2(p));
    const float added = min(k.guardScale * spread, k.guardCap);
    if (k.debugView == RT_VIEW_GUARD_SPREAD)
    {
        debug.write(heat(added / max(k.guardCap, 1e-4)), p);
    }
    const float rough = roughness + added;
    if (rough > k.roughLimit)
    {
        return;
    }
    // the weight the lighting gives the reflection: PBR (F0 * A + B) * occlusion, its largest channel; legacy the
    // mirror term's share of the colour
    const float weight = legacy ? legacy_weight : pbrReflectionWeight(eye_pos, n_eye, o, albedo.read(p).rgb);
    if (weight < k.minWeight)
    {
        return;
    }
    const float span = max(k.roughLimit - k.roughFade, 1e-4);
    const float fade = rough <= k.roughFade ? 1.0 : saturate((k.roughLimit - rough) / span);
    const float share = saturate(fade * k.strength);
    const uint share16 = uint(share * 65535.0 + 0.5);
    if (share16 == 0)
    {
        return;
    }
    // rays by roughness band: 1 below rays2From, 2 below rays4From, else 4
    const uint rays = min(rough < k.rays2From ? 1u : rough < k.rays4From ? 2u : 4u, uint(RT_MAX_RAYS));
    const uint bits = info.read(p).r;
    const uint rigged = (bits & RT_PIXEL_RIGGED) != 0 ? uint(RT_ENTRY_RIGGED) : 0u;
    const uint metal = !legacy && o.b >= 0.5 ? uint(RT_ENTRY_METAL) : 0u;
    const uint kind = legacy ? uint(RT_ENTRY_LEGACY) : 0u;
    const uint rough8 = uint(saturate(rough) * 255.0 + 0.5);
    const uint at = atomic_fetch_add_explicit(&counters[RT_COUNTER_ENTRIES], 1u, memory_order_relaxed);
    RTPixelEntry entry;
    entry.pixel = packPixel(p);
    entry.packed = rays | rigged | metal | kind | (rough8 << RT_ENTRY_ROUGH_SHIFT) | (share16 << RT_ENTRY_SHARE_SHIFT);
    entries[at] = entry;
    info.write(uint4(bits | RT_PIXEL_ENTRY, 0, 0, 0), p);
    if (k.debugView == RT_VIEW_RAY_COUNT)
    {
        debug.write(rays == 1u ? float4(0.0, 1.0, 0.0, 1.0)
                    : rays == 2u ? float4(1.0, 1.0, 0.0, 1.0)
                                 : float4(1.0, 0.0, 0.0, 1.0),
                    p);
    }
    else if (k.debugView == RT_VIEW_ORIGINS)
    {
        // green PBR, blue legacy, cyan legacy as a mirror
        debug.write(!legacy ? float4(0.0, 1.0, 0.0, 1.0)
                    : roughness <= 0.0 ? float4(0.0, 1.0, 1.0, 1.0)
                                       : float4(0.0, 0.0, 1.0, 1.0),
                    p);
    }
}

/// The batch is unused. Each core pixel whose view ray meets the water plane within the reach sends one ray from the
/// plane where the water is drawn there, or where land hides the plane but drawn water within the ripples' reach
/// (8 directions at the reach and at half of it) may read the pixel through its rippled lookup.
kernel void luminous_rt_classify_water(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                                       device RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                                       device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                                       depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                                       texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                                       uint2 g [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (k.waterRays == 0u || g.x >= k.coreWidth || g.y >= k.coreHeight)
    {
        return;
    }
    const uint2 p = uint2(k.coreX + g.x, k.coreY + g.y);
    float3 point;
    float t = 0.0;
    if (!waterPoint(k, p, point, t) || t > k.reach)
    {
        return;
    }
    const int2 q = int2(p);
    bool send = waterSeen(k, depth, q);
    if (!send)
    {
        const float2 reach = rippleReach(k, t);
        const float2 taps[8] = { float2(1.0, 0.0), float2(-1.0, 0.0), float2(0.0, 1.0), float2(0.0, -1.0),
                                 float2(1.0, 1.0), float2(-1.0, 1.0), float2(1.0, -1.0), float2(-1.0, -1.0) };
        for (uint j = 0; j < 16u && !send; ++j)
        {
            const int2 tap = q + int2(round(taps[j & 7u] * reach * (j < 8u ? 1.0 : 0.5)));
            send = any(tap != q) && waterSeen(k, depth, tap);
        }
    }
    if (!send)
    {
        return;
    }
    const uint share16 = uint(saturate(k.strength) * 65535.0 + 0.5);
    if (share16 == 0)
    {
        return;
    }
    const uint at = atomic_fetch_add_explicit(&counters[RT_COUNTER_ENTRIES], 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&counters[RT_COUNTER_WATER_ENTRIES], 1u, memory_order_relaxed);
    RTPixelEntry entry;
    entry.pixel = packPixel(p);
    entry.packed = 1u | uint(RT_ENTRY_WATER) | (share16 << RT_ENTRY_SHARE_SHIFT);
    entries[at] = entry;
    if (k.debugView == RT_VIEW_ORIGINS)
    {
        debug.write(float4(1.0, 1.0, 0.0, 1.0), p);
    }
}

kernel void luminous_rt_shade(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                              constant RTSceneArgs& scene [[buffer(RT_SLOT_SCENE)]],
                              instance_acceleration_structure accel [[buffer(RT_SLOT_ACCEL)]],
                              FunctionTable functions [[buffer(RT_SLOT_FUNCTIONS)]],
                              device const RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                              device const RTHit* hits [[buffer(RT_SLOT_HITS)]],
                              device RTRayResult* results [[buffer(RT_SLOT_RESULTS)]],
                              device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                              device const RTLight* lights [[buffer(RT_SLOT_LIGHTS)]],
                              device const uint* light_grid [[buffer(RT_SLOT_LIGHT_GRID)]],
                              device const RTProjector* projectors [[buffer(RT_SLOT_PROJECTORS)]],
                              device const RTProbeData& probe_data [[buffer(RT_SLOT_PROBES)]],
                              depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                              texture2d<float, access::read> orm [[texture(RT_TEXTURE_ORM)]],
                              texturecube_array<float> probe_maps [[texture(RT_TEXTURE_PROBES)]],
                              texturecube_array<float> irradiance_maps [[texture(RT_TEXTURE_IRRADIANCE)]],
                              texture2d<float> brdf [[texture(RT_TEXTURE_BRDF)]],
                              texture2d<float> light_func [[texture(RT_TEXTURE_LIGHT_FUNC)]],
                              uint tid [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (tid >= d.batch.count)
    {
        return;
    }
    const RTPixelEntry entry = entries[d.batch.first + tid];
    const uint2 p = unpackPixel(entry.pixel);
    const uint rays = clamp(entry.packed & RT_ENTRY_RAYS, 1u, uint(RT_MAX_RAYS));
    // a water entry's ray leaves the water plane under the pixel: the plane's point is its origin, where the water pass
    // draws the pixel and so where the haze pass hazes it (the water writes its depth)
    const bool water_entry = (entry.packed & RT_ENTRY_WATER) != 0u;
    float3 water_point = float3(0.0);
    float water_t = 0.0;
    const bool on_water = water_entry && waterPoint(k, p, water_point, water_t);
    const float3 origin_eye = on_water ? eyePoint(k, water_point) : eyePosition(k, texCoord(p, k), depth.read(p));
    const float3 origin_scene = toScene(k, origin_eye);
    const float origin_distance = length(origin_eye);
    // the origin pixel's view direction: a hit `path` metres from the camera along its path is seen at view_dir x path
    const float3 view_dir = origin_eye / max(origin_distance, 1e-6);
    // the per-ray clamp by the roughness the curvature guard gave the pixel
    const float guarded = float((entry.packed >> RT_ENTRY_ROUGH_SHIFT) & 0xFFu) / 255.0;
    // a legacy pixel's mirror term has no roughness in the ORM target: the entry's is its own
    const float rough = water_entry ? 0.0 : (entry.packed & RT_ENTRY_LEGACY) != 0u ? guarded : orm.read(p).g;
    const float spread = pixelSpread(k, p);
    const float limit = mix(k.clampMax, k.clampRough, saturate(guarded / max(k.roughLimit, 1e-4)));
    const float alpha_step = alphaSortStep(k);
    const float alpha_step_back = alphaSortStepReversed(k);
    const uint bounces = min(k.bounces, kMaxBounces);
    HitTextures t;
    t.probes = probe_maps;
    t.irradiance = irradiance_maps;
    t.brdf = brdf;
    t.lightFunc = light_func;
    const HitLightTable lamp_table = hitLightTable(light_grid, lights, projectors);

    for (uint i = 0; i < rays; ++i)
    {
        const uint slot = tid * RT_MAX_RAYS + i;
        RTHit hit = hits[slot];
        RTRayResult r;
        r.radiance = half4(0.0h);
        r.debug = hit.candidates;
        r.reason = RT_REASON_ANSWERED;
        r.bounce = half4(0.0h);
        r.hit = half4(0.0h);
        r.surface = 0u;
        r.surfacePad = 0u;
        float3 dir = hit.direction != 0u ? octDecode(hit.direction) : float3(0.0);
        const float3 first_dir = dir;
        float path = origin_distance;
        float3 ray_start = origin_scene; // where the current ray left from, scene space
        PathLevel levels[kMaxBounces + 1];
        uint n = 0;
        // the bounce filter's split of a one-ray entry's answer: the first hit's point and normal, and the blur its
        // bounce's lobe gives there
        const bool split = k.bounceFilter != 0u && rays == 1u && !water_entry;
        float3 first_point = float3(0.0);
        float3 first_normal = float3(0.0);
        float first_rough = 0.0;
        float first_blur = 0.0;
        bool first_bounced = false;
        for (uint b = 0; b <= bounces; ++b)
        {
            uint why = hitReason(hit);
            HitPoint g;
            g.ok = false;
            HitLight light;
            // the water plane met from above: lit as the water program lights a flat surface there
            const bool water_hit = why == RT_REASON_WATER && (hit.flags & RT_HIT_WATER) != 0u;
            if (water_hit)
            {
                path += hit.distance;
                if (path > k.hazeLimit)
                {
                    why = RT_REASON_HAZE;
                }
                else if (!any(dir != 0.0))
                {
                    why = RT_REASON_NOT_SHADEABLE;
                }
                else
                {
                    float3 P = ray_start + dir * hit.distance;
                    P.z = k.waterHeight;
                    light = shadeWaterHit(k, scene, accel, functions, counters, probe_data, t, P, ray_start, dir,
                                          view_dir * path, wholePixel(k, entry.pixel), i);
                    g.P = P;
                    g.Ng = float3(0.0, 0.0, 1.0);
                    g.N = g.Ng;
                    g.T = float4(0.0);
                    g.front = 1.0;
                    g.colour = float4(1.0);
                    g.ok = true;
                    why = light.answered ? uint(RT_REASON_ANSWERED) : light.reason;
                }
            }
            const device RTInstanceRecord& inst =
                instanceOf(scene, why == RT_REASON_ANSWERED && !water_hit ? hit.instance : 0u);
            const device RTFaceRecord& face = faceOf(scene, inst, hit.face);
            if (why == RT_REASON_ANSWERED && !water_hit)
            {
                path += hit.distance;
                if (path > k.hazeLimit)
                {
                    why = RT_REASON_HAZE;
                }
            }
            if (why == RT_REASON_ANSWERED && !water_hit && b == 0 && !any(dir != 0.0))
            {
                // a hit without its direction: from the origin pixel's surface to the hit point
                g = hitGeometry(scene, inst, hit, float3(0.0, 0.0, 1.0));
                dir = g.ok ? normalize(g.P - origin_scene) : float3(0.0);
            }
            if (why == RT_REASON_ANSWERED && !any(dir != 0.0))
            {
                why = RT_REASON_NOT_SHADEABLE;
            }
            if (why == RT_REASON_ANSWERED && !water_hit)
            {
                g = hitGeometry(scene, inst, hit, dir);
                if (!g.ok)
                {
                    why = RT_REASON_NOT_SHADEABLE;
                }
                else if ((inst.flags & RT_INST_TERRAIN) != 0u && length(eyePoint(k, g.P)) > k.reach)
                {
                    // the captured scene ends at the reach: ground beyond it would show where the picture has things
                    // that were not captured
                    why = RT_REASON_TERRAIN;
                }
                else
                {
                    light = shadeHit(k, scene, accel, functions, counters, probe_data, lamp_table, t, inst, face, hit,
                                     g, dir, view_dir * path, wholePixel(k, entry.pixel), i);
                    why = light.answered ? uint(RT_REASON_ANSWERED) : light.reason;
                }
            }
            if (why != RT_REASON_ANSWERED)
            {
                if (b == 0)
                {
                    r.reason = why;
                }
                break;
            }
            levels[n].direct = light.direct;
            levels[n].weight = light.weight;
            levels[n].probe = light.probe;
            levels[n].lamps = light.lamps;
            levels[n].finalScale = light.finalScale;
            levels[n].share = light.share;
            levels[n].path = path;
            levels[n].directionEye = eyeVector(k, dir);
            levels[n].glow = light.glow;
            levels[n].water = water_hit;
            ++n;
            if (n == 1u)
            {
                first_point = g.P;
                // the interpolated normal shows how the surface curves, which the bounce's direction follows
                first_normal = dot(g.N, g.Ng) < 0.0 ? -g.N : g.N;
                first_rough = light.rough;
            }
            if (!light.bounce || b >= bounces)
            {
                break;
            }
            // one ray on from the hit
            // the mirror direction below mirrorBelow, else one GGX sample of the bounce's own layer of the sequence
            const float3 bounce_dir = bounceSample(k, wholePixel(k, entry.pixel), i, rays, b + 1, -dir, light.N, g.Ng, light.rough);
            float bias = k.startBias + k.startBiasPerMetre * length(eyePoint(k, g.P));
            if ((hit.flags & RT_HIT_RIGGED) != 0)
            {
                bias += k.riggedStart;
            }
            const float3 start = g.P + g.Ng * bias;
            float t_max = FLT_MAX;
            bool water = false;
            if (k.hasWater > 0.5 && abs(bounce_dir.z) > 1e-6)
            {
                const float tw = (k.waterHeight - start.z) / bounce_dir.z;
                if (tw > 0.0)
                {
                    t_max = tw;
                    water = true;
                }
            }
            Payload payload = {};
            payload.pixel = wholePixel(k, entry.pixel);
            payload.ray = i;
            payload.frameKey = scene.frameKey;
            // the cone starts as wide as the beam that met the hit: its footprint's minor axis (the major one is
            // that width over the slant)
            const float beam = as_type<float>(hit.spare);
            payload.coneWidth = beam > 0.0 && isfinite(beam) ? beam : hit.footprint;
            payload.coneSpread = spread;
            payload.kind = RT_RAY_REFLECT;
            payload.transmit = 1.0;
            payload.alphaStep = alpha_step;
            payload.alphaStepBack = alpha_step_back;
            // the cone goes on through a flat reflection; a rough bounce widens it by its lobe
            payload.lobe = reflectionLobe(k, light.rough);
            payload.anisotropy = k.anisotropy;
            const Result res = trace(ray(start, bounce_dir, 0.0, t_max), accel, k.rayMaskReflection, functions, payload);
            atomic_fetch_add_explicit(&counters[RT_COUNTER_BOUNCE_RAYS], 1u, memory_order_relaxed);
            hit = makeHit(scene, res, payload, bounce_dir);
            setFootprint(scene, hit, payload, bounce_dir);
            if (hit.instance == RT_HIT_MISS && water)
            {
                waterEnd(k, hit, payload, start, bounce_dir, t_max);
            }
            if (b == 0u)
            {
                // the first hit's bounce: what it meets blurs by its length times the lobe; a ray that meets nothing
                // reflects what lies far off, the haze distance standing in for its length
                const bool met = hit.instance != RT_HIT_MISS || (hit.flags & RT_HIT_WATER) != 0u;
                first_blur = (met ? hit.distance : k.hazeLimit) * payload.lobe;
                first_bounced = true;
            }
            dir = bounce_dir;
            ray_start = start;
        }
        r.debug |= min(n > 0 ? n - 1 : 0u, 255u) << 24;

        float3 colour = float3(0.0);
        float3 probe_only = float3(0.0); // with `split`: the same path with the first hit's gloss its probe
        float answer = 0.0;
        float glow = 0.0;
        if (n > 0)
        {
            // from the last hit back: each hit's gloss is the next hit's light by its share, probes for the rest.
            // Each hit gets the haze of its whole path from the camera, as the haze pass gives a drawn pixel at that
            // distance (the path's length along its last ray's direction); the haze the pass then gives the pixel
            // before it on the path (the origin pixel: its own distance and view) is taken off first, so the light
            // carried back holds the whole path's haze once.
            // A hit's light already holds its own lighting's final scale (1.1 under a classic sky), as a drawn pixel
            // does; the pixel that receives it as reflected light multiplies its whole colour by its own final scale
            // again (the origin pixel in the lighting pass, a bounce's hit here), so the light handed on is divided by
            // the receiver's scale: the reflection then shows the hit as it is drawn. Probe light is not divided: the
            // raster's own probes reach a drawn pixel the same way.
            const Haze origin_haze = hazeAlong(k, normalize(origin_eye), origin_distance);
            // the first hit's glow, dimmed by the haze between it and the origin pixel
            glow = saturate(levels[0].glow * hazeAlong(k, levels[0].directionEye, levels[0].path).keep /
                            max(origin_haze.keep, 1e-4));
            for (int j = int(n) - 1; j >= 0; --j)
            {
                const PathLevel L = levels[j];
                const float3 gloss = j < int(n) - 1 ? colour / L.finalScale * L.share + L.probe * (1.0 - L.share)
                                                    : L.probe;
                colour = clampHDRRange((L.direct + L.weight * gloss) * L.finalScale) + L.lamps;
                const bool split_here = split && j == 0;
                if (split_here)
                {
                    probe_only = clampHDRRange((L.direct + L.weight * L.probe) * L.finalScale) + L.lamps;
                }
                if (L.water)
                {
                    colour = min(colour, float3(1.0)); // the water program clamps its colour to 0-1
                    if (split_here)
                    {
                        probe_only = min(probe_only, float3(1.0));
                    }
                }
                if (k.shadeTerm != 0u)
                {
                    continue; // a test view of one term: without haze
                }
                const Haze here = hazeAlong(k, L.directionEye, L.path);
                const Haze before = j > 0 ? hazeAlong(k, levels[j - 1].directionEye, levels[j - 1].path) : origin_haze;
                colour = max((colour * here.keep + here.add - before.add) / max(before.keep, 1e-4), float3(0.0));
                if (split_here)
                {
                    probe_only = max((probe_only * here.keep + here.add - before.add) / max(before.keep, 1e-4),
                                     float3(0.0));
                }
            }
            // the origin pixel's lighting pass scales its colour, the traced light included, by 1.1 under a classic sky;
            // the water program applies no such scale
            if (!water_entry)
            {
                colour /= k.classicMode > 0u ? 1.1 : 1.0;
                probe_only /= k.classicMode > 0u ? 1.1 : 1.0;
            }
            answer = 1.0;
        }
        else if (rays > 1 && any(first_dir != 0.0))
        {
            // a rough pixel: the probes in this ray's own direction, from the origin pixel, at its level
            const ProbeSet s = preProbeSample(k, probe_data, origin_eye, bucketStart(probe_data, origin_eye));
            colour = sampleProbeSet(k, probe_data, t, s, origin_eye, normalize(eyeVector(k, first_dir)),
                                    rough * k.maxProbeLod, false, float3(0.0));
            answer = 0.5;
        }
        if (answer > 0.0)
        {
            const float lum = dot(colour, float3(0.2126, 0.7152, 0.0722));
            if (lum > limit && lum > 0.0)
            {
                colour *= limit / lum;
            }
            if (all(isfinite(colour)))
            {
                r.radiance = half4(half3(clamp(colour, float3(0.0), float3(65000.0))), half(answer));
                if (water_entry && n > 0)
                {
                    // how far along the ray it met what it shows: the water program finds where the rippled ray's
                    // point that far lands in the flat plane's mirror image
                    r.hit.w = half(clamp(levels[0].path - origin_distance, 1e-3, 65000.0));
                }
                if (split && first_bounced && answer > 0.75 && first_blur > 0.0)
                {
                    // the bounce part: the answer less the same path with the first hit's gloss its probe, each
                    // clamped as an answer is, over the first hit's reflection weight (so that its texture is not
                    // filtered with it); and the guides the filter compares neighbours by
                    const float probe_lum = dot(probe_only, kLuminance);
                    if (probe_lum > limit && probe_lum > 0.0)
                    {
                        probe_only *= limit / probe_lum;
                    }
                    const float factor = dot(levels[0].weight, kLuminance) * levels[0].share;
                    const float3 part = (clamp(colour, float3(0.0), float3(65000.0)) - probe_only) / factor;
                    const float3 offset = eyePoint(k, first_point) - origin_eye;
                    const float3 n_eye = eyeVector(k, first_normal);
                    if (factor >= kFilterMinFactor && all(isfinite(part)) && all(abs(part) < 65000.0) &&
                        all(isfinite(offset)) && all(abs(offset) < 65000.0) && dot(n_eye, n_eye) > 0.0)
                    {
                        r.bounce = half4(half3(part), half(factor));
                        r.hit = half4(half3(offset), half(min(first_blur, 65000.0)));
                        r.surface = octEncode12(normalize(n_eye)) | (uint(round(saturate(first_rough) * 255.0)) << 24);
                    }
                }
            }
            else
            {
                r.reason = RT_REASON_NOT_SHADEABLE;
            }
        }
        if (float(r.radiance.a) > 0.75)
        {
            r.reason |= uint(glow * 255.0 + 0.5) << 8;
        }
        results[slot] = r;
    }
}

kernel void luminous_rt_resolve(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                                device const RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                                device const RTRayResult* results [[buffer(RT_SLOT_RESULTS)]],
                                device const RTProbeData& probe_data [[buffer(RT_SLOT_PROBES)]],
                                texture2d<float, access::write> result [[texture(RT_TEXTURE_RESULT)]],
                                texture2d<uint, access::read_write> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                                texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                                depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                                texture2d<float, access::read> normals [[texture(RT_TEXTURE_NORMAL)]],
                                texture2d<float, access::read> orm [[texture(RT_TEXTURE_ORM)]],
                                texture2d<float, access::read> albedo [[texture(RT_TEXTURE_ALBEDO)]],
                                texture2d<float, access::write> glow_out [[texture(RT_TEXTURE_GLOW)]],
                                texture2d<float, access::write> water [[texture(RT_TEXTURE_WATER)]],
                                texture2d<float, access::write> bounce [[texture(RT_TEXTURE_BOUNCE)]],
                                texture2d<float, access::write> bounce_hit [[texture(RT_TEXTURE_BOUNCE_HIT)]],
                                texture2d<uint, access::write> bounce_surface [[texture(RT_TEXTURE_BOUNCE_SURFACE)]],
                                uint tid [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (tid >= d.batch.count)
    {
        return;
    }
    if ((entries[d.batch.first + tid].packed & RT_ENTRY_WATER) != 0u)
    {
        // a water entry's one ray goes to the water's result alone, (radiance x share, how far along the ray it met
        // what it shows), or 0 without an answer (the water keeps its probes there); no glow and no pixel information.
        // The share is the same for every water entry (the strength): the water program has it as a uniform
        const RTPixelEntry e = entries[d.batch.first + tid];
        const RTRayResult r = results[tid * RT_MAX_RAYS];
        const float share = float(e.packed >> RT_ENTRY_SHARE_SHIFT) / 65535.0;
        const float4 traced = float(r.radiance.a) > 0.75
                                  ? float4(float3(r.radiance.rgb) * share, max(float(r.hit.w), 1e-3))
                                  : float4(0.0);
        water.write(traced, unpackPixel(e.pixel));
        return;
    }
    if (d.frame.debugView == RT_VIEW_BOUNCES)
    {
        // the most bounces any of the entry's rays took: blue none, toward red three
        const RTPixelEntry e = entries[d.batch.first + tid];
        const uint n = clamp(e.packed & RT_ENTRY_RAYS, 1u, uint(RT_MAX_RAYS));
        uint most = 0u;
        bool any_answer = false;
        for (uint i = 0; i < n; ++i)
        {
            const RTRayResult r = results[tid * RT_MAX_RAYS + i];
            most = max(most, r.debug >> 24);
            any_answer = any_answer || float(r.radiance.a) > 0.75;
        }
        debug.write(any_answer ? heat(float(most) / 3.0) : float4(0.3, 0.3, 0.3, 1.0), unpackPixel(e.pixel));
    }
    const RTPixelEntry entry = entries[d.batch.first + tid];
    const uint2 p = unpackPixel(entry.pixel);
    const uint rays = clamp(entry.packed & RT_ENTRY_RAYS, 1u, uint(RT_MAX_RAYS));
    const float share = float(entry.packed >> RT_ENTRY_SHARE_SHIFT) / 65535.0;
    float3 sum = float3(0.0);
    float answered = 0.0;
    float traced = 0.0;
    float glow = 0.0;
    for (uint i = 0; i < rays; ++i)
    {
        // a 1: traced to an answer; a 0.5: the probes in the ray's direction, counted only beside a traced one
        const RTRayResult r = results[tid * RT_MAX_RAYS + i];
        glow += float((r.reason >> 8) & 0xFFu) / 255.0;
        const float a = float(r.radiance.a);
        if (a > 0.25)
        {
            sum += float3(r.radiance.rgb);
            answered += 1.0;
            traced += a > 0.75 ? 1.0 : 0.0;
        }
    }
    if (traced == 0.0)
    {
        answered = 0.0;
    }
    const uint first_reason = results[tid * RT_MAX_RAYS].reason & 0xFFu;
    const uint bits = info.read(p).r & ~(7u << RT_PIXEL_REASON_SHIFT);
    info.write(uint4(bits | (min(first_reason, 7u) << RT_PIXEL_REASON_SHIFT), 0, 0, 0), p);
    if (k.bounceFilter != 0u)
    {
        // a traced one-ray entry's bounce part and its guides for the bounce filter; 0 leaves the pixel as it is
        const RTRayResult r = results[tid * RT_MAX_RAYS];
        const bool split = rays == 1u && float(r.radiance.a) > 0.75 && float(r.bounce.a) > 0.0;
        bounce.write(split ? float4(r.bounce) : float4(0.0), p);
        if (split)
        {
            bounce_hit.write(float4(r.hit), p);
            bounce_surface.write(uint4(r.surface, 0u, 0u, 0u), p);
        }
    }
    if (answered > 0.0)
    {
        // the answered rays' mean for their share of the pixel's rays; the rest keeps the untraced reflection
        const float a = share * answered / float(rays);
        result.write(float4(sum / answered * a, a), p);
    }
    if (glow > 0.0 && (k.leaveOut & RT_LEAVE_GLOW) == 0u)
    {
        // the glow the mirrored things give the pixel: the rays' mean by the share and the weight the lighting gives
        // the pixel's reflection (as the classification weighs it)
        const float z = depth.read(p);
        const float4 n = normals.read(p);
        const float3 eye_pos = eyePosition(k, texCoord(p, k), z);
        const float3 n_eye = decodeNormal(n.xy);
        float weight = 0.0;
        if ((entry.packed & RT_ENTRY_LEGACY) != 0u)
        {
            float legacy_rough = 0.0;
            if (!legacyOrigin(k, probe_data, eye_pos, n_eye, n.z, legacy_rough, weight))
            {
                weight = 0.0;
            }
        }
        else
        {
            weight = pbrReflectionWeight(eye_pos, n_eye, orm.read(p).rgb, albedo.read(p).rgb);
        }
        glow_out.write(float4(saturate(share * weight * glow / float(rays))), p);
    }
}

/// Per entry, after the frame's last resolve and before the lighting reads the result. A traced one-ray entry whose
/// first hit sent a bounce ray through a lobe has that bounce's part of its answer (RTRayResult::bounce, over the hit's
/// reflection weight) replaced by the weighted mean of its own and its neighbours': entries whose first hits lie on
/// the same surface (plane and normal), weighted by a Gaussian of how far apart what the first hits reflect lies (their
/// distance, plus the turn between their interpolated normals times the bounce's length) whose width is the blur the
/// bounce's lobe gives there (the least over the pixel's 3 x 3). The neighbours are taps on the screen
/// ellipse that covers twice that blur, plus the scatter of the pixel's own lobe, on the first hit's plane: the plane
/// steps of a pixel right and up come from the ray's differentials as the trace takes them. The taps turn per pixel
/// and frame, so the frames' mean smooths what one frame leaves. The answer is clamped again as the shade clamps it.
/// What the bounce does not reach (the mirror's own image, its texture, seams and edges) is never filtered.
kernel void luminous_rt_bounce_filter(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                                      device const RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                                      depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                                      texture2d<float, access::read> normals [[texture(RT_TEXTURE_NORMAL)]],
                                      texture2d<float, access::read_write> result [[texture(RT_TEXTURE_RESULT)]],
                                      texture2d<uint, access::read> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                                      texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                                      texture2d<float, access::read> bounce [[texture(RT_TEXTURE_BOUNCE)]],
                                      texture2d<float, access::read> bounce_hit [[texture(RT_TEXTURE_BOUNCE_HIT)]],
                                      texture2d<uint, access::read> bounce_surface [[texture(RT_TEXTURE_BOUNCE_SURFACE)]],
                                      uint tid [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (tid >= d.batch.count)
    {
        return;
    }
    const RTPixelEntry entry = entries[d.batch.first + tid];
    if ((entry.packed & RT_ENTRY_WATER) != 0u)
    {
        return;
    }
    const uint2 p = unpackPixel(entry.pixel);
    const int2 q = int2(p);
    float reach_axis = -1.0; // the ellipse's longer axis, pixels; below 0 where the pixel is left as it is
    const float4 res = result.read(p);
    const float4 own_b = bounce.read(p);
    const float4 own_h = bounce_hit.read(p);
    if ((entry.packed & RT_ENTRY_RAYS) == 1u && res.a > 0.0 && own_b.a > 0.0 && own_h.w > 0.0)
    {
        const float3 origin = eyePosition(k, texCoord(p, k), depth.read(p));
        const float3 point = origin + own_h.xyz;
        const uint surface_bits = bounce_surface.read(p).r;
        const float3 n = octDecode12(surface_bits);
        // the lobe of the first hit's roughness: a neighbour whose normal is turned by an angle reflects a direction
        // turned by twice that, which moves what it reflects as far as the blur does at that angle over the lobe
        const float lobe = max(reflectionLobe(k, float(surface_bits >> 24) / 255.0), 1e-4);
        const float hit_distance = length(own_h.xyz);
        const float tolerance = kFilterPlane * hit_distance + kFilterPlaneMetres;

        // the blur: the least of the pixel's and its 3 x 3 neighbours' on the same surface (one bounce's length is a
        // noisy sample of how far the reflected things are)
        float blur = own_h.w;
        for (int y = -1; y <= 1; ++y)
        {
            for (int x = -1; x <= 1; ++x)
            {
                if (x == 0 && y == 0)
                {
                    continue;
                }
                const BounceTap t = bounceTap(k, depth, info, bounce, bounce_hit, bounce_surface, q + int2(x, y));
                if (t.ok && sameHitSurface(t, point, n, tolerance))
                {
                    blur = min(blur, t.blur);
                }
            }
        }

        // the first hit's plane steps for a pixel right and up, from the ray's differentials as the trace takes them
        // (the origin's surface steps, its shaded normal's steps, the camera ray's), scene space
        const float2 tc = texCoord(p, k);
        const float3 incident = normalize(toSceneDirection(k, origin));
        const float3 shaded = normalize(toSceneDirection(k, decodeNormal(normals.read(p).xy)));
        const float3 camera_dir = normalize(toSceneDirection(k, eyePosition(k, tc, 1.0)));
        const float2 px = float2(1.0 / float(k.frameWidth), 1.0 / float(k.frameHeight));
        const float3 camera_x =
            normalize(toSceneDirection(k, eyePosition(k, tc + float2(px.x, 0.0), 1.0))) - camera_dir;
        const float3 camera_y =
            normalize(toSceneDirection(k, eyePosition(k, tc + float2(0.0, px.y), 1.0))) - camera_dir;
        const DepthSurface surface = depthSurface(k, depth, q);
        const float3 normal_x = normalStep(k, normals, q, int2(1, 0), surface.same.xy, shaded);
        const float3 normal_y = normalStep(k, normals, q, int2(0, 1), surface.same.zw, shaded);
        const float3 dir_x = reflectedStep(incident, camera_x, shaded, normal_x);
        const float3 dir_y = reflectedStep(incident, camera_y, shaded, normal_y);
        const float3 to_hit = toSceneDirection(k, own_h.xyz);
        const float3 dir = normalize(to_hit);
        float3 step_x;
        float3 step_y;
        if (planeSteps(to_hit, toSceneDirection(k, n), dir + dir_x, dir + dir_y, toSceneDirection(k, surface.dx),
                       toSceneDirection(k, surface.dy), step_x, step_y))
        {
            // the screen ellipse whose pixels' first hits lie within `reach` metres on the plane: x^T G x <= reach^2
            // with G = J^T J, J = (step_x step_y); its axes along G's eigenvectors, reach / sqrt(eigenvalue) long
            const float guarded = float((entry.packed >> RT_ENTRY_ROUGH_SHIFT) & 0xFFu) / 255.0;
            const float reach = 2.0 * blur + reflectionLobe(k, guarded) * hit_distance;
            const float gxx = dot(step_x, step_x);
            const float gxy = dot(step_x, step_y);
            const float gyy = dot(step_y, step_y);
            const float half_trace = 0.5 * (gxx + gyy);
            const float root = sqrt(max(half_trace * half_trace - (gxx * gyy - gxy * gxy), 0.0));
            const float l_short = half_trace + root; // the screen axis along which the hits move most
            const float l_long = max(half_trace - root, 0.0);
            const float2 e_short = abs(gxy) > 1e-20 ? normalize(float2(l_short - gyy, gxy))
                                                   : (gxx >= gyy ? float2(1.0, 0.0) : float2(0.0, 1.0));
            const float2 e_long = float2(-e_short.y, e_short.x);
            const float a_short = min(reach * rsqrt(max(l_short, 1e-30)), kFilterMaxAxis);
            const float a_long = min(reach * rsqrt(max(l_long, 1e-30)), kFilterMaxAxis);
            if (a_long >= 1.0 && isfinite(a_short) && isfinite(a_long))
            {
                reach_axis = a_long;
                // the bounce part's weighted mean: a Vogel disk mapped onto the ellipse, turned per pixel and frame
                const uint frame = hash32((k.frameIndex * 0x9e3779b9u) ^ (k.frameOffset * 0x85ebca6bu) ^ 0x3c6ef372u);
                const uint key = hash32(wholePixel(k, entry.pixel) ^ frame);
                const float turn = float(key >> 8) * (6.28318530717959 / 16777216.0);
                float3 sum = own_b.rgb;
                float weights = 1.0;
                for (uint i = 0; i < kFilterTaps; ++i)
                {
                    const float r = sqrt((float(i) + 0.5) / float(kFilterTaps));
                    const float a = float(i) * 2.39996322972865 + turn;
                    const float2 offset = r * (cos(a) * a_short * e_short + sin(a) * a_long * e_long);
                    const int2 tap = q + int2(round(offset));
                    if (all(tap == q))
                    {
                        continue;
                    }
                    const BounceTap t = bounceTap(k, depth, info, bounce, bounce_hit, bounce_surface, tap);
                    if (!t.ok || !sameHitSurface(t, point, n, tolerance))
                    {
                        continue;
                    }
                    // a Gaussian of how far apart what the two first hits reflect lies, over the blur: the hits'
                    // own distance plus the turn of their normals (on a flat surface none; on a curved one it soon
                    // outweighs the distance, so a sphere's reflection is not smeared over it)
                    const float apart = length(t.point - point) / blur + 2.0 * length(t.normal - n) / lobe;
                    const float w = exp(-0.5 * apart * apart);
                    sum += w * t.part;
                    weights += w;
                }
                // the answer with the bounce part's mean in place of the pixel's own, clamped as the shade clamps it
                const float limit = mix(k.clampMax, k.clampRough, saturate(guarded / max(k.roughLimit, 1e-4)));
                float3 radiance = res.rgb / res.a + own_b.a * (sum / weights - own_b.rgb);
                radiance = max(radiance, float3(0.0));
                const float lum = dot(radiance, kLuminance);
                if (lum > limit && lum > 0.0)
                {
                    radiance *= limit / lum;
                }
                if (all(isfinite(radiance)))
                {
                    result.write(float4(min(radiance, float3(65000.0)) * res.a, res.a), p);
                }
            }
        }
    }
    if (k.debugView == RT_VIEW_BOUNCE_FILTER)
    {
        debug.write(reach_axis >= 0.0 ? heat(reach_axis / kFilterMaxAxis) : float4(0.3, 0.3, 0.3, 1.0), p);
    }
}

kernel void luminous_rt_debug(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                              texture2d<float, access::read> result [[texture(RT_TEXTURE_RESULT)]],
                              texture2d<uint, access::read> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                              texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                              uint2 g [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (g.x >= k.coreWidth || g.y >= k.coreHeight)
    {
        return;
    }
    const uint2 p = uint2(k.coreX + g.x, k.coreY + g.y);
    const uint bits = info.read(p).r;
    const bool entry = (bits & RT_PIXEL_ENTRY) != 0;
    float4 colour = float4(0.1, 0.1, 0.1, 1.0);
    if (k.debugView == RT_VIEW_SHARE && entry)
    {
        const float a = result.read(p).a;
        colour = a > 0.0 ? float4(0.0, a, 0.0, 1.0) : float4(0.5, 0.0, 0.0, 1.0);
    }
    else if (k.debugView == RT_VIEW_REASONS && entry)
    {
        colour = reasonColour((bits >> RT_PIXEL_REASON_SHIFT) & 7u);
    }
    else if (k.debugView != RT_VIEW_SHARE && k.debugView != RT_VIEW_REASONS)
    {
        return;
    }
    debug.write(colour, p);
}

fragment float4 luminous_rt_view_fs(LuminousFullscreenOut in [[stage_in]],
                                    texture2d<float, access::read> debug [[texture(0)]])
{
    const uint2 size = uint2(debug.get_width(), debug.get_height());
    const uint2 p = min(uint2(in.position.xy), size - 1);
    return float4(debug.read(p).rgb, 1.0);
}

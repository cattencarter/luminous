// Ray-traced reflections: the two intersection functions and the kernels that trace.
//
// - luminous_rt_alpha_masked / luminous_rt_alpha_blended: run for non-opaque geometry only. Both count the
//   ray's candidates and end the search at the cap with the candidate accepted (the ray then gives no answer).
//   Masked faces pass where the base alpha reaches the face's cutoff; blended faces by the render's alpha-sort
//   rule, a threshold fixed over the frames for the ray's pixel and index, the face and the triangle, stepped
//   through the render's frames (in bit-reversed order for back-facing candidates of faces that are not worn).
//   Shadow rays take the shadow pass's rule of the face instead.
// - luminous_rt_check: one camera ray per core pixel, compared with the drawn depth (the counts decide whether
//   the render is traced), with the pixel information bits, the per-instance culprit counts and the camera-ray
//   debug views.
// - luminous_rt_check_solid: after the check, counts the mismatches whose four edge neighbours share their class.
// - luminous_rt_trace: one thread per pixel entry: its camera ray for the geometric normal, then its rays from the
//   G-buffer's surface; a water entry's one ray from the water plane under its pixel instead.

#include <metal_stdlib>
#include <metal_raytracing>
#include "rtshared.h"
#include "rtutil.h"
#include "rtwater.h"

using namespace metal;
using namespace metal::raytracing;

namespace luminous_rt
{
struct Candidate
{
    bool accept [[accept_intersection]];
    bool continueSearch [[continue_search]];
};

/// The cap: counts the candidate; at the cap the search ends with this candidate accepted.
#define LUMINOUS_RT_COUNT_CANDIDATE(c, payload, scene) \
    payload.candidates += 1;                          \
    if (payload.candidates >= scene.candidateCap)     \
    {                                                 \
        payload.capped = 1;                           \
        c.accept = true;                              \
        c.continueSearch = false;                     \
        return c;                                     \
    }                                                 \
    c.continueSearch = true;

/// A shadow ray's candidate by the shadow pass's rule for its face: a face the pass does not draw casts nothing, a
/// solid one ends the search; `TEX_ALPHA` is evaluated only for the rules that read the texture. A half-casting
/// layer leaves the ray at half its light and lets the search go on.
#define LUMINOUS_RT_SHADOW_CANDIDATE(c, payload, face, TEX_ALPHA)  \
    if (payload.kind == RT_RAY_SHADOW)                             \
    {                                                              \
        const float cast = face.shadowRule == RT_SHADOW_NONE     ? 0.0 \
                         : face.shadowRule == RT_SHADOW_OPAQUE ? 1.0 \
                                                               : shadowCast(face, (TEX_ALPHA)); \
        if (cast >= 1.0)                                           \
        {                                                          \
            c.accept = true;                                       \
            c.continueSearch = false;                              \
            return c;                                              \
        }                                                          \
        if (cast > 0.0)                                            \
        {                                                          \
            payload.transmit = min(payload.transmit, 0.5);         \
        }                                                          \
        c.accept = false;                                          \
        return c;                                                  \
    }

/// The base texture's alpha alone at a candidate, at the level the ray's footprint gives it.
#define LUMINOUS_RT_CANDIDATE_TEXTURE_ALPHA(scene, inst, face, tri, slot, geometry, primitive, direction, distance, \
                                            payload, bary)                                                       \
    sampleTexture(scene, slot, transformUV(face, RT_ROLE_BASE, interpolateUV(tri, bary)),                         \
                  candidateLevel(scene, inst, face, tri, slot, geometry, primitive, direction, distance,         \
                                 payload.coneWidth + payload.coneSpread * distance, payload.lobe, payload.stepX,  \
                                 payload.stepY, payload.originStepX, payload.originStepY, payload.anisotropy))   \
        .a
} // namespace luminous_rt

using namespace luminous_rt;

/// Masked faces: a reflection or camera ray passes where the base alpha is under the face's cutoff (PBR keeps
/// alpha >= cutoff, pbropaqueF.glsl; legacy materials alpha >= cutoff - 1/512, materialF.glsl's alphaMask); a
/// shadow ray takes the shadow pass's rule instead. Faces drawn with their vertex colours (trees, grass,
/// particles) take the vertex alpha into the base alpha, as their programs do.
[[intersection(triangle, triangle_data, instancing)]]
Candidate luminous_rt_alpha_masked(float2 bary [[barycentric_coord]],
                                   float distance [[distance]],
                                   uint instance [[instance_id]],
                                   uint geometry [[geometry_id]],
                                   uint primitive [[primitive_id]],
                                   float3 direction [[direction]],
                                   const device void* data [[primitive_data]],
                                   ray_data Payload& payload [[payload]],
                                   constant RTSceneArgs& scene [[buffer(RT_FUNCTION_SLOT_SCENE)]])
{
    Candidate c;
    LUMINOUS_RT_COUNT_CANDIDATE(c, payload, scene)
    const device RTTriangle& tri = *(const device RTTriangle*)data;
    const device RTInstanceRecord& inst = instanceOf(scene, instance);
    const device RTFaceRecord& face = faceOf(scene, inst, tri.face);
    const uint slot = textureSlot(scene, face.texBase, RT_STANDIN_WHITE);
    LUMINOUS_RT_SHADOW_CANDIDATE(c, payload, face,
                                 LUMINOUS_RT_CANDIDATE_TEXTURE_ALPHA(scene, inst, face, tri, slot, geometry, primitive,
                                                                     direction, distance, payload, bary))
    const float alpha = LUMINOUS_RT_CANDIDATE_TEXTURE_ALPHA(scene, inst, face, tri, slot, geometry, primitive,
                                                            direction, distance, payload, bary) *
                        face.baseColor.a * candidateVertexAlpha(scene, inst, face, geometry, primitive, bary);
    const float bias = (face.flags & RT_FACE_LEGACY_MATERIAL) != 0 ? 1.0 / 512.0 : 0.0;
    c.accept = alpha >= face.alphaCutoff - bias;
    return c;
}

[[intersection(triangle, triangle_data, instancing)]]
Candidate luminous_rt_alpha_blended(float2 bary [[barycentric_coord]],
                                    float distance [[distance]],
                                    uint instance [[instance_id]],
                                    uint geometry [[geometry_id]],
                                    uint primitive [[primitive_id]],
                                    float3 direction [[direction]],
                                    bool front [[front_facing]],
                                    const device void* data [[primitive_data]],
                                    ray_data Payload& payload [[payload]],
                                    constant RTSceneArgs& scene [[buffer(RT_FUNCTION_SLOT_SCENE)]])
{
    Candidate c;
    LUMINOUS_RT_COUNT_CANDIDATE(c, payload, scene)
    const device RTTriangle& tri = *(const device RTTriangle*)data;
    const device RTInstanceRecord& inst = instanceOf(scene, instance);
    const device RTFaceRecord& face = faceOf(scene, inst, tri.face);
    const uint slot = textureSlot(scene, face.texBase, RT_STANDIN_WHITE);
    LUMINOUS_RT_SHADOW_CANDIDATE(c, payload, face,
                                 LUMINOUS_RT_CANDIDATE_TEXTURE_ALPHA(scene, inst, face, tri, slot, geometry, primitive,
                                                                     direction, distance, payload, bary))
    const float alpha = LUMINOUS_RT_CANDIDATE_TEXTURE_ALPHA(scene, inst, face, tri, slot, geometry, primitive,
                                                            direction, distance, payload, bary) *
                        face.baseColor.a * candidateVertexAlpha(scene, inst, face, geometry, primitive, bary);
    // The raster blends faces that are not worn in sorted order: a back-facing candidate takes the steps in reversed
    // order, so that a ray through a prim's front and back face stops in their blended coverage at every pixel.
    // Worn faces keep the frame order whatever their facing, as the raster's coverage gives every worn layer.
    const bool reversed = !front && (face.flags & RT_FACE_RIGGED) == 0;
    c.accept = blendCovers(alpha, reversed ? payload.alphaStepBack : payload.alphaStep,
                           blendThreshold(payload.pixel, payload.ray, face.seed, tri.number));
    return c;
}

/// One thread per core pixel of the batch: the camera ray of this frame's eye, jitter and lens, against the depth
/// the G-buffer holds before the forward pass.
kernel void luminous_rt_check(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                              constant RTSceneArgs& scene [[buffer(RT_SLOT_SCENE)]],
                              instance_acceleration_structure accel [[buffer(RT_SLOT_ACCEL)]],
                              FunctionTable functions [[buffer(RT_SLOT_FUNCTIONS)]],
                              device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                              device atomic_uint* culprits [[buffer(RT_SLOT_CULPRITS)]],
                              depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                              texture2d<uint, access::read_write> info [[texture(RT_TEXTURE_PIXEL_INFO)]],
                              texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                              uint tid [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (tid >= d.batch.count || k.coreWidth == 0)
    {
        return;
    }
    spin(k, counters);
    const uint n = d.batch.first + tid;
    const uint2 p = uint2(k.coreX + n % k.coreWidth, k.coreY + n / k.coreWidth);
    if (p.y >= k.coreY + k.coreHeight)
    {
        return;
    }
    const float2 tc = texCoord(p, k);
    const float z = depth.read(p);
    const bool sky = isSky(z);
    // test mutation 5: the camera ray of the next pixel right, against this pixel's depth
    const float2 tc_ray = k.mutation == 5u ? texCoord(uint2(min(p.x + 1u, k.frameWidth - 1u), p.y), k) : tc;
    const float3 near_eye = eyePosition(k, tc_ray, 0.0);
    const float3 far_eye = eyePosition(k, tc_ray, 1.0);
    const float3 origin = toScene(k, float3(0.0));
    const float3 dir = normalize(toSceneDirection(k, far_eye));
    const float t_near = length(near_eye);
    const float t_far = length(far_eye);

    // the camera ray's cone, a point at the eye growing by the pixel's angle, and the directions' steps to the
    // next pixel right and down, from which a candidate takes the texture level the raster's derivatives give
    Payload payload = { 0u, 0u, wholePixel(k, packPixel(p)), 0u, scene.frameKey, 0.0, pixelSpread(k, p) };
    const float2 px = float2(1.0 / float(k.frameWidth), 1.0 / float(k.frameHeight));
    payload.stepX = normalize(toSceneDirection(k, eyePosition(k, tc_ray + float2(px.x, 0.0), 1.0))) - dir;
    payload.stepY = normalize(toSceneDirection(k, eyePosition(k, tc_ray + float2(0.0, px.y), 1.0))) - dir;
    payload.alphaStep = -1.0;
    payload.alphaStepBack = -1.0;
    payload.anisotropy = k.anisotropy;
    const Result res = trace(ray(origin, dir, t_near, t_far), accel, k.rayMaskCheck, functions, payload);
    const RTHit hit = makeHit(scene, res, payload);
    const bool hit_any = hit.instance != RT_HIT_MISS;

    const float drawn = sky ? 0.0 : length(eyePosition(k, tc, z));
    const float tolerance = k.checkTolerance * drawn + k.checkToleranceMetres;
    uint counter;
    float4 colour;
    if (hit_any && (hit.flags & RT_HIT_FORWARD) != 0)
    {
        counter = RT_COUNTER_CHECK_EXCLUDED;
        colour = float4(1.0, 0.0, 1.0, 1.0);
    }
    else if (!hit_any && sky)
    {
        counter = RT_COUNTER_CHECK_SKY;
        colour = float4(0.5, 0.5, 0.5, 1.0);
    }
    else if (!hit_any)
    {
        counter = RT_COUNTER_CHECK_MISSED;
        colour = float4(0.0, 0.0, 0.0, 1.0);
    }
    else if (sky || hit.distance < drawn - tolerance)
    {
        counter = RT_COUNTER_CHECK_NEARER;
        colour = float4(1.0, 0.0, 0.0, 1.0);
    }
    else if (hit.distance > drawn + tolerance)
    {
        counter = RT_COUNTER_CHECK_FARTHER;
        colour = float4(0.0, 0.0, 1.0, 1.0);
    }
    else
    {
        counter = RT_COUNTER_CHECK_AGREE;
        colour = float4(0.0, 1.0, 0.0, 1.0);
    }
    atomic_fetch_add_explicit(&counters[counter], 1u, memory_order_relaxed);
    // the culprits: per instance, the nearer pixels whose ray hit it, then the farther pixels' (a missed ray has none)
    if (hit_any && hit.instance < scene.instanceCount &&
        (counter == RT_COUNTER_CHECK_NEARER || counter == RT_COUNTER_CHECK_FARTHER))
    {
        const uint at = counter == RT_COUNTER_CHECK_NEARER ? hit.instance : scene.instanceCount + hit.instance;
        atomic_fetch_add_explicit(&culprits[at], 1u, memory_order_relaxed);
    }
    if ((hit.flags & RT_HIT_CAPPED) != 0)
    {
        atomic_fetch_add_explicit(&counters[RT_COUNTER_CAPPED], 1u, memory_order_relaxed);
    }
    atomic_fetch_max_explicit(&counters[RT_COUNTER_MAX_CANDIDATES], hit.candidates, memory_order_relaxed);

    const bool rigged = hit_any && (hit.flags & RT_HIT_RIGGED) != 0;
    const uint mismatch = counter == RT_COUNTER_CHECK_NEARER    ? uint(RT_CLASS_NEARER)
                        : counter == RT_COUNTER_CHECK_FARTHER ? uint(RT_CLASS_FARTHER)
                        : counter == RT_COUNTER_CHECK_MISSED  ? uint(RT_CLASS_MISSED)
                                                              : 0u;
    info.write(uint4(RT_PIXEL_CHECKED | (rigged ? uint(RT_PIXEL_RIGGED) : 0u) | (mismatch << RT_PIXEL_CLASS_SHIFT),
                     0, 0, 0), p);

    switch (k.debugView)
    {
    case RT_VIEW_DEPTH_AGREEMENT:
        break;
    case RT_VIEW_CAMERA_BASE:
    case RT_VIEW_FACE_COLOUR:
    case RT_VIEW_INSTANCE_KIND:
        if (!hit_any)
        {
            colour = float4(0.0, 0.0, 0.0, 1.0);
        }
        else
        {
            const device RTInstanceRecord& inst = instanceOf(scene, hit.instance);
            const device RTFaceRecord& face = faceOf(scene, inst, hit.face);
            colour = k.debugView == RT_VIEW_CAMERA_BASE
                         ? float4(flatBaseColour(scene, inst, face, hit.number, hit.uv, hit.footprint), 1.0)
                   : k.debugView == RT_VIEW_FACE_COLOUR ? float4(face.baseColor.rgb, 1.0)
                                                        : kindColour(inst.kind);
        }
        break;
    case RT_VIEW_FACING:
        colour = !hit_any ? float4(0.0, 0.0, 0.0, 1.0)
               : (hit.flags & RT_HIT_FRONT) != 0 ? float4(0.0, 1.0, 0.0, 1.0) : float4(1.0, 0.0, 0.0, 1.0);
        break;
    case RT_VIEW_CANDIDATES:
        colour = hit.candidates == 0 ? float4(0.0, 0.0, 0.0, 1.0)
                                     : heat(float(hit.candidates) / float(max(scene.candidateCap, 1u)));
        break;
    case RT_VIEW_RIGGED:
        colour = rigged ? float4(1.0, 0.9, 0.0, 1.0) : float4(0.1, 0.1, 0.1, 1.0);
        break;
    default:
        return;
    }
    debug.write(colour, p);
}

namespace luminous_rt
{
/// The check's two shares a pixel's class bits belong to: 1 nearer, 2 farther or missed, 0 neither.
inline uint mismatchShare(uint bits)
{
    const uint c = (bits >> RT_PIXEL_CLASS_SHIFT) & 3u;
    return c == RT_CLASS_NEARER ? 1u : c != 0u ? 2u : 0u;
}
} // namespace luminous_rt

/// One thread per core pixel, after the whole check has written the pixel information: a mismatch counts as solid
/// when its four edge neighbours are in the same share (nearer, or farther or missed); a pixel outside the core
/// counts as different. Debug view 1 then shows the mismatches that are not solid in a paler tint of their colour.
kernel void luminous_rt_check_solid(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                                    device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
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
    const uint share = mismatchShare(bits);
    if (share == 0u)
    {
        return;
    }
    const bool solid = g.x > 0 && g.y > 0 && g.x + 1 < k.coreWidth && g.y + 1 < k.coreHeight &&
                       mismatchShare(info.read(uint2(p.x - 1, p.y)).r) == share &&
                       mismatchShare(info.read(uint2(p.x + 1, p.y)).r) == share &&
                       mismatchShare(info.read(uint2(p.x, p.y - 1)).r) == share &&
                       mismatchShare(info.read(uint2(p.x, p.y + 1)).r) == share;
    if (solid)
    {
        atomic_fetch_add_explicit(&counters[share == 1u ? RT_COUNTER_CHECK_SOLID_NEARER : RT_COUNTER_CHECK_SOLID_FARTHER],
                                  1u, memory_order_relaxed);
    }
    else if (k.debugView == RT_VIEW_DEPTH_AGREEMENT)
    {
        const uint c = (bits >> RT_PIXEL_CLASS_SHIFT) & 3u;
        debug.write(c == RT_CLASS_NEARER    ? float4(1.0, 0.5, 0.5, 1.0)
                    : c == RT_CLASS_FARTHER ? float4(0.5, 0.5, 1.0, 1.0)
                                            : float4(0.25, 0.25, 0.25, 1.0),
                    p);
    }
}

namespace luminous_rt
{
/// The interpolated vertex normal of a triangle of an instance at the barycentric coordinates (weights of corners 1
/// and 2), scene space, normalised. False where the geometry has no normals or cannot be read.
inline bool sceneVertexNormal(constant RTSceneArgs& scene, const device RTInstanceRecord& inst, uint geometry,
                              uint primitive, float2 bary, thread float3& n)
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
    if (g.normals == nullptr || g.indices == nullptr || primitive >= g.triangleCount)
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
    const float3 w = float3(1.0 - bary.x - bary.y, bary.x, bary.y);
    const float3 o = g.normals[i.x].xyz * w.x + g.normals[i.y].xyz * w.y + g.normals[i.z].xyz * w.z;
    const float3 s = float3(dot(inst.normalToScene[0].xyz, o), dot(inst.normalToScene[1].xyz, o),
                            dot(inst.normalToScene[2].xyz, o));
    if (!(dot(s, s) > 0.0) || !all(isfinite(s)))
    {
        return false;
    }
    n = normalize(s);
    return true;
}

/// A water entry's ray: from where pixel p's view ray meets the water plane (pushed up off it by the start bias at that
/// distance), the view ray's mirror direction about the flat plane, with the view ray's differentials (the origin steps
/// to the neighbouring view rays' points on the plane; the normal does not change). No camera ray and no rigged dial;
/// a ray going up cannot meet the plane again. A pixel whose view ray misses the plane gets a miss: no answer.
inline void traceWater(constant RTFrameConstants& k, constant RTSceneArgs& scene, instance_acceleration_structure accel,
                       FunctionTable functions, device RTHit* hits, device atomic_uint* counters, uint packed, uint slot)
{
    const uint2 p = unpackPixel(packed);
    const float3 up = float3(0.0, 0.0, 1.0);
    float3 point;
    float t_w = 0.0;
    if (!waterPoint(k, p, point, t_w))
    {
        RTHit none = {};
        none.instance = RT_HIT_MISS;
        hits[slot] = none;
        return;
    }
    const float2 tc = texCoord(p, k);
    const float3 eye = toScene(k, float3(0.0));
    const float3 camera_dir = normalize(toSceneDirection(k, eyePosition(k, tc, 1.0)));
    const float2 px = float2(1.0 / float(k.frameWidth), 1.0 / float(k.frameHeight));
    const float3 next_x = normalize(toSceneDirection(k, eyePosition(k, tc + float2(px.x, 0.0), 1.0)));
    const float3 next_y = normalize(toSceneDirection(k, eyePosition(k, tc + float2(0.0, px.y), 1.0)));
    const float height = k.waterHeight - eye.z;
    const float3 origin_x = next_x.z < -1e-6 ? eye + next_x * (height / next_x.z) - point : float3(0.0);
    const float3 origin_y = next_y.z < -1e-6 ? eye + next_y * (height / next_y.z) - point : float3(0.0);
    const float3 dir = reflect(camera_dir, up);
    const float3 origin = point + up * (k.startBias + k.startBiasPerMetre * t_w);
    const float spread = pixelSpread(k, p);
    Payload payload = {};
    payload.pixel = wholePixel(k, packed);
    payload.ray = 0;
    payload.frameKey = scene.frameKey;
    payload.coneWidth = spread * t_w;
    payload.coneSpread = spread;
    payload.stepX = reflectedStep(camera_dir, next_x - camera_dir, up, float3(0.0));
    payload.stepY = reflectedStep(camera_dir, next_y - camera_dir, up, float3(0.0));
    payload.kind = RT_RAY_REFLECT;
    payload.transmit = 1.0;
    payload.alphaStep = alphaSortStep(k);
    payload.alphaStepBack = alphaSortStepReversed(k);
    payload.originStepX = origin_x;
    payload.originStepY = origin_y;
    payload.lobe = reflectionLobe(k, 0.0);
    payload.anisotropy = k.anisotropy;
    const Result res = trace(ray(origin, dir, 0.0, FLT_MAX), accel, k.rayMaskReflection, functions, payload);
    RTHit hit = makeHit(scene, res, payload, dir);
    setFootprint(scene, hit, payload, dir);
    hits[slot] = hit;
    if ((hit.flags & RT_HIT_CAPPED) != 0)
    {
        atomic_fetch_add_explicit(&counters[RT_COUNTER_CAPPED], 1u, memory_order_relaxed);
    }
    atomic_fetch_max_explicit(&counters[RT_COUNTER_MAX_CANDIDATES], hit.candidates, memory_order_relaxed);
    atomic_fetch_add_explicit(&counters[RT_COUNTER_RAYS], 1u, memory_order_relaxed);
}
} // namespace luminous_rt

/// One thread per pixel entry of the batch. First the camera ray of the entry's pixel (this frame's eye and jitter,
/// as the check): where it meets the drawn surface within the check's tolerance, that triangle's normal, turned
/// toward the eye, is the geometric normal and its instance says whether the face is rigged; else the depth's
/// normal, else the shaded one. The pixel's rays then leave from the drawn point pushed along the geometric normal
/// by a distance that grows with the distance from the eye (more on rigged faces): the exact mirror direction about
/// the shaded normal below mirrorBelow, else GGX visible-normal samples of the render's sequence, folded above the
/// geometric surface, each with the pixel's ray differentials; a ray ends at the water plane when it lies between
/// (shaded as water when it comes from above and water hits are on). With the rigged dial on, a rigged pixel that is
/// neither metal nor smooth sends none. A water entry sends its one ray from the water plane (traceWater).
kernel void luminous_rt_trace(constant RTDispatchConstants& d [[buffer(RT_SLOT_FRAME)]],
                              constant RTSceneArgs& scene [[buffer(RT_SLOT_SCENE)]],
                              instance_acceleration_structure accel [[buffer(RT_SLOT_ACCEL)]],
                              FunctionTable functions [[buffer(RT_SLOT_FUNCTIONS)]],
                              device const RTPixelEntry* entries [[buffer(RT_SLOT_ENTRIES)]],
                              device RTHit* hits [[buffer(RT_SLOT_HITS)]],
                              device atomic_uint* counters [[buffer(RT_SLOT_COUNTERS)]],
                              depth2d<float, access::read> depth [[texture(RT_TEXTURE_DEPTH)]],
                              texture2d<float, access::read> normals [[texture(RT_TEXTURE_NORMAL)]],
                              texture2d<float, access::write> debug [[texture(RT_TEXTURE_DEBUG)]],
                              uint tid [[thread_position_in_grid]])
{
    constant RTFrameConstants& k = d.frame;
    if (tid >= d.batch.count)
    {
        return;
    }
    spin(k, counters);
    const RTPixelEntry entry = entries[d.batch.first + tid];
    if ((entry.packed & RT_ENTRY_WATER) != 0u)
    {
        traceWater(k, scene, accel, functions, hits, counters, entry.pixel, tid * RT_MAX_RAYS);
        return;
    }
    const uint2 p = unpackPixel(entry.pixel);
    const int2 q = int2(p);
    const uint rays = clamp(entry.packed & RT_ENTRY_RAYS, 1u, uint(RT_MAX_RAYS));
    const float rough = float((entry.packed >> RT_ENTRY_ROUGH_SHIFT) & 0xFFu) / 255.0;
    const float2 tc = texCoord(p, k);
    const float3 eye_pos = eyePosition(k, tc, depth.read(p));
    const float3 pos = toScene(k, eye_pos);
    float3 normal = normalize(toSceneDirection(k, decodeNormal(normals.read(p).xy)));
    const float3 eye = toScene(k, float3(0.0));
    const float3 incident = normalize(pos - eye);
    const float drawn = length(eye_pos);
    const float spread = pixelSpread(k, p);

    // the pixel's camera ray: the geometric normal and the rigged bit of the face drawn there
    const float3 camera_dir = normalize(toSceneDirection(k, eyePosition(k, tc, 1.0)));
    const float2 px = float2(1.0 / float(k.frameWidth), 1.0 / float(k.frameHeight));
    const float3 camera_x = normalize(toSceneDirection(k, eyePosition(k, tc + float2(px.x, 0.0), 1.0))) - camera_dir;
    const float3 camera_y = normalize(toSceneDirection(k, eyePosition(k, tc + float2(0.0, px.y), 1.0))) - camera_dir;
    const float tolerance = k.checkTolerance * drawn + k.checkToleranceMetres;
    Payload camera = {};
    camera.pixel = wholePixel(k, entry.pixel);
    camera.frameKey = scene.frameKey;
    camera.coneSpread = spread;
    camera.stepX = camera_x;
    camera.stepY = camera_y;
    camera.kind = RT_RAY_REFLECT;
    camera.transmit = 1.0;
    camera.alphaStep = -1.0;
    camera.alphaStepBack = -1.0;
    camera.anisotropy = k.anisotropy;
    const Result first = trace(ray(eye, camera_dir, length(eyePosition(k, tc, 0.0)), drawn + tolerance), accel,
                               k.rayMaskCheck, functions, camera);
    uint source = 2u; // 0 the camera ray's triangle, 1 the depth's normal, 2 the shaded normal
    float3 ng = normal;
    bool rigged = false;
    if (first.type == intersection_type::triangle && abs(first.distance - drawn) <= tolerance)
    {
        const device RTInstanceRecord& inst = instanceOf(scene, first.instance_id);
        float3 p0;
        float3 e1;
        float3 e2;
        if (sceneTriangle(scene, inst, first.geometry_id, first.primitive_id, p0, e1, e2))
        {
            const float3 n = cross(e1, e2);
            if (dot(n, n) > 0.0 && all(isfinite(n)))
            {
                ng = normalize(n);
                source = 0u;
            }
        }
        // a face without a normal map was shaded with its interpolated vertex normal: that normal, exact, stands in
        // for the G-buffer's quantised copy (turned to the same side, as a back face's drawn normal is)
        const device RTTriangle& tri = *(const device RTTriangle*)first.primitive_data;
        const device RTFaceRecord& face = faceOf(scene, inst, tri.face);
        float3 vertex_n;
        if (face.texNormal == RT_STANDIN_FLAT_NORMAL &&
            sceneVertexNormal(scene, inst, first.geometry_id, first.primitive_id, first.triangle_barycentric_coord,
                              vertex_n))
        {
            normal = dot(vertex_n, normal) < 0.0 ? -vertex_n : vertex_n;
        }
        rigged = (inst.flags & RT_INST_RIGGED) != 0;
    }
    const DepthSurface surface = depthSurface(k, depth, q);
    if (source != 0u)
    {
        const float3 n = depthNormal(surface);
        if (any(n != 0.0))
        {
            ng = normalize(toSceneDirection(k, n));
            source = 1u;
        }
        atomic_fetch_add_explicit(&counters[RT_COUNTER_ORIGIN_FALLBACK], 1u, memory_order_relaxed);
    }
    if (dot(ng, incident) > 0.0)
    {
        ng = -ng;
    }
    if (k.debugView == RT_VIEW_START_NORMAL)
    {
        debug.write(source == 0u ? float4(0.0, 1.0, 0.0, 1.0)
                    : source == 1u ? float4(1.0, 1.0, 0.0, 1.0)
                                   : float4(1.0, 0.0, 0.0, 1.0),
                    p);
    }

    // the rigged dial: a rigged pixel sends rays only when it is metal or smooth
    if (k.riggedDial != 0u && rigged && (entry.packed & RT_ENTRY_METAL) == 0u && rough > 0.2)
    {
        RTHit none = {};
        none.instance = RT_HIT_MISS;
        none.flags = RT_HIT_DIAL;
        for (uint i = 0; i < rays; ++i)
        {
            hits[tid * RT_MAX_RAYS + i] = none;
        }
        return;
    }

    float bias = k.startBias + k.startBiasPerMetre * drawn;
    if (rigged)
    {
        bias += k.riggedStart;
    }
    const float3 origin = pos + ng * bias;

    // the ray differentials: the origin's steps from the depth's surface, the shaded normal's from the neighbours
    // on the same surface, the reflected direction's from both and the camera ray's
    const float3 origin_x = toSceneDirection(k, surface.dx);
    const float3 origin_y = toSceneDirection(k, surface.dy);
    const float3 normal_x = normalStep(k, normals, q, int2(1, 0), surface.same.xy, normal);
    const float3 normal_y = normalStep(k, normals, q, int2(0, 1), surface.same.zw, normal);
    const float3 dir_x = reflectedStep(incident, camera_x, normal, normal_x);
    const float3 dir_y = reflectedStep(incident, camera_y, normal, normal_y);
    const float lobe = reflectionLobe(k, rough);
    const float step = alphaSortStep(k);
    const float step_back = alphaSortStepReversed(k);
    const float width = spread * drawn;
    for (uint i = 0; i < rays; ++i)
    {
        const float3 dir = reflectionDirection(k, -incident, normal, ng, rough,
                                               reflectionSample2D(k, wholePixel(k, entry.pixel), i, rays, 0u));
        // the water plane, analytic at the camera region's height: a ray that crosses it ends there, shaded as water
        // or with no answer (waterEnd)
        float t_max = FLT_MAX;
        bool water = false;
        if (k.hasWater > 0.5 && abs(dir.z) > 1e-6)
        {
            const float t = (k.waterHeight - origin.z) / dir.z;
            if (t > 0.0)
            {
                t_max = t;
                water = true;
            }
        }
        Payload payload = {};
        payload.pixel = wholePixel(k, entry.pixel);
        payload.ray = i;
        payload.frameKey = scene.frameKey;
        payload.coneWidth = width;
        payload.coneSpread = spread;
        payload.stepX = dir_x;
        payload.stepY = dir_y;
        payload.kind = RT_RAY_REFLECT;
        payload.transmit = 1.0;
        payload.alphaStep = step;
        payload.alphaStepBack = step_back;
        payload.originStepX = origin_x;
        payload.originStepY = origin_y;
        payload.lobe = lobe;
        payload.anisotropy = k.anisotropy;
        const Result res = trace(ray(origin, dir, 0.0, t_max), accel, k.rayMaskReflection, functions, payload);
        RTHit hit = makeHit(scene, res, payload, dir);
        setFootprint(scene, hit, payload, dir);
        if (hit.instance == RT_HIT_MISS && water)
        {
            waterEnd(k, hit, payload, origin, dir, t_max);
        }
        hits[tid * RT_MAX_RAYS + i] = hit;
        if ((hit.flags & RT_HIT_CAPPED) != 0)
        {
            atomic_fetch_add_explicit(&counters[RT_COUNTER_CAPPED], 1u, memory_order_relaxed);
        }
        atomic_fetch_max_explicit(&counters[RT_COUNTER_MAX_CANDIDATES], hit.candidates, memory_order_relaxed);
    }
    atomic_fetch_add_explicit(&counters[RT_COUNTER_RAYS], rays, memory_order_relaxed);
}

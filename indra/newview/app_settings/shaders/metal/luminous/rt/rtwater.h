// The water plane seen from the camera: where a pixel's view ray meets it, whether the water is drawn there, and how
// far the water program's ripples move its refraction lookup on screen (its reflection lookup now follows the rippled
// normal instead, by an amount this reach only roughly covers: there it keeps its own answer). The plane is flat at the
// camera region's water height (scene space z = waterHeight); a pixel whose view ray meets it within the reach sends
// one mirror ray about it, its result going to the water's own result texture.

#ifndef LUMINOUS_RT_WATER_H
#define LUMINOUS_RT_WATER_H

#include <metal_stdlib>
#include "rtshared.h"
#include "rtutil.h"

using namespace metal;

namespace luminous_rt
{
/// Where pixel p's view ray meets the water plane, scene space, and how far along it (metres); false where it does not
/// (level or upward, or the plane behind the camera).
inline bool waterPoint(constant RTFrameConstants& k, uint2 p, thread float3& point, thread float& t)
{
    const float3 eye = toScene(k, float3(0.0));
    const float3 dir = normalize(toSceneDirection(k, eyePosition(k, texCoord(p, k), 1.0)));
    if (!(dir.z < -1e-6))
    {
        return false;
    }
    t = (k.waterHeight - eye.z) / dir.z;
    if (!(t > 0.0) || !isfinite(t))
    {
        return false;
    }
    point = eye + dir * t;
    return true;
}

/// The ripples' largest screen offset for water t metres away, frame pixels per axis: 6 x refScale / max(sqrt(t), 1)
/// of the whole frame (waterF.glsl's distort2).
inline float2 rippleReach(constant RTFrameConstants& k, float t)
{
    // distort2 = distort + waver.xy x refScale / max(sqrt(dist), 1) x 2 in the whole frame's texture coordinates,
    // waver = 3 x wavef, whose x and y are at most 1 each
    const float offset = 6.0 * max(k.waterLight.w, 0.0) / max(sqrt(max(t, 0.0)), 1.0);
    return offset * float2(float(k.wholeWidth), float(k.wholeHeight));
}

/// The water is drawn at pixel q: its view ray meets the plane within the reach before the depth's surface, or sky.
inline bool waterSeen(constant RTFrameConstants& k, depth2d<float, access::read> depth, int2 q)
{
    if (q.x < 0 || q.y < 0 || q.x >= int(k.frameWidth) || q.y >= int(k.frameHeight))
    {
        return false;
    }
    float3 point;
    float t = 0.0;
    if (!waterPoint(k, uint2(q), point, t) || t > k.reach)
    {
        return false;
    }
    const float z = depth.read(uint2(q));
    if (isSky(z))
    {
        return true;
    }
    return t < length(eyePosition(k, texCoord(uint2(q), k), z));
}

/// A ray from `start` along dir that ended at the water plane t metres away without meeting anything: met from above
/// with water hits on, it is shaded as water (RT_HIT_WATER, distance the plane's, footprint the cone there); else the
/// plane blocks it without an answer.
inline void waterEnd(constant RTFrameConstants& k, thread RTHit& hit, thread const Payload& payload, float3 start,
                     float3 dir, float t)
{
    if (k.waterHits != 0u && dir.z < 0.0 && start.z > k.waterHeight)
    {
        hit.flags |= RT_HIT_WATER;
        hit.distance = t;
        hit.footprint = payload.coneWidth + (payload.coneSpread + payload.lobe) * t;
        hit.spare = 0u;
    }
    else
    {
        hit.flags |= RT_HIT_NO_ANSWER;
    }
}
} // namespace luminous_rt

#endif // LUMINOUS_RT_WATER_H

// Legacy shiny at a G-buffer pixel: whether its mirror term (the raster's legacyenv, mixed in by applyLegacyEnv) sends
// rays, at which roughness and with which weight. Positions and normals are in the frame's eye space.

#ifndef LUMINOUS_RT_LEGACY_H
#define LUMINOUS_RT_LEGACY_H

#include <metal_stdlib>
#include "rtshared.h"

using namespace metal;

namespace luminous_rt
{
/// The mirror probe's volume holds `eye_pos` (eye space), as tapHeroProbe decides: inside its box (heroShape 0) or
/// its sphere (heroShape 1), and a mirror probe is drawn this frame.
inline bool heroContains(device const RTProbeData& pd, float3 eye_pos)
{
    if (pd.heroProbeCount < 1)
    {
        return false;
    }
    if (pd.heroShape < 1)
    {
        const float3 p = (pd.heroBox * float4(eye_pos, 1.0)).xyz;
        return max(max(abs(p.x), abs(p.y)), abs(p.z)) < 1.0;
    }
    return length(eye_pos - pd.heroSphere.xyz) < pd.heroSphere.w;
}

/// A legacy G-buffer pixel whose mirror term sends rays: environment intensity above 0 and the term's weight (the
/// share of the colour applyLegacyEnv gives legacyenv) from k.minWeight. rough: k.legacyRough, 0 inside the mirror
/// probe's volume. False: the pixel sends nothing.
inline bool legacyOrigin(constant RTFrameConstants& k, device const RTProbeData& pd, float3 eye_pos, float3 n_eye,
                         float env, thread float& rough, thread float& weight)
{
    if (!(env > 0.0))
    {
        return false;
    }
    // applyLegacyEnv: colour = mix(colour, legacyenv x env x fresnel x 0.5, env), so legacyenv's share of the colour
    // is env^2 x fresnel x 0.5
    const float f = 1.0 + dot(normalize(eye_pos), n_eye);
    const float fresnel = min(f * f + env, 1.0);
    weight = env * env * fresnel * 0.5;
    if (weight < k.minWeight)
    {
        return false;
    }
    // inside the mirror probe's volume the raster takes the mirror probe at its sharpest for this term
    rough = heroContains(pd, eye_pos) ? 0.0 : k.legacyRough;
    return true;
}
} // namespace luminous_rt

#endif // LUMINOUS_RT_LEGACY_H

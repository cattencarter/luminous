// A reflection ray that meets the water plane from above: the light the water program (waterF.glsl) gives a flat,
// opaque water surface there. Every wave normal is straight up, so the fresnel terms depend on the ray's direction
// alone; the body is deep water's (the water fog over the program's 2048 m); the reflection is the water's own
// probes in the mirror direction, for which the bounce's traced answer stands in; the sun's glint is shadowed by one
// sun ray. Relies on rtutil.h and rthit.h included before it.

#ifndef LUMINOUS_RT_WATER_HIT_H
#define LUMINOUS_RT_WATER_HIT_H

namespace luminous_rt
{
/// The probes the water program samples at eye_pos (sampleReflectionProbesWater): no automatic probes; the default
/// probe always.
inline ProbeSet waterProbeSet(constant RTFrameConstants& k, device const RTProbeData& pd, float3 eye_pos)
{
    ProbeSet s;
    s.count = 0;
    // preProbeSample with the automatic probes left out (from 1, as for hits: no view-depth bucket)
    s.automatic = false;
    if (k.probeLevel > 0u)
    {
        const int count = min(pd.refmapCount, 256);
        for (int i = 1; i < count && s.count < kRefSampleCount; ++i)
        {
            if (!shouldSampleProbe(pd, i, eye_pos, s.automatic))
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
                    if (shouldSampleProbe(pd, idx, eye_pos, s.automatic))
                    {
                        s.index[s.count++] = clamp(idx, 0, 255);
                    }
                }
                break;
            }
        }
    }
    // then sampled with the automatic class allowed, the default probe appended
    s.automatic = true;
    if (s.count < kRefSampleCount)
    {
        s.index[s.count++] = 0;
    }
    return s;
}

/// The water program's colour for opaque water (applyWaterFogViewLinear of white 2048 m along the view): deep water's
/// body, for a viewer at `start` looking along dir, linear.
inline float3 waterBody(constant RTFrameConstants& k, float3 start, float3 dir)
{
    // getWaterFogViewNoClip with the plane's normal up and the viewer `above` metres over it
    const float es = max(-dir.z, 1e-6);
    const float above = start.z - k.waterHeight;
    const float e0 = max(-above, 0.0);
    const float3 int_v = above > 0.0 ? dir * (above / es) : float3(0.0);
    const float l = max(length(dir * 2048.0 - int_v), 0.1);
    const float kd = max(k.waterFog.w, 0.0);
    const float ks = k.waterSurface.w;
    const float F = 0.98;
    const float t1 = -kd * pow(F, ks * e0);
    const float t2 = max(kd + ks * es, 1e-6);
    const float t3 = pow(F, t2 * l) - 1.0;
    const float L = pow(clamp(t1 / t2 * t3, 0.0, 1.0), 1.0 / 1.7);
    const float D = pow(F, l * kd);
    return float3(D) + srgbToLinear(k.waterFog.rgb) * L;
}

/// A ray that met the water plane from above at P (scene space), travelling dir from `start`: the light Linden's water
/// program gives a flat, opaque surface there. unfolded as shadeHit's.
inline HitLight shadeWaterHit(constant RTFrameConstants& k, constant RTSceneArgs& scene,
                              instance_acceleration_structure accel, FunctionTable functions,
                              device atomic_uint* counters, device const RTProbeData& pd, thread const HitTextures& t,
                              float3 P, float3 start, float3 dir, float3 unfolded, uint pixel, uint ray_index)
{
    const float3 up = float3(0.0, 0.0, 1.0);
    HitLight out;
    out.direct = float3(0.0);
    out.weight = float3(0.0);
    out.probe = float3(0.0);
    out.lamps = float3(0.0);
    out.finalScale = 1.0;
    out.share = 1.0;
    out.bounce = true;
    out.answered = false;
    out.reason = RT_REASON_WATER;
    out.N = up;
    out.rough = saturate(k.waterSurface.z);
    out.glow = 0.0;
    if (!(dir.z < 0.0) || !(start.z > k.waterHeight))
    {
        return out; // met from below: nothing
    }

    // calculateFresnelFactors with every wave normal up: df3's three terms alike, df2 = (their sum, the scaled one)
    const float f = max(dir.z * k.waterSurface.x + k.waterSurface.y, 0.0);
    const float df2x = 3.0 * f * f;
    const float df2y = f;
    const float reflect_mix = min(df2x, 1.0);

    // the water's probes in the mirror direction about the flat surface (doProbeSample: reflect(pos, norm)), at the
    // level the water's roughness gives
    const float3 Pe = eyePoint(k, P);
    const float3 look = normalize(eyeVector(k, dir));
    const float3 up_eye = normalize(eyeVector(k, up));
    const float3 refl = normalize(reflect(look, up_eye));
    const ProbeSet probes = waterProbeSet(k, pd, Pe);
    out.probe = sampleProbeSet(k, pd, t, probes, Pe, refl, out.rough * k.maxProbeLod, false, float3(0.0));

    // the sun's glint: pbrPunctual with metallic 1 and the water's highlight colour, normal up, lit by the sky's
    // sunlit as calcAtmosphericVarsLinear gives it (no classic boost) and the drawn sun shadow
    const float3 light_dir = normalize(k.sunDirection.xyz);
    float3 sunlit, amblit;
    hitSkyLight(k, up, light_dir, sunlit, amblit);
    if (k.classicMode > 0u)
    {
        sunlit /= 1.35;
    }
    const bool need_shadow = k.shadeTerm == 0u || k.shadeTerm == 3u;
    float shadow = need_shadow ? hitShadow(k, scene, accel, functions, counters, P, up, length(Pe), unfolded,
                                           dot(up, light_dir), false, pixel, ray_index)
                               : 1.0;
    shadow = mix(shadow, 1.0, k.shadowLift);
    float3 diffuse_colour, specular_colour;
    calcDiffuseSpecular(srgbToLinear(k.waterLight.rgb), 1.0, diffuse_colour, specular_colour);
    float nl = 0.0;
    float3 diff = float3(0.0);
    float3 spec = float3(0.0);
    pbrPunctual(diffuse_colour, specular_colour, out.rough, up, -dir, light_dir, nl, diff, spec);
    const float3 punctual = clamp(nl * (diff + spec), float3(0.0), float3(10.0)) * sunlit * shadow;

    // colour = mix(body, radiance x df2.y, min(1, df2.x)) + punctual
    out.direct = waterBody(k, start, dir) * (1.0 - reflect_mix) + punctual;
    out.weight = float3(df2y * reflect_mix);
    if (all(isfinite(out.direct)) && all(isfinite(out.probe)))
    {
        out.answered = true;
        out.reason = RT_REASON_ANSWERED;
    }
    else
    {
        out.reason = RT_REASON_NOT_SHADEABLE;
    }
    return out;
}
} // namespace luminous_rt

#endif // LUMINOUS_RT_WATER_HIT_H

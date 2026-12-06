/**
 * @file luminousAirUpF.glsl
 * @brief Photo mode: volumetric light drawn at half size, onto the frame.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Luminous Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on Second Life Viewer Source Code, Copyright (C) 2007, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

/*[EXTRA_CODE_HERE]*/

// The half-size volumetric light added onto the frame through bloom's tent
// (luminousBloomUpF: a 3 x 3 tent of bilinear taps half a texel apart, here
// as its weights over the 4 x 4 half-size texels round the pixel), each texel
// also weighed by how near the distance its march saw (its alpha, written by
// luminousVolumetricLightF.glsl) is to the pixel's. So
// the haze marched past an avatar to the sky does not reach over her outline
// in the coarse steps of the half-size grid, nor her short march onto the sky.
// Where no texel in reach saw anything as near (a strand thinner than a
// texel), the texel nearest in distance. Drawn with additive blending, alpha
// left alone.

out vec4 frag_color;

uniform sampler2D diffuseRect; // the half-size light, read texel by texel; alpha the distance its march saw
uniform sampler2D depthMap;
uniform mat4 inv_proj;
uniform vec2 luminous_half_size;
uniform float luminous_far;    // beyond this every distance marches the same air (metres)

in vec2 vary_fragcoord;

// The pixel's own distance: getPosition's at tc, no farther than luminous_far.
float luminousAirDistance(vec2 tc)
{
    float d = texture(depthMap, tc).r;
    vec4 p = inv_proj * vec4(tc * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
    return min(length(p.xyz / p.w), luminous_far);
}

// The tent's weight of a texel whose centre is x texels away, along one axis.
float luminousTent(float x)
{
    x = abs(x);
    return 0.25 * max(0.0, 1.0 - abs(x - 0.5)) + 0.5 * max(0.0, 1.0 - x) + 0.25 * max(0.0, 0.5 - x);
}

void main()
{
    vec2 tc = vary_fragcoord.xy;
    float here = luminousAirDistance(tc);
    vec2 at = tc * luminous_half_size - 0.5;
    vec2 base = floor(at);
    vec2 f = at - base;

    vec3 sum = vec3(0.0);
    float total = 0.0;
    vec3 closest = vec3(0.0);
    float closest_gap = 1e20;
    for (int y = -1; y <= 2; ++y)
    {
        float ky = luminousTent(float(y) - f.y);
        for (int x = -1; x <= 2; ++x)
        {
            float k = luminousTent(float(x) - f.x) * ky;
            if (k <= 0.0)
            {
                continue;
            }
            vec2 texel = clamp(base + vec2(x, y), vec2(0.0), luminous_half_size - 1.0);
            vec4 t = texelFetch(diffuseRect, ivec2(texel), 0);
            float there = min(t.a, luminous_far);
            // a tenth off counts e^-1 of the tent's weight, a third off almost nothing
            float gap = abs(there - here) / max(min(there, here), 1e-3);
            vec3 c = t.rgb;
            float w = k * exp(-gap * gap * 100.0);
            sum += c * w;
            total += w;
            if (gap < closest_gap)
            {
                closest_gap = gap;
                closest = c;
            }
        }
    }
    frag_color = vec4(total > 1e-5 ? sum / total : closest, 1.0);
}

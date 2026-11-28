/**
 * @file class1\deferred\pbralphaF.glsl
 *
 * $LicenseInfo:firstyear=2022&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2022, Linden Research, Inc.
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

#ifndef IS_HUD

uniform sampler2D diffuseMap;  //always in sRGB space
uniform sampler2D bumpMap;
uniform sampler2D emissiveMap;
uniform sampler2D specularMap; // PBR: Packed: Occlusion, Metal, Roughness

uniform float metallicFactor;
uniform float roughnessFactor;
uniform vec3 emissiveColor;

#if defined(HAS_SUN_SHADOW) || defined(HAS_SSAO)
uniform sampler2D lightMap;
#endif

uniform int sun_up_factor;
uniform vec3 sun_dir;
uniform vec3 moon_dir;
uniform int classic_mode;

out vec4 frag_color;

in vec3 vary_fragcoord;

#ifdef HAS_SUN_SHADOW
  uniform vec2 screen_res;
#endif

in vec3 vary_position;

in vec2 base_color_texcoord;
in vec2 normal_texcoord;
in vec2 metallic_roughness_texcoord;
in vec2 emissive_texcoord;

in vec4 vertex_color;

in vec3 vary_normal;
in vec3 vary_tangent;
flat in float vary_sign;


#ifdef HAS_ALPHA_MASK
uniform float minimum_alpha; // PBR alphaMode: MASK, See: mAlphaCutoff, setAlphaCutoff()
#endif

// Lights
// See: LLRender::syncLightState()
uniform vec4 light_position[8];
uniform vec3 light_direction[8]; // spot direction
uniform vec4 light_attenuation[8]; // linear, quadratic, is omni, unused, See: LLPipeline::setupHWLights() and syncLightState()
uniform vec3 light_diffuse[8];
uniform vec2 light_deferred_attenuation[8]; // light size and falloff

vec3 srgb_to_linear(vec3 c);
vec3 linear_to_srgb(vec3 c);

void calcAtmosphericVarsLinear(vec3 inPositionEye, vec3 norm, vec3 light_dir, out vec3 sunlit, out vec3 amblit, out vec3 atten, out vec3 additive);
vec4 applySkyAndWaterFog(vec3 pos, vec3 additive, vec3 atten, vec4 color);

void calcHalfVectors(vec3 lv, vec3 n, vec3 v, out vec3 h, out vec3 l, out float nh, out float nl, out float nv, out float vh, out float lightDist);
float calcLegacyDistanceAttenuation(float distance, float falloff);
float sampleDirectionalShadow(vec3 pos, vec3 norm, vec2 pos_screen);
void sampleReflectionProbes(inout vec3 ambenv, inout vec3 glossenv,
        vec2 tc, vec3 pos, vec3 norm, float glossiness, bool transparent, vec3 amblit_linear);

void mirrorClip(vec3 pos);
void waterClip(vec3 pos);

void calcDiffuseSpecular(vec3 baseColor, float metallic, inout vec3 diffuseColor, inout vec3 specularColor);

vec3 pbrBaseLight(vec3 diffuseColor,
                  vec3 specularColor,
                  float metallic,
                  vec3 pos,
                  vec3 norm,
                  float perceptualRoughness,
                  vec3 light_dir,
                  vec3 sunlit,
                  float scol,
                  vec3 radiance,
                  vec3 irradiance,
                  vec3 colorEmissive,
                  float ao,
                  vec3 additive,
                  vec3 atten);

vec3 pbrCalcPointLightOrSpotLight(vec3 diffuseColor, vec3 specularColor,
                    float perceptualRoughness,
                    float metallic,
                    vec3 n, // normal
                    vec3 p, // pixel position
                    vec3 v, // view vector (negative normalized pixel position)
                    vec3 lp, // light position
                    vec3 ld, // light direction (for spotlights)
                    vec3 lightColor,
                    float lightSize, float falloff, float is_pointlight, float ambiance);

#if defined(HAS_SKIN) && defined(LUMINOUS_ALPHA_SORT)
// <Luminous> Alpha sorting in a render's frame of several: worn see-through
// pixels drawn solid or not at all, with their depth, by a threshold that steps
// evenly through the frames from an offset of the pixel's own -- so the
// frames' average is the alpha, and every layer sorts by depth, pixel by
// pixel (LLDrawPoolAlpha, LuminousPhotoMode::alphaSortStep).
uniform float luminous_alpha_step; // (frame + 0.5) / frames; 0 or below off (unset is 0)
// This draw's own number, 0-1, and the triangle's: layers over each other --
// two worn objects, drawn apart or, sharing a texture, in one draw -- get
// thresholds of their own, so that each layer counts. With one threshold for
// all, a pixel's layers come or go together and count as one, and two layers
// of body hair come out fainter than in Second Life.
uniform float luminous_alpha_seed;
// The render's two passes: 0 what covers at least half, by its coverage;
// 1 the faint parts, blended, behind the first and with no depth of their
// own (LLDrawPoolAlpha::renderPostDeferred).
uniform float luminous_alpha_faint;
float luminousCoverage(float alpha)
{
    if (luminous_alpha_step <= 0.0)
    {
        return alpha;
    }
    if ((alpha < 0.5) != (luminous_alpha_faint > 0.5))
    {
        discard; // the other pass's
    }
    if (luminous_alpha_faint > 0.5)
    {
        return alpha;
    }
    float layer = luminous_alpha_seed + float(gl_PrimitiveID & 4095) * 0.000244140625;
    vec3 p3 = fract(vec3(gl_FragCoord.xyx) * 0.1031 + layer * vec3(17.31, 31.17, 23.71));
    p3 += dot(p3, p3.yzx + 33.33);
    float offset = fract((p3.x + p3.y) * p3.z);
    if (alpha <= fract(offset + luminous_alpha_step))
    {
        discard;
    }
    return 1.0;
}
#endif // </Luminous>

#if defined(HAS_SKIN) && defined(LUMINOUS_ALPHA_SORT_HASH)
// <Luminous> Alpha sorting as above where the triangle's own number is not
// used (Metal). A layer's threshold is told apart from another's by where the
// fragment lies on it: its texture coordinate and its depth, each in cells
// about a pixel across, taken where the pixel lies in the render's unshifted
// frame -- the frame's sub-pixel shift taken back along the derivatives -- so
// that a pixel of a layer keeps its threshold in every frame and the frames
// still step evenly through it. Layers within a cell of each other in both
// (copies of one mesh pushed out a little, with the same texture
// coordinates, in one draw) share a threshold and count as one; layers in
// different draws never do (luminous_alpha_seed).
uniform float luminous_alpha_step; // (frame + 0.5) / frames; 0 or below off (unset is 0)
uniform float luminous_alpha_seed; // this draw's own number, 0-1
uniform float luminous_alpha_faint; // the render's second pass: the faint parts, blended
uniform vec2 luminous_alpha_jitter; // this frame's shift of the picture in pixels (unset is 0)
float luminousCellHash(vec3 cell)
{
    vec3 p3 = fract(mod(cell, 4096.0) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
// The layer's number, 0-1: at the top of main, before anything is discarded,
// as it takes derivatives.
float luminousCoverageLayer(vec2 uv, float depth)
{
    if (luminous_alpha_step <= 0.0)
    {
        return 0.0;
    }
    vec2 uv_x = dFdx(uv);
    vec2 uv_y = dFdy(uv);
    float depth_x = dFdx(depth);
    float depth_y = dFdy(depth);
    vec2 uv_c = uv + uv_x * luminous_alpha_jitter.x + uv_y * luminous_alpha_jitter.y;
    float depth_c = depth + depth_x * luminous_alpha_jitter.x + depth_y * luminous_alpha_jitter.y;
    // a pixel's step in each, rounded up to a power of two so that it is the
    // same from frame to frame
    float uv_step = max(max(abs(uv_x.x) + abs(uv_y.x), abs(uv_x.y) + abs(uv_y.y)), 1.0 / 65536.0);
    float depth_step = max(abs(depth_x) + abs(depth_y), max(abs(depth_c), 0.01) / 4096.0);
    uv_step = exp2(ceil(log2(uv_step)));
    depth_step = exp2(ceil(log2(depth_step)));
    return luminousCellHash(vec3(floor(uv_c / uv_step), floor(depth_c / depth_step)));
}
float luminousCoverage(float alpha, float layer_number)
{
    if (luminous_alpha_step <= 0.0)
    {
        return alpha;
    }
    if ((alpha < 0.5) != (luminous_alpha_faint > 0.5))
    {
        discard; // the other pass's
    }
    if (luminous_alpha_faint > 0.5)
    {
        return alpha;
    }
    float layer = luminous_alpha_seed + layer_number;
    vec3 p3 = fract(vec3(gl_FragCoord.xyx) * 0.1031 + layer * vec3(17.31, 31.17, 23.71));
    p3 += dot(p3, p3.yzx + 33.33);
    float offset = fract((p3.x + p3.y) * p3.z);
    if (alpha <= fract(offset + luminous_alpha_step))
    {
        discard;
    }
    return 1.0;
}
#endif // </Luminous>

void main()
{
#if defined(HAS_SKIN) && defined(LUMINOUS_ALPHA_SORT_HASH)
    float luminous_layer = luminousCoverageLayer(base_color_texcoord.xy, -vary_position.z); // <Luminous/> before any discard
#endif
    mirrorClip(vary_position);

    vec3 color = vec3(0,0,0);

    vec3  light_dir   = (sun_up_factor == 1) ? sun_dir : moon_dir;
    vec3  pos         = vary_position;

    waterClip(pos);

    vec4 basecolor = texture(diffuseMap, base_color_texcoord.xy).rgba;
    basecolor.rgb = srgb_to_linear(basecolor.rgb);
#ifdef HAS_ALPHA_MASK
    if (basecolor.a < minimum_alpha)
    {
        discard;
    }
#endif

    vec3 col = vertex_color.rgb * basecolor.rgb;

    vec3 vNt = texture(bumpMap, normal_texcoord.xy).xyz*2.0-1.0;
#ifdef LUMINOUS_NORMAL_Z_REBUILD
    // <Luminous> Metal with texture compression: Z from X and Y (a BC5 normal map stores only those)
    vNt.z = sqrt(max(0.0, 1.0 - dot(vNt.xy, vNt.xy)));
#endif
    float sign = vary_sign;
    vec3 vN = vary_normal;
    vec3 vT = vary_tangent.xyz;

    vec3 vB = sign * cross(vN, vT);
    vec3 norm = normalize( vNt.x * vT + vNt.y * vB + vNt.z * vN );

    norm *= gl_FrontFacing ? 1.0 : -1.0;

    float scol = 1.0;
    vec3 sunlit;
    vec3 amblit;
    vec3 additive;
    vec3 atten;
    calcAtmosphericVarsLinear(pos.xyz, norm, light_dir, sunlit, amblit, additive, atten);
    if (classic_mode > 0)
        sunlit *= 1.35;
    vec3 sunlit_linear = sunlit;

    vec2 frag = vary_fragcoord.xy/vary_fragcoord.z*0.5+0.5;

#ifdef HAS_SUN_SHADOW
    scol = sampleDirectionalShadow(pos.xyz, norm.xyz, frag);
#endif

    vec3 orm = texture(specularMap, metallic_roughness_texcoord.xy).rgb; //orm is packed into "emissiveRect" to keep the data in linear color space

    float perceptualRoughness = orm.g * roughnessFactor;
    float metallic = orm.b * metallicFactor;
    float ao = orm.r;

    // emissiveColor is the emissive color factor from GLTF and is already in linear space
    vec3 colorEmissive = emissiveColor;
    // emissiveMap here is a vanilla RGB texture encoded as sRGB, manually convert to linear
    colorEmissive *= srgb_to_linear(texture(emissiveMap, emissive_texcoord.xy).rgb);

    // PBR IBL
    float gloss      = 1.0 - perceptualRoughness;
    vec3  irradiance = amblit;
    vec3  radiance  = vec3(0);
    sampleReflectionProbes(irradiance, radiance, vary_position.xy*0.5+0.5, pos.xyz, norm.xyz, gloss, true, amblit);

    vec3 diffuseColor = vec3(0.0);
    vec3 specularColor = vec3(0.0);
    calcDiffuseSpecular(col.rgb, metallic, diffuseColor, specularColor);

    vec3 v = -normalize(pos.xyz);

    color = pbrBaseLight(diffuseColor, specularColor, metallic, v, norm.xyz, perceptualRoughness, light_dir, sunlit_linear, scol, radiance, irradiance, colorEmissive, ao, additive, atten);

    vec3 light = vec3(0);

    // Punctual lights
#define LIGHT_LOOP(i) light += pbrCalcPointLightOrSpotLight(diffuseColor, specularColor, perceptualRoughness, metallic, norm.xyz, pos.xyz, v, light_position[i].xyz, light_direction[i].xyz, light_diffuse[i].rgb, light_deferred_attenuation[i].x, light_deferred_attenuation[i].y, light_attenuation[i].z, light_attenuation[i].w);

    LIGHT_LOOP(1)
    LIGHT_LOOP(2)
    LIGHT_LOOP(3)
    LIGHT_LOOP(4)
    LIGHT_LOOP(5)
    LIGHT_LOOP(6)
    LIGHT_LOOP(7)

    color.rgb += light.rgb;

    color.rgb = applySkyAndWaterFog(pos.xyz, additive, atten, vec4(color, 1.0)).rgb;

    float a = basecolor.a*vertex_color.a;
    float final_scale = 1;
    if (classic_mode > 0)
        final_scale = 1.1;
#if defined(HAS_SKIN) && defined(LUMINOUS_ALPHA_SORT)
    a = luminousCoverage(a); // <Luminous/>
#endif
#if defined(HAS_SKIN) && defined(LUMINOUS_ALPHA_SORT_HASH)
    a = luminousCoverage(a, luminous_layer); // <Luminous/>
#endif
    frag_color = max(vec4(color.rgb * final_scale,a), vec4(0));
}

#else

uniform sampler2D diffuseMap;  //always in sRGB space
uniform sampler2D emissiveMap;

uniform vec3 emissiveColor;

out vec4 frag_color;

in vec3 vary_position;

in vec2 base_color_texcoord;
in vec2 emissive_texcoord;

in vec4 vertex_color;

#ifdef HAS_ALPHA_MASK
uniform float minimum_alpha; // PBR alphaMode: MASK, See: mAlphaCutoff, setAlphaCutoff()
#endif

vec3 srgb_to_linear(vec3 c);
vec3 linear_to_srgb(vec3 c);


void main()
{
    vec3 color = vec3(0,0,0);

    vec3  pos         = vary_position;

    vec4 basecolor = texture(diffuseMap, base_color_texcoord.xy).rgba;
    basecolor.rgb = srgb_to_linear(basecolor.rgb);
#ifdef HAS_ALPHA_MASK
    if (basecolor.a < minimum_alpha)
    {
        discard;
    }
#endif

    color = vertex_color.rgb * basecolor.rgb;

    // emissiveColor is the emissive color factor from GLTF and is already in linear space
    vec3 colorEmissive = emissiveColor;
    // emissiveMap here is a vanilla RGB texture encoded as sRGB, manually convert to linear
    colorEmissive *= srgb_to_linear(texture(emissiveMap, emissive_texcoord.xy).rgb);


    float a = basecolor.a*vertex_color.a;
    color += colorEmissive;

    color = linear_to_srgb(color);
    frag_color = max(vec4(color.rgb,a), vec4(0));
}

#endif

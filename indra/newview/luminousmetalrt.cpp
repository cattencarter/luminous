/**
 * @file luminousmetalrt.cpp
 * @brief Luminous: traced reflections in renders on Metal: the kernels, the per-frame pass and the join with the lighting.
 *
 * $LicenseInfo:firstyear=2026&license=fsviewerlgpl$
 * Luminous Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on the Phoenix Firestorm Viewer, Copyright (C) 2026,
 * The Phoenix Firestorm Project, Inc.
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
 * http://www.firestormviewer.org
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "luminousmetalrt.h"

#include "llenvironment.h"
#include "llglslshader.h"
#include "llnativeprogram.h"
#include "llreflectionmapmanager.h"
#include "llrender.h"
#include "llrendertarget.h"
#include "llrhi.h"
#include "llrhiraytrace.h"
#include "llsettingswater.h"
#include "llshadermgr.h"
#include "llstartup.h"
#include "lluri.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llviewernetwork.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llvovolume.h"
#include "llworld.h"
#include "luminousmetal.h"
#include "luminousmetalparams.h"
#include "luminousphotomode.h"
#include "luminousrtlife.h"
#include "luminousrtscene.h"
#include "pipeline.h"

#include "app_settings/shaders/metal/luminous/rt/rtshared.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <vector>

extern bool gCubeSnapshot;

static_assert(sizeof(LLReflectionMapManager::ReflectionProbeData) == sizeof(RTProbeData),
              "RTProbeData must be the reflection probes' uniform block byte for byte");

// A traced frame, on the ray-tracing queue between the G-buffer and the lighting (all of it in CPU-waited batches,
// so the lighting reads the result with nothing in flight):
// - batch 0: luminous_rt_clear over the frame (the result to no answer, the pixel information, the debug view and
//   the counters), with luminous_rt_classify when no check runs first;
// - the check: luminous_rt_check over the core's pixels in batches, then its counts decide whether the render goes
//   on traced (warm-up frames send no reflection rays);
// - the reflection: luminous_rt_classify writes one entry per pixel that sends rays, luminous_rt_classify_water one
//   more per pixel whose view ray meets the water plane within the reach, then the entries in batches, each batch
//   luminous_rt_trace, luminous_rt_shade and luminous_rt_resolve;
// - with the bounce filter (LuminousRTBounceFilter, bounces on, the whole hit shading): luminous_rt_bounce_filter over
//   the entries in batches, after the last resolve, writing the result in place;
// - luminous_rt_debug for the views made from the pass's own data.
// The lighting (softenLightF.glsl, LUMINOUS_RT) mixes the result in where the probes' radiance is read, the water
// (waterF.glsl, LUMINOUS_RT) the water's result where it reads its probes; frames that were not traced bind a 1x1
// stand-in with luminous_rt.x = 0.

namespace LuminousRT
{
namespace
{
using namespace LL::RHI;
namespace RT = LL::RHI::RayTrace;

constexpr char MANIFEST[] = "luminous/rt/programs.json";
constexpr char LIBRARY[] = "rt";
constexpr char KERNEL_CLEAR[] = "luminous_rt_clear";
constexpr char KERNEL_CLASSIFY[] = "luminous_rt_classify";
constexpr char KERNEL_CLASSIFY_WATER[] = "luminous_rt_classify_water";
constexpr char KERNEL_CHECK[] = "luminous_rt_check";
constexpr char KERNEL_CHECK_SOLID[] = "luminous_rt_check_solid";
constexpr char KERNEL_TRACE[] = "luminous_rt_trace";
constexpr char KERNEL_SHADE[] = "luminous_rt_shade";
constexpr char KERNEL_RESOLVE[] = "luminous_rt_resolve";
constexpr char KERNEL_BOUNCE_FILTER[] = "luminous_rt_bounce_filter";
constexpr char KERNEL_DEBUG[] = "luminous_rt_debug";
constexpr char FUNCTION_MASKED[] = "luminous_rt_alpha_masked";
constexpr char FUNCTION_BLENDED[] = "luminous_rt_alpha_blended";
constexpr char VERTEX_FULLSCREEN[] = "luminous_fullscreen_vs";
constexpr char FRAGMENT_VIEW[] = "luminous_rt_view_fs";

constexpr U32 GROUP_2D = 8;    // 8 x 8 threads for the kernels over pixels
constexpr U32 GROUP_1D = 64;   // for the kernels over entries
constexpr U32 FIRST_BATCH = 32768;
constexpr U32 MAX_BATCH = 1u << 17; // entries a batch holds at most: the hit and result buffers' size
constexpr U32 FILTER_BATCH = 1u << 21; // entries a batch of the bounce filter covers at most
constexpr F32 MIN_WEIGHT = 1.f / 255.f;
constexpr F32 START_BIAS = 0.003f;           // metres off the surface at the eye
constexpr F32 START_BIAS_PER_METRE = 0.001f; // and more per metre away (depth precision)
constexpr F32 RIGGED_START = 0.02f;          // more on rigged faces: layered shells
constexpr U32 TEST_SPIN = 1u << 30;          // LuminousRTTestFail 3: turns enough to pass the GPU's time limit
constexpr U32 FORWARD_LIGHTS = 6;            // the local lights a forward pass takes (setupHWLights: units 2-7)
constexpr U32 MAX_BOUNCES = 3;               // the shade kernel's bounce stack
constexpr F32 WATER_TOP = 1024.f;            // no water is drawn with the camera at or above it
constexpr F32 WATER_HEIGHT_TOLERANCE = 0.01f; // regions whose water stands closer than this share one plane
constexpr F32 WATER_FOG_LIGHT_CLAMP = 0.3f;  // the water fog's least light height (LLSettingsVOWater's own)

// Kernels: loaded on the tracer they went to; a device release lets go of them with the tracer.
RT::Tracer* sKernelsOn = nullptr;
bool sReleaseHooked = false; // onDeviceRelease is hooked (hookDeviceRelease)

// Render-size targets and the batch buffers.
Ref<Texture> sResult;  // RGBA16F: rgb the traced radiance times its share, a the share
Ref<Texture> sInfo;    // R8Uint: RT_PIXEL_* bits
Ref<Texture> sDebug;   // RGBA16F, render size while a view is on, else 1x1
Ref<Texture> sGlow;    // R8Unorm: the glow mirrored things give a pixel, for the glow extract
Ref<Texture> sWater;   // RGBA16F, render size while water rays are possible, else 1x1: the water plane's reflection
Ref<Texture> sBounce;       // RGBA16F, render size while the bounce filter runs, else 1x1: the bounce part and its factor
Ref<Texture> sBounceHit;    // RGBA16F, as sBounce: the first hit's offset and its blur
Ref<Texture> sBounceSurface; // R32Uint, as sBounce: the first hit's normal and roughness
Ref<Buffer> sEntries;  // RTPixelEntry per core pixel
Ref<Buffer> sHits;     // RTHit per batch slot
Ref<Buffer> sResults;  // RTRayResult per batch slot
Ref<Buffer> sCounters; // RTCounters
Ref<Buffer> sCulprits; // uint per instance: the check's nearer pixels, then its farther ones
U32 sCulpritWords = 0; // the culprit buffer's length in words
U32 sCulpritUsed = 0;  // of them this frame's: 2 x its instances
U32 sWidth = 0;
U32 sHeight = 0;
U32 sEntryCapacity = 0;
bool sDebugFull = false;
bool sWaterFull = false; // sWater is render size and the entries hold a second one a core pixel
bool sBounceFull = false; // the bounce filter's targets are render size

Ref<Texture> sNone;    // the 1x1 stand-in, (0, 0, 0, 0): no answer anywhere
bool sTraced = false;  // this frame's result holds traced reflections
bool sWaterTraced = false; // and its water result the water plane's
bool sDebugDrawn = false;
U64 sFrame = ~0ull;    // LuminousMetal::context().frame of the traced frame

LLNativeProgram sView; // the debug view's draw; loaded only while a view is on
bool sViewLoaded = false;

RTDispatchConstants sDispatch{}; // the bytes every dispatch of the batch being made reads
U32 sTestBatches = 0;            // LuminousRTTestFail 2, 11-13: batches counted since frame 0 of the render or the piece
const ShadeInputs* sShade = nullptr; // the traced frame's probe system and lookups, during drawTracedReflections

/// Points sShade at the caller's inputs for the length of one drawTracedReflections.
struct ShadeScope
{
    explicit ShadeScope(const ShadeInputs& in) { sShade = &in; }
    ~ShadeScope() { sShade = nullptr; }
    ShadeScope(const ShadeScope&) = delete;
    ShadeScope& operator=(const ShadeScope&) = delete;
};

U32 debugView()
{
    static LLCachedControl<U32> view(gSavedSettings, "LuminousRTDebugView", 0);
    return std::min((U32)view, (U32)RT_VIEW_LAST);
}

bool optionOn()
{
    static LLCachedControl<bool> on(gSavedSettings, "LuminousRTReflections", false);
    return on;
}

/// The bounce filter runs: LuminousRTBounceFilter, bounce rays on and the whole hit shading (a test view of one term
/// is left as traced). Decides the filter's targets and its bytes a pixel.
bool bounceFilterOn()
{
    static LLCachedControl<bool> filter(gSavedSettings, "LuminousRTBounceFilter", true);
    static LLCachedControl<U32> bounces(gSavedSettings, "LuminousRTBounces", 3);
    static LLCachedControl<U32> shade_term(gSavedSettings, "LuminousRTShadeTerm", 0);
    return filter && (U32)bounces > 0 && (U32)shade_term == 0;
}

bool viewRunsCheck(U32 view)
{
    return (view >= RT_VIEW_DEPTH_AGREEMENT && view <= RT_VIEW_FACE_COLOUR) || view == RT_VIEW_RIGGED;
}

/// The water is drawn this frame: water on and the camera below 1024 m (LLDrawPoolWater::getNumPostDeferredPasses).
bool waterDrawn()
{
    return gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_WATER) &&
           LLViewerCamera::getInstance()->getOrigin().mV[VZ] < WATER_TOP;
}

/// Pixels may send rays from the water plane: the water is drawn, the camera is above it and they are not left out.
/// Decides the water's result texture and the second entry a pixel.
bool waterPossible()
{
    static LLCachedControl<U32> leave_out(gSavedSettings, "LuminousRTLeaveOut", 0);
    return ((U32)leave_out & RT_LEAVE_WATER) == 0u && waterDrawn() && !LLViewerCamera::getInstance()->cameraUnderWater();
}

void onDeviceRelease()
{
    releaseTargets();
    sNone = nullptr;
    sView.release();
    sViewLoaded = false;
    sKernelsOn = nullptr;
}

/// Hooks onDeviceRelease to the viewer's device release, once. Called before any of the statics above first takes
/// what the device made (the stand-in, the targets, the culprit buffer, the kernels), so none of them is left for
/// static destruction after the device has gone.
void hookDeviceRelease()
{
    if (!sReleaseHooked)
    {
        sReleaseHooked = true;
        onViewerDeviceRelease(onDeviceRelease);
    }
}

template <typename T> std::span<const std::byte> bytesOf(const T& value)
{
    return std::as_bytes(std::span<const T, 1>(&value, 1));
}

Ref<Texture> makeTexture(Device& device, U32 width, U32 height, Format format, const char* name)
{
    TextureDesc desc;
    desc.type = TextureType::Tex2D;
    desc.format = format;
    desc.width = std::max(width, 1U);
    desc.height = std::max(height, 1U);
    desc.usage = TEXTURE_SAMPLED | TEXTURE_STORAGE;
    return device.createTexture(desc, name);
}

/// The render-size targets and the buffers, made when the size, the core, the debug view, the water or the bounce
/// filter changes. With water the water's result is render size and the entries hold two a core pixel; with the
/// bounce filter its three targets are render size.
bool targets(Device& device, U32 width, U32 height, U32 core_pixels, bool debug_full, bool water, bool bounce_filter)
{
    const U32 entries = water ? 2 * core_pixels : core_pixels;
    if (sResult.notNull() && sWidth == width && sHeight == height && sEntryCapacity >= entries &&
        sDebugFull == debug_full && sWaterFull == water && sBounceFull == bounce_filter)
    {
        return true;
    }
    hookDeviceRelease();
    releaseTargets();
    sResult = makeTexture(device, width, height, Format::RGBA16Float, "luminous rt result");
    sInfo = makeTexture(device, width, height, Format::R8Uint, "luminous rt pixel info");
    sDebug = debug_full ? makeTexture(device, width, height, Format::RGBA16Float, "luminous rt debug")
                        : makeTexture(device, 1, 1, Format::RGBA16Float, "luminous rt debug none");
    sGlow = makeTexture(device, width, height, Format::R8Unorm, "luminous rt glow");
    sWater = water ? makeTexture(device, width, height, Format::RGBA16Float, "luminous rt water")
                   : makeTexture(device, 1, 1, Format::RGBA16Float, "luminous rt water none");
    const U32 bw = bounce_filter ? width : 1;
    const U32 bh = bounce_filter ? height : 1;
    sBounce = makeTexture(device, bw, bh, Format::RGBA16Float, "luminous rt bounce");
    sBounceHit = makeTexture(device, bw, bh, Format::RGBA16Float, "luminous rt bounce hit");
    sBounceSurface = makeTexture(device, bw, bh, Format::R32Uint, "luminous rt bounce surface");
    const U64 slots = U64(MAX_BATCH) * RT_MAX_RAYS;
    sEntries = device.createBuffer({ std::max<U64>(entries, 1) * sizeof(RTPixelEntry), BUFFER_STORAGE, false }, {},
                                   "luminous rt entries");
    sHits = device.createBuffer({ slots * sizeof(RTHit), BUFFER_STORAGE, false }, {}, "luminous rt hits");
    sResults = device.createBuffer({ slots * sizeof(RTRayResult), BUFFER_STORAGE, false }, {}, "luminous rt ray results");
    sCounters = device.createBuffer({ sizeof(RTCounters), BUFFER_STORAGE, false }, {}, "luminous rt counters");
    if (sResult.isNull() || sInfo.isNull() || sDebug.isNull() || sGlow.isNull() || sWater.isNull() ||
        sBounce.isNull() || sBounceHit.isNull() || sBounceSurface.isNull() || sEntries.isNull() || sHits.isNull() ||
        sResults.isNull() || sCounters.isNull())
    {
        releaseTargets();
        return false;
    }
    sWidth = width;
    sHeight = height;
    sEntryCapacity = std::max(entries, 1U);
    sDebugFull = debug_full;
    sWaterFull = water;
    sBounceFull = bounce_filter;
    return true;
}

Texture* standIn()
{
    if (sNone.isNull())
    {
        if (Device* device = viewerDevice())
        {
            hookDeviceRelease();
            TextureDesc desc;
            desc.type = TextureType::Tex2D;
            desc.format = Format::RGBA16Float;
            desc.usage = TEXTURE_SAMPLED;
            sNone = device->createTexture(desc, "luminous rt none");
            if (sNone.notNull())
            {
                const F32 texel[4] = { 0.f, 0.f, 0.f, 0.f };
                PixelLayout layout;
                layout.components = PixelLayout::Components::RGBA;
                layout.type = PixelLayout::Type::F32;
                device->encoder().uploadTexture(sNone.get(), 0, 0, { 0, 0, 1, 1 }, layout,
                                                std::as_bytes(std::span<const F32>(texel)));
            }
        }
    }
    return sNone.get();
}

/// What the frame's constants hold, from this frame's camera as the G-buffer was drawn with it.
/// The sky's sunlit and amblit as calcAtmosphericVars gives them (before ambientLighting and linearising), which do
/// not depend on the position. Also the extinction per metre of the haze, its largest channel. `haze` gets the sky's
/// haze as the haze pass draws it (hazeF.glsl over calcAtmosphericVars) in RTFrameConstants' terms.
struct HazeTerms
{
    F32 extinction[4] = { 0.f, 0.f, 0.f, 0.f }; // rgb per metre, w max_y
    F32 base[4] = { 0.f, 0.f, 0.f, 0.f };       // rgb, w sky_hdr_scale
    F32 glow[4] = { 0.f, 0.f, 0.f, 0.f };       // rgb, w glow.x
    F32 lightNorm[4] = { 0.f, 0.f, 0.f, 0.f };  // xyz, w glow.z
};

void skyLight(bool sun_up, glm::vec3& sunlit, glm::vec3& amblit, F32& extinction, HazeTerms& haze)
{
    haze = HazeTerms();
    static LLCachedControl<bool> should_auto_adjust(gSavedSettings, "RenderSkyAutoAdjustLegacy", false);
    static LLCachedControl<F32> auto_adjust_ambient_scale(gSavedSettings, "RenderSkyAutoAdjustAmbientScale", 0.75f);
    static LLCachedControl<F32> auto_adjust_sun_color_scale(gSavedSettings, "RenderSkyAutoAdjustSunColorScale", 1.f);
    LLSettingsSky::ptr_t sky = LLEnvironment::instance().getCurrentSky();
    if (!sky)
    {
        sunlit = glm::vec3(0.f);
        amblit = glm::vec3(0.f);
        extinction = 0.f;
        return;
    }
    // LLSettingsVOSky::applySpecial's uniforms, then calcAtmosphericVars. The light's colour is the one
    // LLPipeline::bindDeferredShader gives the soften pass (it overrides applySpecial's): the sky's sun or moon colour
    // scaled down to a largest channel of 1 and clamped (setupHWLights), the sun's times the auto-adjust scale.
    const LLColor4& light_colour = sun_up ? gPipeline.mSunDiffuse : gPipeline.mMoonDiffuse;
    LLColor3 sun(light_colour.mV[0], light_colour.mV[1], light_colour.mV[2]);
    if (sun_up && should_auto_adjust && sky->canAutoAdjust())
    {
        sun = sun * (F32)auto_adjust_sun_color_scale;
    }
    LLColor3 ambient(sky->getTotalAmbient());
    if (sky->getReflectionProbeAmbiance() == 0.f && sky->canAutoAdjust() && should_auto_adjust)
    {
        ambient = ambient * (F32)auto_adjust_ambient_scale;
    }
    // the sun's light through the air above (hue and brightness by the light's height), as calcAtmosphericVars
    // dims sunlight_color before it becomes sunlit
    LLColor3 blue_density = sky->getBlueDensity();
    if (sky->getReflectionProbeAmbiance() == 0.f && sky->canAutoAdjust() && should_auto_adjust)
    {
        static LLCachedControl<F32> auto_adjust_blue_density_scale(gSavedSettings, "RenderSkyAutoAdjustBlueDensityScale", 1.f);
        blue_density = blue_density * (F32)auto_adjust_blue_density_scale;
    }
    const F32 air_depth = sky->getDensityMultiplier() * sky->getMaxY();
    const F32 above_horizon = 1.f / llmax(1e-6f, LLEnvironment::instance().getClampedLightNorm().mV[1]);
    for (U32 c = 0; c < 3; ++c)
    {
        sun.mV[c] *= expf(-(blue_density.mV[c] + sky->getHazeDensity() * 0.25f) * air_depth * above_horizon);
    }
    const F32 cloud_shadow = sky->getCloudShadow();
    sunlit = glm::vec3(sun.mV[0], sun.mV[1], sun.mV[2]);
    for (U32 c = 0; c < 3; ++c)
    {
        const F32 tmp = ambient.mV[c] + (1.f - ambient.mV[c]) * cloud_shadow * 0.5f;
        amblit[c] = powf(llmax(tmp, 0.f), 0.9f) * 0.57f;
    }
    // the haze pass's uniforms (LLSettingsVOSky::applySpecial, LLPipeline::bindDeferredShader's sun colour and
    // doAtmospherics' lightnorm), folded: additive = base + glow x pow(max(1 - haze_glow, 0.001) x glow.x, glow.z)
    // with the 0.25 and sun_moon_glow_factor of calcAtmosphericVars taken into base and glow
    LLColor3 blue_horizon = sky->getBlueHorizon();
    F32 hdr_scale = 1.f;
    if (sky->getReflectionProbeAmbiance() != 0.f)
    {
        hdr_scale = sqrtf(sky->getGamma()) * 2.f;
    }
    else if (sky->canAutoAdjust() && should_auto_adjust)
    {
        static LLCachedControl<F32> auto_adjust_hdr_scale(gSavedSettings, "RenderSkyAutoAdjustHDRScale", 2.f);
        static LLCachedControl<F32> auto_adjust_blue_horizon_scale(gSavedSettings, "RenderSkyAutoAdjustBlueHorizonScale", 1.f);
        hdr_scale = auto_adjust_hdr_scale;
        blue_horizon = blue_horizon * (F32)auto_adjust_blue_horizon_scale;
    }
    const F32 haze_density = sky->getHazeDensity();
    const F32 haze_horizon = sky->getHazeHorizon();
    const F32 glow_factor = sky->getSunMoonGlowFactor();
    const LLColor3 glow = sky->getGlow();
    const LLVector4 light_norm = LLEnvironment::instance().getClampedLightNorm();
    const F32 distance_scale = sky->getDensityMultiplier() * sky->getDistanceMultiplier();
    extinction = 0.f;
    for (U32 c = 0; c < 3; ++c)
    {
        const F32 combined = llmax(blue_density.mV[c] + haze_density, 1e-6f);
        const F32 blue_weight = blue_density.mV[c] / combined;
        const F32 haze_weight = haze_density / combined;
        const F32 cs = sun.mV[c] * (1.f - cloud_shadow);
        const F32 tmp_ambient = ambient.mV[c] + (1.f - ambient.mV[c]) * cloud_shadow * 0.5f;
        const F32 glow_colour = haze_horizon * haze_weight * cs;
        const F32 base = blue_horizon.mV[c] * blue_weight * (cs + tmp_ambient) + haze_horizon * haze_weight * tmp_ambient;
        haze.extinction[c] = combined * distance_scale;
        haze.base[c] = base + 0.25f * glow_factor * glow_colour;
        haze.glow[c] = glow_factor * glow_colour;
        haze.lightNorm[c] = light_norm.mV[c];
        extinction = llmax(extinction, haze.extinction[c]);
    }
    haze.extinction[3] = sky->getMaxY();
    haze.base[3] = hdr_scale;
    haze.glow[3] = glow.mV[0];
    haze.lightNorm[3] = glow.mV[2];
}

/// The water's constants: the plane at the camera region's height, its look as the water program draws it, and
/// whether its pixels send rays (water_targets: the water's result and entries were made) and rays that meet it are
/// shaded as water. One plane: where a region within the reach has its water at another height, neither.
void fillWater(const Life::FrameState& fs, bool water_targets)
{
    RTFrameConstants& k = sDispatch.frame;
    LLEnvironment& environment = LLEnvironment::instance();
    const F32 height = environment.getWaterHeight();
    const bool drawn = waterDrawn();
    k.waterHeight = height - fs.origin_agent.mV[VZ];
    k.hasWater = drawn ? 1.f : 0.f;
    k.waterRays = 0;
    k.waterHits = 0;
    sWaterTraced = false;
    LLSettingsWater::ptr_t pwater = environment.getCurrentWater();
    LLSettingsSky::ptr_t psky = environment.getCurrentSky();
    if (!drawn || !pwater || !psky)
    {
        return;
    }

    // the water program's fog, fresnel, roughness and fog light term (LLSettingsVOWater::applySpecial)
    const LLColor3 fog = pwater->getWaterFogColor();
    for (U32 c = 0; c < 3; ++c)
    {
        k.waterFog[c] = fog.mV[c];
    }
    k.waterFog[3] = pwater->getModifiedWaterFogDensity(false);
    const LLVector4 light_norm = environment.getClampedLightNorm();
    k.waterSurface[0] = pwater->getFresnelScale();
    k.waterSurface[1] = pwater->getFresnelOffset();
    k.waterSurface[2] = fmaxf(0.f, pwater->getBlurMultiplier()) * 2.f;
    k.waterSurface[3] = 1.f / llmax(light_norm.mV[VZ], WATER_FOG_LIGHT_CLAMP);
    // the highlight's colour as the water pool gives it (LLDrawPoolWater::renderPostDeferred), and the ripples' scale
    LLColor3 light_diffuse(0.f, 0.f, 0.f);
    if (environment.getIsSunUp())
    {
        light_diffuse += psky->getSunlightColor();
    }
    else if (environment.getIsMoonUp())
    {
        light_diffuse += psky->getMoonlightColor();
    }
    LLVector3 light_dir = environment.getLightDirection();
    light_dir.normalize();
    const F32 ground_proj_sq = light_dir.mV[0] * light_dir.mV[0] + light_dir.mV[1] * light_dir.mV[1];
    if (0.f < light_diffuse.normalize())
    {
        light_diffuse *= (1.5f + (6.f * ground_proj_sq));
    }
    for (U32 c = 0; c < 3; ++c)
    {
        k.waterLight[c] = light_diffuse.mV[c];
    }
    k.waterLight[3] = pwater->getScaleAbove();

    // one plane: a region whose square comes within the reach of the camera with its water at another height turns
    // the water's rays and hits off
    const LLVector3 camera = LLViewerCamera::getInstance()->getOrigin();
    bool agree = true;
    F32 other = height;
    for (const LLViewerRegion* region : LLWorld::instance().getRegionList())
    {
        if (!region)
        {
            continue;
        }
        const LLVector3 corner = region->getOriginAgent();
        const F32 size = region->getWidth();
        const F32 dx = std::max({ corner.mV[VX] - camera.mV[VX], camera.mV[VX] - (corner.mV[VX] + size), 0.f });
        const F32 dy = std::max({ corner.mV[VY] - camera.mV[VY], camera.mV[VY] - (corner.mV[VY] + size), 0.f });
        if (dx * dx + dy * dy > k.reach * k.reach)
        {
            continue;
        }
        if (fabsf(region->getWaterHeight() - height) > WATER_HEIGHT_TOLERANCE)
        {
            agree = false;
            other = region->getWaterHeight();
            break;
        }
    }
    const bool under = LLViewerCamera::getInstance()->cameraUnderWater();
    const bool rays = water_targets && !under && (k.leaveOut & RT_LEAVE_WATER) == 0u;
    const bool hits = (k.leaveOut & RT_LEAVE_WATER_HIT) == 0u;
    k.waterRays = rays && agree ? 1 : 0;
    k.waterHits = hits && agree ? 1 : 0;
    sWaterTraced = k.waterRays != 0;
    // once a render: the warm-up frames before frame 0 only check
    if (fs.frameIndex == 0 && fs.mode != Life::Mode::Check)
    {
        if (under)
        {
            LL_INFOS("LuminousRT") << "Traced reflections: the camera is under water; the water is drawn untraced"
                                   << LL_ENDL;
        }
        if (!agree && (rays || hits))
        {
            LL_INFOS("LuminousRT") << "Traced reflections: the water keeps its probes: a region within " << k.reach
                                   << " m has its water at " << other << " m, the camera's region at " << height
                                   << " m" << LL_ENDL;
        }
    }
}

void fillFrame(const Life::FrameState& fs, U32 width, U32 height, const Life::Core& core, U32 view,
               const ShadeInputs& in, bool water_targets, bool bounce_filter)
{
    static LLCachedControl<F32> strength(gSavedSettings, "LuminousRTStrength", 1.f);
    static LLCachedControl<F32> bounce_rough_limit(gSavedSettings, "LuminousRTBounceRoughLimit", 0.3f);
    static LLCachedControl<U32> candidate_cap(gSavedSettings, "LuminousRTCandidateCap", 64);
    static LLCachedControl<F32> tolerance(gSavedSettings, "LuminousRTCheckTolerance", 0.01f);
    static LLCachedControl<F32> tolerance_metres(gSavedSettings, "LuminousRTCheckToleranceMetres", 0.02f);
    static LLCachedControl<U32> frame_offset(gSavedSettings, "LuminousRTFrameOffset", 0);
    static LLCachedControl<U32> bounces(gSavedSettings, "LuminousRTBounces", 3);
    static LLCachedControl<bool> hit_shadows(gSavedSettings, "LuminousRTHitShadows", true);
    static LLCachedControl<F32> clamp_max(gSavedSettings, "LuminousRTClampMax", 11.2f);
    static LLCachedControl<F32> clamp_rough(gSavedSettings, "LuminousRTClampRough", 2.f);
    static LLCachedControl<F32> rays2_from(gSavedSettings, "LuminousRTRays2From", 0.15f);
    static LLCachedControl<F32> rays4_from(gSavedSettings, "LuminousRTRays4From", 0.3f);
    static LLCachedControl<F32> mirror_below(gSavedSettings, "LuminousRTMirrorBelow", 0.02f);
    static LLCachedControl<F32> guard_scale(gSavedSettings, "LuminousRTGuardScale", 1.f);
    static LLCachedControl<F32> guard_cap(gSavedSettings, "LuminousRTGuardCap", 0.3f);
    static LLCachedControl<F32> shadow_start_rigged(gSavedSettings, "LuminousRTShadowStartRigged", 0.025f);
    static LLCachedControl<F32> haze_share(gSavedSettings, "LuminousRTHazeShare", 0.03f);
    static LLCachedControl<F32> haze_limit_max(gSavedSettings, "LuminousRTHazeLimitMax", 128.f);
    static LLCachedControl<F32> legacy_rough(gSavedSettings, "LuminousRTLegacyRough", 0.2f);
    static LLCachedControl<U32> leave_out(gSavedSettings, "LuminousRTLeaveOut", 0);
    static LLCachedControl<bool> rigged_dial(gSavedSettings, "LuminousRTRiggedDial", false);
    static LLCachedControl<U32> shade_term(gSavedSettings, "LuminousRTShadeTerm", 0);
    static LLCachedControl<U32> mutation(gSavedSettings, "LuminousRTTestMutation", 0);
    static LLCachedControl<bool> anisotropic(gSavedSettings, "RenderAnisotropic", false);
    static LLCachedControl<F32> anisotropic_level(gSavedSettings, "RenderAnisotropicLevel", 16.f);
    static LLCachedControl<bool> hdr(gSavedSettings, "RenderHDREnabled", true);
    static LLCachedControl<bool> should_auto_adjust(gSavedSettings, "RenderSkyAutoAdjustLegacy", false);
    static LLCachedControl<F32> sunlight_scale(gSavedSettings, "RenderSkySunlightScale", 1.5f);
    static LLCachedControl<F32> sunlight_hdr_scale(gSavedSettings, "RenderHDRSkySunlightScale", 1.5f);
    static LLCachedControl<F32> ambient_scale(gSavedSettings, "RenderSkyAmbientScale", 1.5f);

    RTFrameConstants& k = sDispatch.frame;
    k = RTFrameConstants{};
    // eye space to agent space, then less the scene's origin
    glm::mat4 scene_from_view = glm::inverse(get_current_modelview());
    scene_from_view[3] -= glm::vec4(fs.origin_agent.mV[VX], fs.origin_agent.mV[VY], fs.origin_agent.mV[VZ], 0.f);
    const glm::mat4 inv_proj = glm::inverse(get_current_projection());
    std::memcpy(k.sceneFromView, &scene_from_view[0][0], sizeof(k.sceneFromView)); // column-major on both sides
    std::memcpy(k.invProj, &inv_proj[0][0], sizeof(k.invProj));
    k.frameWidth = width;
    k.frameHeight = height;
    k.frameIndex = fs.frameIndex;
    k.frames = fs.frames;
    k.coreX = core.x0;
    k.coreY = core.y0;
    k.coreWidth = core.w;
    k.coreHeight = core.h;
    k.debugView = view;
    k.candidateCap = std::max((U32)candidate_cap, 1U);
    k.rayMaskReflection = RT_RAY_MASK_REFLECTION;
    k.rayMaskCheck = RT_RAY_MASK_CHECK;
    k.frameKey = fs.frameIndex + (U32)frame_offset;
    // the limit in force (narrowed by the time cap or not) comes with the frame's state
    k.roughLimit = llclamp(fs.roughLimit, 0.f, 1.f);
    k.roughFade = llclamp(fs.roughFade, 0.f, k.roughLimit);
    k.bounceRoughLimit = llclamp((F32)bounce_rough_limit, 0.f, k.roughLimit);
    // in pieces each hash and sample sequence is keyed to the whole frame's pixel; in one piece the frame is the whole
    if (fs.piece.count > 0)
    {
        k.pieceX = fs.piece.originX;
        k.pieceY = fs.piece.originY;
        k.wholeWidth = fs.piece.wholeW;
        k.wholeHeight = fs.piece.wholeH;
    }
    else
    {
        k.pieceX = 0;
        k.pieceY = 0;
        k.wholeWidth = width;
        k.wholeHeight = height;
    }
    k.minWeight = MIN_WEIGHT;
    k.strength = llclamp((F32)strength, 0.f, 1.f);
    k.startBias = START_BIAS;
    k.startBiasPerMetre = START_BIAS_PER_METRE;
    k.riggedStart = RIGGED_START;
    k.checkTolerance = llmax((F32)tolerance, 0.f);
    k.checkToleranceMetres = llmax((F32)tolerance_metres, 0.f);
    // the lighting's sun or moon (scene space has agent space's axes), unjittered, and this frame's point on its
    // disc for the shadow ray, as generateSunShadow takes it
    LLEnvironment& environment = LLEnvironment::instance();
    const bool sun_up = environment.getIsSunUp();
    LLVector3 light_dir(sun_up ? gPipeline.mSunDir : gPipeline.mMoonDir);
    light_dir.normVec();
    LLVector3 caster_dir(sun_up ? gPipeline.mSunDir : gPipeline.mMoonDir);
    LuminousPhotoMode::jitterShadowCaster(caster_dir);
    caster_dir.normVec();
    const bool shadows = in.sunShadows && (bool)hit_shadows;
    for (U32 c = 0; c < 3; ++c)
    {
        k.sunDirection[c] = light_dir.mV[c];
        k.shadowDirection[c] = caster_dir.mV[c];
    }
    k.sunDirection[3] = 0.f;
    // w: 0 no sun shadows; else 1 plus the tangent radius each frame's soft shadow filter spreads round the point
    k.shadowDirection[3] = shadows ? 1.f + LuminousPhotoMode::shadowFillRadius() : 0.f;
    k.shadowDistance = llmax(in.shadowFar, 0.f);
    k.shadowSplit = llclamp(in.shadowSplit, 0.f, k.shadowDistance);
    k.bounces = llmin((U32)bounces, MAX_BOUNCES);
    k.frameOffset = (U32)frame_offset;

    const glm::mat4 view_from_scene = glm::inverse(scene_from_view);
    std::memcpy(k.viewFromScene, &view_from_scene[0][0], sizeof(k.viewFromScene));
    // What the drawn sun lookup passes over (shadowUtil.glsl): the splits that pick a cascade, 2 x shadow_offset,
    // 2 x shadow_bias in the cascade's normalised depth (a negative bias moves the receiver toward the light), and
    // rows z and w of each cascade's eye-to-shadow-map matrix, from which a hit takes the depth per metre
    k.shadowClip[0] = llmax(in.shadowSplits[0], 0.f);
    k.shadowClip[1] = llmax(in.shadowSplits[1], 0.f);
    k.shadowClip[2] = 2.f * llmax(in.shadowOffset, 0.f);
    k.shadowClip[3] = shadows ? llmax(-2.f * in.shadowBias, 0.f) : 0.f;
    for (U32 c = 0; c < 4; ++c)
    {
        for (U32 i = 0; i < 4; ++i)
        {
            k.shadowRows[c * 2][i] = in.shadowMatrix[c][i * 4 + 2]; // column-major: column i, rows z and w
            k.shadowRows[c * 2 + 1][i] = in.shadowMatrix[c][i * 4 + 3];
        }
    }
    if (fs.frameIndex == 0 && shadows)
    {
        // the skip at a point on the view axis halfway through each cascade (a hit takes it at its own point)
        const glm::vec3 l_eye = glm::normalize(glm::mat3(view_from_scene)
                                               * glm::vec3(light_dir.mV[VX], light_dir.mV[VY], light_dir.mV[VZ]));
        const F32 splits[4] = { in.shadowSplits[0], in.shadowSplits[1], in.shadowSplit, in.shadowFar };
        F32 skip[4] = {};
        bool warped[4] = {};
        for (U32 c = 0; c < 4; ++c)
        {
            glm::mat4 m;
            std::memcpy(&m[0][0], in.shadowMatrix[c], sizeof(in.shadowMatrix[c]));
            const F32 mid = 0.5f * ((c == 0 ? 0.f : splits[c - 1]) + splits[c]);
            const glm::vec4 p0 = m * glm::vec4(0.f, 0.f, -mid, 1.f);
            const glm::vec4 p1 = m * glm::vec4(l_eye.x, l_eye.y, l_eye.z - mid, 1.f);
            const F32 per_metre = p0.w != 0.f && p1.w != 0.f ? p0.z / p0.w - p1.z / p1.w : 0.f;
            skip[c] = per_metre > 0.f ? k.shadowClip[3] / per_metre : -1.f;
            warped[c] = m[0][3] != 0.f || m[1][3] != 0.f || m[2][3] != 0.f;
        }
        LL_INFOS("LuminousRT") << "Shadow ray skip along the light (bias " << k.shadowClip[3] << ", offset at N.L 0 "
                               << k.shadowClip[2] << " m), on the view axis per cascade: "
                               << skip[0] << (warped[0] ? " m warped, " : " m, ")
                               << skip[1] << (warped[1] ? " m warped, " : " m, ")
                               << skip[2] << (warped[2] ? " m warped, " : " m, ")
                               << skip[3] << (warped[3] ? " m warped; splits " : " m; splits ")
                               << splits[0] << " " << splits[1] << " " << splits[2] << " " << splits[3] << LL_ENDL;
    }
    for (U32 r = 0; r < 3; ++r)
    {
        for (U32 c = 0; c < 3; ++c)
        {
            k.envMat[r][c] = in.envMat[r * 3 + c];
        }
        k.envMat[r][3] = 0.f;
    }

    glm::vec3 sunlit, amblit;
    F32 extinction = 0.f;
    HazeTerms haze;
    skyLight(sun_up, sunlit, amblit, extinction, haze);
    for (U32 c = 0; c < 4; ++c)
    {
        k.hazeExtinction[c] = haze.extinction[c];
        k.hazeBase[c] = haze.base[c];
        k.hazeGlow[c] = haze.glow[c];
        k.hazeLightNorm[c] = haze.lightNorm[c];
    }
    LLSettingsSky::ptr_t sky = environment.getCurrentSky();
    const bool classic = sky && sky->canAutoAdjust() && !should_auto_adjust;
    for (U32 c = 0; c < 3; ++c)
    {
        k.sunlit[c] = sunlit[c];
        k.amblit[c] = amblit[c];
    }
    k.sunlit[3] = hdr ? (F32)sunlight_hdr_scale : (F32)sunlight_scale;
    k.amblit[3] = ambient_scale;
    k.classicMode = classic ? 1 : 0;
    // the lamp passes read the classic flag from the sky alone, without the auto-adjust setting
    k.lampClassicMode = sky && sky->canAutoAdjust() ? 1 : 0;
    if (fs.frameIndex == 0)
    {
        const LLColor3 sky_sun = sky ? (sun_up ? sky->getSunlightColor() : sky->getMoonlightColor()) : LLColor3();
        LL_DEBUGS("LuminousRT") << "hit light: sun up " << sun_up << ", classic " << k.classicMode << ", sky colour "
                               << sky_sun << ", sunlit " << sunlit.x << " " << sunlit.y << " " << sunlit.z << " x "
                               << k.sunlit[3] << ", amblit " << amblit.x << " " << amblit.y << " " << amblit.z << " x "
                               << k.amblit[3] << ", light direction " << light_dir << LL_ENDL;
    }
    k.probeLevel = (U32)llclamp(in.probeLevel, 0, 3);
    k.lightCount = fs.lightCount; // the lights' table's size
    k.forwardLights = std::min(fs.forwardLights, FORWARD_LIGHTS); // the flagged lights a forward pass takes
    k.maxProbeLod = llmax(in.maxProbeLod, 0.f);
    LuminousShadowParams shadow_params;
    LuminousPhotoMode::fillShadowParams(shadow_params);
    k.shadowLift = LuminousPhotoMode::isOn() ? llclamp((F32)shadow_params.lift, 0.f, 1.f) : 0.f;
    k.shadowStart = START_BIAS;
    k.shadowStartRigged = llmax((F32)shadow_start_rigged, 0.f);
    // where the drawn haze reaches its share: no answer beyond. Hits get the sky's haze, so only a hit that is nearly
    // all haze is left to the probes.
    const F32 share = llclamp((F32)haze_share, 1e-4f, 0.999f);
    const F32 limit_max = llmax((F32)haze_limit_max, 0.f);
    k.hazeLimit = extinction > 0.f ? llmin(-logf(1.f - share) / extinction, limit_max) : limit_max;
    k.clampMax = llmax((F32)clamp_max, 0.f);
    k.clampRough = llmax((F32)clamp_rough, 0.f);
    k.guardCap = llmax((F32)guard_cap, 0.f);
    k.rays2From = llclamp((F32)rays2_from, 0.f, 1.f);
    k.rays4From = llclamp((F32)rays4_from, k.rays2From, 1.f);
    k.mirrorBelow = llclamp((F32)mirror_below, 0.f, 1.f);
    k.guardScale = llmax((F32)guard_scale, 0.f);
    k.riggedDial = rigged_dial ? 1 : 0;
    k.shadeTerm = shade_term;
    k.mutation = mutation;
    k.anisotropy = anisotropic ? (U32)llclamp((F32)anisotropic_level, 1.f, 16.f) : 1;
    // the captured scene ends at the reach: ground beyond it would show where the picture has things not captured
    k.reach = llmax(fs.reach, 0.f);
    k.legacyRough = llclamp((F32)legacy_rough, 0.f, k.roughLimit);
    k.leaveOut = leave_out;
    // the bounce filter where its targets were made for it
    k.bounceFilter = bounce_filter && k.bounces > 0 && k.shadeTerm == 0 ? 1 : 0;
    // the water plane in scene space, after the reach and the parts left out
    fillWater(fs, water_targets);
}

/// Every login address of the grid is on the loopback and the grid is not Second Life: a grid running on this Mac.
bool loopbackGrid()
{
    if (LLGridManager::getInstance()->isInSecondLife())
    {
        return false;
    }
    std::vector<std::string> uris;
    LLGridManager::getInstance()->getLoginURIs(uris);
    if (uris.empty())
    {
        return false;
    }
    for (const std::string& uri : uris)
    {
        const std::string host = LLURI(uri).hostName();
        if (host != "127.0.0.1" && host != "localhost")
        {
            return false;
        }
    }
    return true;
}

/// The spin of LuminousRTTestFail 3 for the batch with this number (1-based) of the render's first traced frame, on
/// the loopback grid only. Mode 1 is the backend's own; modes 2 and 11-13 are testBatch's. Batch 1 is the clear,
/// which never spins: LuminousRTTestFailAt under 2 is taken as 2, the first check batch.
U32 testSpin(U32 batch_number)
{
    static LLCachedControl<U32> test(gSavedSettings, "LuminousRTTestFail", 0);
    static LLCachedControl<U32> at(gSavedSettings, "LuminousRTTestFailAt", 1);
    if (test != 3 || sDispatch.frame.frameIndex != 0 || batch_number != llmax((U32)at, 2U))
    {
        return 0;
    }
    return loopbackGrid() ? TEST_SPIN : 0;
}

RT::Dispatch dispatch(const char* kernel, DispatchSize grid, DispatchSize group, bool scene)
{
    RT::Dispatch d;
    d.kernel = kernel;
    d.grid = grid;
    d.threadsPerGroup = group;
    d.frameConstants = bytesOf(sDispatch);
    d.useScene = scene;
    return d;
}

/// The G-buffer's textures for one traced frame.
struct GBuffer
{
    Texture* depth = nullptr;
    Texture* normal = nullptr;
    Texture* orm = nullptr;
    Texture* albedo = nullptr;
};

/// The check's culprit buffer for `instances` instances: grown when too small, and kept.
bool culpritBuffer(Device& device, U32 instances)
{
    const U32 words = std::max(2 * instances, 4U);
    if (sCulprits.isNull() || sCulpritWords < words)
    {
        hookDeviceRelease();
        sCulprits = device.createBuffer({ U64(words) * sizeof(U32), BUFFER_STORAGE, false }, {}, "luminous rt culprits");
        sCulpritWords = sCulprits.isNull() ? 0 : words;
    }
    sCulpritUsed = sCulprits.isNull() ? 0 : 2 * instances;
    return sCulprits.notNull();
}

/// The clear's batch count is the culprit words it zeroes (setBatch before it).
RT::Dispatch clearDispatch()
{
    RT::Dispatch d = dispatch(KERNEL_CLEAR, { sWidth, sHeight, 1 }, { GROUP_2D, GROUP_2D, 1 }, false);
    d.textures = { { RT_TEXTURE_RESULT, sResult.get(), Access::Write },
                   { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::Write },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write },
                   { RT_TEXTURE_GLOW, sGlow.get(), Access::Write },
                   { RT_TEXTURE_WATER, sWater.get(), Access::Write } };
    d.buffers = { { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::Write },
                  { RT_SLOT_CULPRITS, sCulprits.get(), 0, Access::Write } };
    return d;
}

RT::Dispatch classifyDispatch(const GBuffer& g, const Life::Core& core)
{
    // with the scene's buffers: legacy origins read the probes' block (the mirror probe's volume)
    RT::Dispatch d = dispatch(KERNEL_CLASSIFY, { core.w, core.h, 1 }, { GROUP_2D, GROUP_2D, 1 }, true);
    d.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                   { RT_TEXTURE_NORMAL, g.normal, Access::Read },
                   { RT_TEXTURE_ORM, g.orm, Access::Read },
                   { RT_TEXTURE_ALBEDO, g.albedo, Access::Read },
                   { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::ReadWrite },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
    d.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Write },
                  { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite } };
    return d;
}

/// One more entry for each core pixel whose view ray meets the water plane within the reach, after the
/// classification's (with sDispatch.frame.waterRays only).
RT::Dispatch classifyWaterDispatch(const GBuffer& g, const Life::Core& core)
{
    RT::Dispatch d = dispatch(KERNEL_CLASSIFY_WATER, { core.w, core.h, 1 }, { GROUP_2D, GROUP_2D, 1 }, false);
    d.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
    d.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Write },
                  { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite } };
    return d;
}

/// LuminousRTTestFail 2 and 11-13, at the batch with number LuminousRTTestFailAt (1-based), counted from frame 0 of the
/// render, or in pieces of the piece Life::testFailHere names: 2 reports a time-out without GPU work; 11 reports 500 ms
/// more GPU time (a slow batch, kept); 12 the same for that batch and the one after it (two slow in a row: the render
/// is drawn untraced, when both fall in one list); 13 reports 1100 ms more (over the hard limit: the render is drawn
/// untraced). For 11-13 LuminousRTTestFailAt under 2 is taken as 2, the first check batch (batch 1 is the clear).
void testBatch(RT::BatchDesc& b)
{
    static LLCachedControl<U32> at(gSavedSettings, "LuminousRTTestFailAt", 1);
    U32 mode = 0;
    for (const U32 which : { 2U, 11U, 12U, 13U })
    {
        if (Life::testFailHere(which))
        {
            mode = which;
        }
    }
    if (mode == 0)
    {
        return;
    }
    const U32 number = ++sTestBatches;
    const U32 first = std::max((U32)at, mode == 2 ? 1U : 2U);
    const bool here = number == first || (mode == 12 && number == first + 1);
    if (!here)
    {
        return;
    }
    if (mode == 2)
    {
        b.testTimedOut = true;
        return;
    }
    b.testExtraMs = mode == 13 ? 1100.0 : 500.0;
    LL_INFOS("LuminousRT") << "Test: batch " << number << " ('" << b.label << "') reports " << U32(b.testExtraMs)
                           << " ms more GPU time (LuminousRTTestFail " << mode << ")" << LL_ENDL;
}

RT::BatchDesc batchDesc(RT::Scene* scene, const char* label)
{
    RT::BatchDesc b;
    b.scene = scene;
    b.label = label;
    testBatch(b);
    return b;
}

/// Points sDispatch at entries [first, first + n) for the batch being made.
void setBatch(U32 first, U32 n, U32 kind, U32 spin)
{
    sDispatch.batch.first = first;
    sDispatch.batch.count = n;
    sDispatch.batch.kind = kind;
    sDispatch.batch.pad = 0;
    sDispatch.frame.spin = spin;
}

RT::BatchDesc checkBatch(RT::Scene* scene, const GBuffer& g, U32 first, U32 n, U32 number)
{
    RT::BatchDesc b = batchDesc(scene, "luminous rt check");
    b.spin = testSpin(number);
    setBatch(first, n, RT_BATCH_CHECK, b.spin);
    RT::Dispatch d = dispatch(KERNEL_CHECK, { n, 1, 1 }, { GROUP_1D, 1, 1 }, true);
    d.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                   { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::ReadWrite },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
    d.buffers = { { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite },
                  { RT_SLOT_CULPRITS, sCulprits.get(), 0, Access::ReadWrite } };
    b.dispatches.push_back(std::move(d));
    return b;
}

/// After the whole check: the solid mismatches' counts (and view 1's paler tint for the others).
RT::BatchDesc checkSolidBatch(RT::Scene* scene, const Life::Core& core)
{
    RT::BatchDesc b = batchDesc(scene, "luminous rt check solid");
    setBatch(0, 0, RT_BATCH_CHECK, 0);
    RT::Dispatch d = dispatch(KERNEL_CHECK_SOLID, { core.w, core.h, 1 }, { GROUP_2D, GROUP_2D, 1 }, false);
    d.textures = { { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::Read },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
    d.buffers = { { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite } };
    b.dispatches.push_back(std::move(d));
    return b;
}

RT::BatchDesc traceBatch(RT::Scene* scene, const GBuffer& g, U32 first, U32 n, U32 number)
{
    RT::BatchDesc b = batchDesc(scene, "luminous rt reflect");
    b.spin = testSpin(number);
    setBatch(first, n, RT_BATCH_REFLECT, b.spin);
    const DispatchSize grid{ n, 1, 1 };
    const DispatchSize group{ GROUP_1D, 1, 1 };

    RT::Dispatch trace = dispatch(KERNEL_TRACE, grid, group, true);
    trace.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                       { RT_TEXTURE_NORMAL, g.normal, Access::Read },
                       { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
    trace.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Read },
                      { RT_SLOT_HITS, sHits.get(), 0, Access::Write },
                      { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite } };

    // the hit shading: shadow and bounce rays, the raster's probes and lookups
    RT::Dispatch shade = dispatch(KERNEL_SHADE, grid, group, true);
    shade.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                       { RT_TEXTURE_ORM, g.orm, Access::Read },
                       { RT_TEXTURE_PROBES, sShade->probes, Access::Read },
                       { RT_TEXTURE_IRRADIANCE, sShade->irradiance, Access::Read },
                       { RT_TEXTURE_BRDF, sShade->brdf, Access::Read },
                       { RT_TEXTURE_LIGHT_FUNC, sShade->lightFunc, Access::Read } };
    shade.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Read },
                      { RT_SLOT_HITS, sHits.get(), 0, Access::Read },
                      { RT_SLOT_RESULTS, sResults.get(), 0, Access::Write },
                      { RT_SLOT_COUNTERS, sCounters.get(), 0, Access::ReadWrite } };

    // the resolve weighs the rays' glow by the origin pixel's reflection weight: the G-buffer and the probes' block
    RT::Dispatch resolve = dispatch(KERNEL_RESOLVE, grid, group, true);
    resolve.textures = { { RT_TEXTURE_RESULT, sResult.get(), Access::Write },
                         { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::ReadWrite },
                         { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write },
                         { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                         { RT_TEXTURE_NORMAL, g.normal, Access::Read },
                         { RT_TEXTURE_ORM, g.orm, Access::Read },
                         { RT_TEXTURE_ALBEDO, g.albedo, Access::Read },
                         { RT_TEXTURE_GLOW, sGlow.get(), Access::Write },
                         { RT_TEXTURE_WATER, sWater.get(), Access::Write },
                         { RT_TEXTURE_BOUNCE, sBounce.get(), Access::Write },
                         { RT_TEXTURE_BOUNCE_HIT, sBounceHit.get(), Access::Write },
                         { RT_TEXTURE_BOUNCE_SURFACE, sBounceSurface.get(), Access::Write } };
    resolve.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Read },
                        { RT_SLOT_RESULTS, sResults.get(), 0, Access::Read } };

    b.dispatches.push_back(std::move(trace));
    b.dispatches.push_back(std::move(shade));
    b.dispatches.push_back(std::move(resolve));
    return b;
}

/// The bounce filter over entries [first, first + n), after the frame's last resolve: the result in place.
RT::BatchDesc bounceFilterBatch(RT::Scene* scene, const GBuffer& g, U32 first, U32 n)
{
    RT::BatchDesc b = batchDesc(scene, "luminous rt bounce filter");
    setBatch(first, n, RT_BATCH_REFLECT, 0);
    RT::Dispatch d = dispatch(KERNEL_BOUNCE_FILTER, { n, 1, 1 }, { GROUP_1D, 1, 1 }, false);
    d.textures = { { RT_TEXTURE_DEPTH, g.depth, Access::Read },
                   { RT_TEXTURE_NORMAL, g.normal, Access::Read },
                   { RT_TEXTURE_RESULT, sResult.get(), Access::ReadWrite },
                   { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::Read },
                   { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write },
                   { RT_TEXTURE_BOUNCE, sBounce.get(), Access::Read },
                   { RT_TEXTURE_BOUNCE_HIT, sBounceHit.get(), Access::Read },
                   { RT_TEXTURE_BOUNCE_SURFACE, sBounceSurface.get(), Access::Read } };
    d.buffers = { { RT_SLOT_ENTRIES, sEntries.get(), 0, Access::Read } };
    b.dispatches.push_back(std::move(d));
    return b;
}

/// A batch's or a list's ending: false when the render cannot go on traced (said through Life::fail).
bool statusOk(RT::Status status, const char* what, const std::string& error)
{
    switch (status)
    {
    case RT::Status::Done:
        return true;
    case RT::Status::Overran:
        Life::fail(Life::Failure::Overran, std::string(what) + ": a batch of rays took longer than the GPU allows");
        return false;
    case RT::Status::TimedOut:
    case RT::Status::NoReport:
        // a time-out or no report: tracing is off until the viewer restarts
        Life::fail(Life::Failure::TimedOut, std::string(what) + ": " + (error.empty() ? "the GPU did not finish" : error));
        return false;
    default:
        // a GPU error or a refused batch: this render only, unless the tracer says the device is lost
        // (Life::fail checks lost() itself)
        Life::fail(Life::Failure::Exception, std::string(what) + ": " + (error.empty() ? "the batch was refused" : error));
        return false;
    }
}

bool readCounters(RT::Tracer& tracer, RTCounters& out)
{
    out = RTCounters{};
    return tracer.read(*sCounters, 0, std::as_writable_bytes(std::span<RTCounters, 1>(&out, 1)));
}

/// The check's culprits: the instance whose hits most of the nearer pixels are, and the one most of the farther
/// pixels' hits are on, with their pixel counts, and the few instances holding most nearer pixels, most first;
/// NO_CULPRIT where none (or the counts cannot be read).
void readCulprits(RT::Tracer& tracer, U32 instances, Life::CheckShares& shares)
{
    shares.nearerCulprit = Life::NO_CULPRIT;
    shares.nearerCulpritPixels = 0;
    shares.fartherCulprit = Life::NO_CULPRIT;
    shares.fartherCulpritPixels = 0;
    for (U32 k = 0; k < Life::NEARER_MOST; ++k)
    {
        shares.nearerMost[k] = Life::NO_CULPRIT;
        shares.nearerMostPixels[k] = 0;
    }
    if (instances == 0 || sCulprits.isNull() || 2 * instances > sCulpritWords)
    {
        return;
    }
    std::vector<U32> counts(2 * size_t(instances), 0);
    if (!tracer.read(*sCulprits, 0, std::as_writable_bytes(std::span<U32>(counts))))
    {
        return;
    }
    for (U32 i = 0; i < instances; ++i)
    {
        if (counts[instances + i] > shares.fartherCulpritPixels)
        {
            shares.fartherCulprit = i;
            shares.fartherCulpritPixels = counts[instances + i];
        }
        // kept most first: the count goes in before the first smaller one, the last falls off
        const U32 pixels = counts[i];
        for (U32 k = 0; pixels > 0 && k < Life::NEARER_MOST; ++k)
        {
            if (pixels > shares.nearerMostPixels[k])
            {
                for (U32 m = Life::NEARER_MOST - 1; m > k; --m)
                {
                    shares.nearerMost[m] = shares.nearerMost[m - 1];
                    shares.nearerMostPixels[m] = shares.nearerMostPixels[m - 1];
                }
                shares.nearerMost[k] = i;
                shares.nearerMostPixels[k] = pixels;
                break;
            }
        }
    }
    shares.nearerCulprit = shares.nearerMost[0];
    shares.nearerCulpritPixels = shares.nearerMostPixels[0];
}

void addList(Life::FrameReport& report, const RT::ListResult& r)
{
    report.batches += r.batches;
    report.gpuMs += r.gpuMs;
    report.maxBatchMs = std::max(report.maxBatchMs, r.maxBatchMs);
    report.wallMs += r.wallMs;
}

void addBatch(Life::FrameReport& report, const RT::BatchReport& r)
{
    report.batches += 1;
    report.gpuMs += r.gpuMs;
    report.maxBatchMs = std::max(report.maxBatchMs, r.gpuMs);
    report.wallMs += r.wallMs;
}

RT::ListDesc listDesc(U32 count)
{
    static LLCachedControl<F32> batch_ms(gSavedSettings, "LuminousRTBatchMs", 75.f);
    RT::ListDesc list;
    list.count = count;
    list.firstBatch = std::min(FIRST_BATCH, MAX_BATCH);
    list.maxBatch = MAX_BATCH;
    list.targetMs = llclamp((F32)batch_ms, 20.f, 100.f);
    list.poll = []() { return Life::betweenBatches(); };
    return list;
}
/// The debug view's draw for the target's format, loaded and asked for while a view is on, so that its compile has
/// finished before a render's first frame needs it. Null while it compiles or when it failed.
Pipeline* debugPipeline(Texture* target)
{
    if (!target)
    {
        return nullptr;
    }
    if (!sViewLoaded)
    {
        sViewLoaded = true;
        if (!sView.load(MANIFEST, LIBRARY))
        {
            LL_WARNS("Luminous") << "Traced reflections: the debug view's draw could not be loaded" << LL_ENDL;
        }
    }
    PipelineDesc desc;
    desc.colorCount = 1;
    desc.colorFormats[0] = target->desc().format;
    desc.depthFormat = Format::Unknown;
    Pipeline* pipeline = sView.render(VERTEX_FULLSCREEN, FRAGMENT_VIEW, desc);
    return pipeline && sView.ready() ? pipeline : nullptr;
}

/// The probes' block the traced kernels read: the lighting's, and when it names no mirror probe (Linden's mirrors
/// are off) the mirror probe a legacy face inside it takes as its mirror, picked as the hero probe manager picks one
/// with mirrors on: the nearest box mirror probe within the camera's far distance, in view, its mirror side toward
/// the camera. Its box (eye space to the box's [-1, 1] cube, as LLReflectionMap::getBox) and sphere fill the mirror
/// probe's fields, which only the legacy test of the traced kernels reads. Returns the probe taken, or null.
LLViewerObject* tracedProbeData(const RTProbeData& lighting, RTProbeData& out)
{
    std::memcpy(&out, &lighting, sizeof(RTProbeData));
    if (lighting.heroProbeCount > 0)
    {
        return nullptr;
    }
    LLViewerCamera& camera = LLViewerCamera::instance();
    const LLVector3 eye = camera.getOrigin();
    LLViewerObject* best = nullptr;
    F32 best_distance = camera.getFar();
    for (S32 i = 0, n = gObjectList.getNumObjects(); i < n; ++i)
    {
        LLViewerObject* object = gObjectList.getObject(i);
        if (!object || object->isDead() || object->mDrawable.isNull() || !object->isReflectionProbe() ||
            !object->getReflectionProbeIsMirror() || !object->getReflectionProbeIsBox())
        {
            continue;
        }
        const LLVector3 centre = object->getPositionAgent();
        const F32 distance = (centre - eye).magVec();
        if (distance >= best_distance)
        {
            continue;
        }
        LLVector4a centre4, size4;
        centre4.load3(centre.mV);
        size4.load3(object->getScale().mV);
        LLVector3 mirror_normal(0.f, 0.f, 1.f);
        mirror_normal *= object->mDrawable->getWorldRotation();
        if (!camera.AABBInFrustum(centre4, size4) || mirror_normal * (eye - centre) < 0.f)
        {
            continue;
        }
        best = object;
        best_distance = distance;
    }
    if (!best)
    {
        return nullptr;
    }
    const LLVector3 half = best->getScale().scaledVec(LLVector3(0.5f, 0.5f, 0.5f));
    const glm::mat4 modelview = glm::make_mat4(gGLModelView);
    const glm::mat4 world = glm::make_mat4(reinterpret_cast<const F32*>(best->mDrawable->getWorldMatrix().mMatrix));
    const glm::mat4 box = glm::inverse(modelview * world * glm::scale(glm::vec3(half.mV[0], half.mV[1], half.mV[2])));
    std::memcpy(out.heroBox, glm::value_ptr(box), sizeof(out.heroBox));
    const LLVector3 centre = best->getPositionAgent();
    const glm::vec4 centre_eye = modelview * glm::vec4(centre.mV[0], centre.mV[1], centre.mV[2], 1.f);
    out.heroSphere[0] = centre_eye.x;
    out.heroSphere[1] = centre_eye.y;
    out.heroSphere[2] = centre_eye.z;
    out.heroSphere[3] = half.magVec();
    out.heroShape = 0;
    out.heroProbeCount = 1;
    return best;
}
} // namespace

void pollKernels()
{
    static bool on_before = false;
    const bool on = optionOn() && LuminousMetal::metal() && LLStartUp::getStartupState() >= STATE_STARTED;
    if (on != on_before)
    {
        on_before = on;
        if (on)
        {
            LuminousRT::askOwnBakes(); // the bakes made while it was off were not noted
        }
    }
    if (!on)
    {
        return;
    }
    if (debugView() != RT_VIEW_NONE && gPipeline.mRT)
    {
        // the finished frame is in screen or in a post target, by the effects on
        debugPipeline(gPipeline.mRT->screen.getRHITexture(0));
        debugPipeline(gPipeline.mPostPingMap.getRHITexture(0));
    }
    RT::Tracer* tracer = Life::tracer();
    if (!tracer)
    {
        return;
    }
    if (tracer == sKernelsOn)
    {
        tracer->kernelStatus(); // while pending, the ask moves the pipelines and their tables on
        return;
    }
    hookDeviceRelease();
    sKernelsOn = tracer; // one try a tracer: a failure is logged and the renders go untraced
    RT::KernelSet set;
    std::string error;
    if (!LLNativeProgram::readSource(LLNativeProgram::root(), MANIFEST, LIBRARY, {}, set.source, nullptr, error))
    {
        LL_WARNS("Luminous") << "Traced reflections: the kernels' source could not be read: " << error << LL_ENDL;
        return;
    }
    set.kernels = { { KERNEL_CLEAR, false, { GROUP_2D, GROUP_2D, 1 } },
                    { KERNEL_CLASSIFY, false, { GROUP_2D, GROUP_2D, 1 } },
                    { KERNEL_CLASSIFY_WATER, false, { GROUP_2D, GROUP_2D, 1 } },
                    { KERNEL_CHECK, true, { GROUP_1D, 1, 1 } },
                    { KERNEL_CHECK_SOLID, false, { GROUP_2D, GROUP_2D, 1 } },
                    { KERNEL_TRACE, true, { GROUP_1D, 1, 1 } },
                    { KERNEL_SHADE, true, { GROUP_1D, 1, 1 } },
                    { KERNEL_RESOLVE, false, { GROUP_1D, 1, 1 } },
                    { KERNEL_BOUNCE_FILTER, false, { GROUP_1D, 1, 1 } },
                    { KERNEL_DEBUG, false, { GROUP_2D, GROUP_2D, 1 } },
                    { RT::ALPHA_RANGE_KERNEL, false, { GROUP_2D, GROUP_2D, 1 } } };
    set.maskedFunction = FUNCTION_MASKED;
    set.blendedFunction = FUNCTION_BLENDED;
    set.layoutVersion = RT_LAYOUT_VERSION;
    if (!tracer->loadKernels(set, error))
    {
        LL_WARNS("Luminous") << "Traced reflections: the kernels were refused: " << error << LL_ENDL;
    }
}

bool kernelsReady()
{
    RT::Tracer* tracer = Life::tracer();
    return tracer && tracer == sKernelsOn && tracer->kernelStatus() == CompileStatus::Ready;
}

void drawTracedReflections(const ShadeInputs& in)
{
    sTraced = false;
    sWaterTraced = false;
    sDebugDrawn = false;
    if (!optionOn() || !LuminousMetal::metal())
    {
        return;
    }
    const Life::FrameState fs = Life::frameNow();
    if (fs.mode == Life::Mode::Off || !fs.tracer || !fs.scene)
    {
        return;
    }
    if (fs.frameIndex == 0)
    {
        sTestBatches = 0;
    }
    if (!kernelsReady())
    {
        Life::fail(Life::Failure::Kernels, "the ray-tracing kernels are not ready");
        return;
    }
    Device* device = viewerDevice();
    if (!device || !gPipeline.mRT)
    {
        Life::fail(Life::Failure::Exception, "no Metal device or render targets");
        return;
    }
    LLRenderTarget& deferred = gPipeline.mRT->deferredScreen;
    GBuffer g;
    g.depth = deferred.getRHIDepth();
    g.albedo = deferred.getRHITexture(0);
    g.orm = deferred.getRHITexture(1);
    g.normal = deferred.getRHITexture(2);
    if (!g.depth || !g.albedo || !g.orm || !g.normal || g.depth->desc().samples > 1)
    {
        Life::fail(Life::Failure::Exception, "the G-buffer cannot be read by the rays");
        return;
    }
    if (!in.probes || !in.irradiance || !in.brdf || !in.lightFunc || !in.probeData ||
        in.probeBytes != sizeof(RTProbeData))
    {
        Life::fail(Life::Failure::Exception, "the reflection probes or the lighting's lookups cannot be read by the rays");
        return;
    }
    const ShadeScope shade_scope(in);
    const U32 width = g.depth->desc().width;
    const U32 height = g.depth->desc().height;
    Life::Core core = fs.core;
    core.x0 = std::min(core.x0, width);
    core.y0 = std::min(core.y0, height);
    core.w = std::min(core.w, width - core.x0);
    core.h = std::min(core.h, height - core.y0);
    const U32 core_pixels = core.w * core.h;
    const U32 view = debugView();
    if (!targets(*device, width, height, core_pixels, view != RT_VIEW_NONE, waterPossible(), bounceFilterOn()))
    {
        Life::fail(Life::Failure::Memory, "the traced reflections' targets could not be made");
        return;
    }

    RT::Tracer& tracer = *fs.tracer;
    RT::Scene& scene = *fs.scene;
    std::string why;
    // read each frame after frameNow()'s setTextures: the texture table may have grown and moved. Nothing from
    // here to the last batch may wait for the device to go idle (that would free this frame's released textures).
    const RT::Addresses a = scene.addresses();
    if (!culpritBuffer(*device, a.instanceCount))
    {
        Life::fail(Life::Failure::Memory, "the depth check's culprit counts could not be made");
        return;
    }
    RTSceneArgs args{};
    args.instances = a.instances;
    args.geometries = a.geometries;
    args.meshes = a.meshes;
    args.faces = a.faces;
    args.textures = a.textures;
    args.textureInfo = a.textureInfo;
    args.instanceCount = a.instanceCount;
    args.faceCount = a.faceCount;
    args.textureCount = a.textureCount;
    args.meshCount = a.meshCount;
    fillFrame(fs, width, height, core, view, in, sWaterFull, sBounceFull);
    args.candidateCap = sDispatch.frame.candidateCap;
    args.frameKey = sDispatch.frame.frameKey;
    args.layoutVersion = RT_LAYOUT_VERSION;
    // the probes' block of this frame (eye space): the shade kernel's probe selection reads it as the lighting does;
    // legacy faces inside a mirror probe trace as mirrors even when Linden's mirrors are off
    static RTProbeData traced_probes;
    const void* probe_data = in.probeData;
    if ((sDispatch.frame.leaveOut & RT_LEAVE_LEGACY) == 0u)
    {
        const LLViewerObject* mirror = tracedProbeData(*static_cast<const RTProbeData*>(in.probeData), traced_probes);
        probe_data = &traced_probes;
        if (mirror && fs.frameIndex == 0)
        {
            LL_INFOS("LuminousRT") << "Traced reflections: Linden's mirrors are off; legacy faces inside the mirror "
                                      "probe of object " << mirror->getID() << " trace as mirrors" << LL_ENDL;
        }
    }
    const std::span<const std::byte> probe_bytes(static_cast<const std::byte*>(probe_data), in.probeBytes);
    if (!scene.setSceneArgs(bytesOf(args), why) || !scene.setBuffer(RT_SLOT_PROBES, probe_bytes, why) ||
        !tracer.handOff(why))
    {
        Life::fail(Life::Failure::Exception, "the traced frame could not start: " + why);
        return;
    }

    const bool reflect = fs.mode == Life::Mode::Reflect || fs.mode == Life::Mode::CheckAndReflect ||
                         fs.mode == Life::Mode::Debug;
    const bool decides = fs.mode == Life::Mode::Check || fs.mode == Life::Mode::CheckAndReflect;
    const bool check = decides || fs.mode == Life::Mode::Debug || viewRunsCheck(view);

    Life::FrameReport report{};
    U32 batch_number = 0;

    // batch 0: the clear, and the classification when no check comes between
    {
        setBatch(0, sCulpritUsed, RT_BATCH_CHECK, 0);
        RT::BatchDesc b = batchDesc(&scene, "luminous rt clear");
        b.dispatches.push_back(clearDispatch());
        if (reflect && !check)
        {
            b.dispatches.push_back(classifyDispatch(g, core));
            if (sDispatch.frame.waterRays)
            {
                b.dispatches.push_back(classifyWaterDispatch(g, core));
            }
        }
        const RT::BatchReport r = tracer.submit(b);
        addBatch(report, r);
        ++batch_number;
        if (!statusOk(r.status, "traced reflections' clear", r.error))
        {
            return;
        }
    }

    if (check && core_pixels > 0)
    {
        RT::ListDesc list = listDesc(core_pixels);
        list.make = [&](U32 first, U32 n) { return checkBatch(&scene, g, first, n, ++batch_number); };
        const RT::ListResult r = tracer.traceList(list);
        addList(report, r);
        if (!statusOk(r.worst, "traced reflections' depth check", r.error))
        {
            return;
        }
        if (r.stopped)
        {
            Life::frameDone(report);
            return;
        }
        {
            const RT::BatchReport solid = tracer.submit(checkSolidBatch(&scene, core));
            addBatch(report, solid);
            ++batch_number;
            if (!statusOk(solid.status, "traced reflections' depth check", solid.error))
            {
                return;
            }
        }
        RTCounters c;
        if (!readCounters(tracer, c))
        {
            Life::fail(Life::Failure::Exception, "the depth check's counts could not be read");
            return;
        }
        if (decides || fs.mode == Life::Mode::Debug) // a debug render logs the shares; noteCheck decides nothing there
        {
            Life::CheckShares shares{};
            shares.agree = c.checkAgree + c.checkSky;
            shares.nearer = c.checkNearer;
            shares.fartherOrMissed = c.checkFarther + c.checkMissed;
            shares.excluded = c.checkExcluded;
            shares.solidNearer = c.checkSolidNearer;
            shares.solidFartherOrMissed = c.checkSolidFartherOrMissed;
            shares.checked = shares.agree + shares.nearer + shares.fartherOrMissed + shares.excluded;
            readCulprits(tracer, a.instanceCount, shares);
            if (!Life::noteCheck(shares))
            {
                return;
            }
        }
        sDebugDrawn = viewRunsCheck(view);
    }

    if (reflect && core_pixels > 0)
    {
        if (check)
        {
            setBatch(0, 0, RT_BATCH_REFLECT, 0);
            RT::BatchDesc b = batchDesc(&scene, "luminous rt classify");
            b.dispatches.push_back(classifyDispatch(g, core));
            if (sDispatch.frame.waterRays)
            {
                b.dispatches.push_back(classifyWaterDispatch(g, core));
            }
            const RT::BatchReport r = tracer.submit(b);
            addBatch(report, r);
            ++batch_number;
            if (!statusOk(r.status, "traced reflections' classification", r.error))
            {
                return;
            }
        }
        RTCounters c;
        if (!readCounters(tracer, c))
        {
            Life::fail(Life::Failure::Exception, "the traced reflections' entries could not be counted");
            return;
        }
        if (fs.frameIndex == 0 && sDispatch.frame.waterRays)
        {
            LL_INFOS("LuminousRT") << "Traced reflections: the water sends rays from " << c.waterEntries
                                   << " pixels (water at " << LLEnvironment::instance().getWaterHeight() << " m)"
                                   << LL_ENDL;
        }
        const U32 entries = std::min(c.entries, sEntryCapacity);
        bool stopped = false;
        if (entries > 0)
        {
            RT::ListDesc list = listDesc(entries);
            list.make = [&](U32 first, U32 n) { return traceBatch(&scene, g, first, n, ++batch_number); };
            const RT::ListResult r = tracer.traceList(list);
            addList(report, r);
            if (!statusOk(r.worst, "traced reflections", r.error))
            {
                return;
            }
            stopped = r.stopped;
            report.rays = r.done;
        }
        // the bounce filter once every entry is resolved (a Stop leaves entries unresolved: the frame as traced)
        bool filtered = false;
        if (sDispatch.frame.bounceFilter && entries > 0 && !stopped)
        {
            if (fs.frameIndex == 0)
            {
                LL_INFOS("LuminousRT") << "Traced reflections: the bounce filter smooths what glossy surfaces seen in "
                                          "mirrors reflect on" << LL_ENDL;
            }
            // a slow batch (kept) as in a list: two in a row end the render's tracing
            U32 slow_in_row = 0;
            for (U32 first = 0; first < entries; first += FILTER_BATCH)
            {
                const RT::BatchReport r =
                    tracer.submit(bounceFilterBatch(&scene, g, first, std::min(FILTER_BATCH, entries - first)));
                addBatch(report, r);
                ++batch_number;
                if (!statusOk(r.status, "traced reflections' bounce filter", r.error))
                {
                    return;
                }
                slow_in_row = r.slow ? slow_in_row + 1 : 0;
                if (slow_in_row >= 2)
                {
                    statusOk(RT::Status::Overran, "traced reflections' bounce filter", r.error);
                    return;
                }
            }
            filtered = true;
        }
        // a Stop between batches keeps what was traced; the rest of the frame keeps the untraced reflection
        sTraced = true;
        sFrame = LuminousMetal::context().frame;
        report.traced = true;
        if (!stopped && (view == RT_VIEW_SHARE || view == RT_VIEW_REASONS))
        {
            setBatch(0, 0, RT_BATCH_REFLECT, 0);
            RT::BatchDesc b = batchDesc(&scene, "luminous rt debug");
            RT::Dispatch d = dispatch(KERNEL_DEBUG, { core.w, core.h, 1 }, { GROUP_2D, GROUP_2D, 1 }, false);
            d.textures = { { RT_TEXTURE_RESULT, sResult.get(), Access::Read },
                           { RT_TEXTURE_PIXEL_INFO, sInfo.get(), Access::Read },
                           { RT_TEXTURE_DEBUG, sDebug.get(), Access::Write } };
            b.dispatches.push_back(std::move(d));
            const RT::BatchReport r = tracer.submit(b);
            addBatch(report, r);
            if (!statusOk(r.status, "traced reflections' debug view", r.error))
            {
                sTraced = false;
                return;
            }
            sDebugDrawn = true;
        }
        else if (view >= RT_VIEW_RAY_COUNT && view <= RT_VIEW_ORIGINS)
        {
            // drawn by the classification (rays, guard, origins), the trace (start normal) and the resolve (bounces)
            sDebugDrawn = true;
        }
        else if (view == RT_VIEW_BOUNCE_FILTER && filtered)
        {
            sDebugDrawn = true; // drawn by the bounce filter
        }
    }
    if (sDebugDrawn)
    {
        sFrame = LuminousMetal::context().frame;
    }
    Life::frameDone(report);
}

void bindTracedReflection(LLGLSLShader& soften)
{
    pollKernels();
    if (!LuminousMetal::metal())
    {
        return;
    }
    const bool traced = sTraced && !gCubeSnapshot && sFrame == LuminousMetal::context().frame && sResult.notNull();
    Texture* texture = traced ? sResult.get() : standIn();
    const S32 channel = soften.enableTexture(LLShaderMgr::LUMINOUS_RT_REFLECTION, LLTexUnit::TT_TEXTURE);
    if (channel >= 0 && texture)
    {
        LLTexUnit* unit = gGL.getTexUnit(channel);
        unit->bindTexture(LLTexUnit::TT_TEXTURE, texture, false);
        unit->setTextureAddressMode(LLTexUnit::TAM_CLAMP);
        unit->setTextureFilteringOption(LLTexUnit::TFO_POINT);
    }
    soften.uniform4f(LLShaderMgr::LUMINOUS_RT, traced ? 1.f : 0.f, 0.f, 0.f, 0.f);
}

void bindTracedGlow(LLGLSLShader& extract)
{
    if (!LuminousMetal::metal())
    {
        return;
    }
    const bool traced = sTraced && !gCubeSnapshot && sFrame == LuminousMetal::context().frame && sGlow.notNull();
    Texture* texture = traced ? sGlow.get() : standIn();
    const S32 channel = extract.enableTexture(LLShaderMgr::LUMINOUS_RT_GLOW, LLTexUnit::TT_TEXTURE);
    if (channel >= 0 && texture)
    {
        LLTexUnit* unit = gGL.getTexUnit(channel);
        unit->bindTexture(LLTexUnit::TT_TEXTURE, texture, false);
        unit->setTextureAddressMode(LLTexUnit::TAM_CLAMP);
        unit->setTextureFilteringOption(LLTexUnit::TFO_POINT);
    }
    extract.uniform4f(LLShaderMgr::LUMINOUS_RT, traced ? 1.f : 0.f, 0.f, 0.f, 0.f);
}

void bindTracedWater(LLGLSLShader& water)
{
    if (!LuminousMetal::metal())
    {
        return;
    }
    const bool traced = sTraced && sWaterTraced && !gCubeSnapshot && sFrame == LuminousMetal::context().frame &&
                        sWater.notNull();
    Texture* texture = traced ? sWater.get() : standIn();
    const S32 channel = water.enableTexture(LLShaderMgr::LUMINOUS_RT_WATER, LLTexUnit::TT_TEXTURE);
    if (channel >= 0 && texture)
    {
        // point filtering: alpha holds a hit's distance, 0 for none or -1 for no water ray, which must not mix with
        // their neighbours
        LLTexUnit* unit = gGL.getTexUnit(channel);
        unit->bindTexture(LLTexUnit::TT_TEXTURE, texture, false);
        unit->setTextureAddressMode(LLTexUnit::TAM_CLAMP);
        unit->setTextureFilteringOption(LLTexUnit::TFO_POINT);
    }
    // y: the share every water ray's answer has (luminous_rt_classify_water), which the texture's alpha no longer holds;
    // z: how much of the ripples' turn the traced reflection takes per unit of the water's refraction scale above
    static LLCachedControl<F32> water_ripple(gSavedSettings, "LuminousRTWaterRipple", 3.f);
    water.uniform4f(LLShaderMgr::LUMINOUS_RT, traced ? 1.f : 0.f, traced ? sDispatch.frame.strength : 0.f,
                    llmax((F32)water_ripple, 0.f), 0.f);
}

void drawDebugView(LLRenderTarget* screen)
{
    const U32 view = debugView();
    if (view == RT_VIEW_NONE || !sDebugDrawn || gCubeSnapshot || !screen || !LuminousMetal::metal() ||
        sFrame != LuminousMetal::context().frame || sDebug.isNull() || !sDebugFull)
    {
        return;
    }
    Device* device = viewerDevice();
    Texture* target = screen->getRHITexture(0);
    if (!device || !target)
    {
        return;
    }
    Pipeline* pipeline = debugPipeline(target);
    if (!pipeline)
    {
        return;
    }
    Encoder& encoder = device->encoder();
    RenderPassDesc pass;
    pass.native = true;
    pass.name = "luminous rt debug view";
    pass.colorCount = 1;
    pass.color[0].texture = target;
    pass.color[0].load = LoadAction::Load;
    pass.color[0].store = StoreAction::Store;
    if (!encoder.beginRenderPass(pass))
    {
        return;
    }
    encoder.setPipeline(pipeline);
    encoder.setNativeTexture(NativeStage::Fragment, 0, sDebug.get());
    encoder.draw(PrimitiveType::Triangles, 0, 3);
    encoder.endRenderPass();
}

U32 bytesPerPixel()
{
    // result 8, pixel information 1, glow 1, one entry 8 per core pixel, the debug view 8 while one is on, the water's
    // result 8 and a second entry 8 while water rays are possible, the bounce filter's 8 + 8 + 4 while it runs
    return U32(8 + 1 + 1 + sizeof(RTPixelEntry)) + (debugView() != RT_VIEW_NONE ? 8U : 0U) +
           (waterPossible() ? U32(8 + sizeof(RTPixelEntry)) : 0U) + (bounceFilterOn() ? 20U : 0U);
}

U64 fixedBytes()
{
    return U64(MAX_BATCH) * RT_MAX_RAYS * (sizeof(RTHit) + sizeof(RTRayResult)) + sizeof(RTCounters);
}

void releaseTargets()
{
    sTraced = false;
    sWaterTraced = false;
    sDebugDrawn = false;
    sResult = nullptr;
    sInfo = nullptr;
    sDebug = nullptr;
    sGlow = nullptr;
    sWater = nullptr;
    sBounce = nullptr;
    sBounceHit = nullptr;
    sBounceSurface = nullptr;
    sEntries = nullptr;
    sHits = nullptr;
    sResults = nullptr;
    sCounters = nullptr;
    sCulprits = nullptr;
    sCulpritWords = 0;
    sCulpritUsed = 0;
    sWidth = 0;
    sHeight = 0;
    sEntryCapacity = 0;
    sDebugFull = false;
    sWaterFull = false;
    sBounceFull = false;
}
} // namespace LuminousRT

/**
 * @file luminousphotomode.h
 * @brief Photo mode: the one switch for everything Luminous adds to rendering.
 *
 * $LicenseInfo:firstyear=2026&license=fsviewerlgpl$
 * Luminous Viewer Source Code
 * Copyright (C) 2026, Catten Carter
 * Based on the Phoenix Firestorm Viewer, Copyright (C) 2026,
 * The Phoenix Firestorm Project, Inc.
 * The idea of volumetric light by shadow-map marching is from the Black Dragon
 * Viewer by NiranV Dean; sun shafts follow Kenny Mitchell, GPU Gems 3 (2007).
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
#ifndef LUMINOUS_PHOTO_MODE_H
#define LUMINOUS_PHOTO_MODE_H

#include "stdtypes.h"
#include "llsd.h"

#include <string>
#include <functional>
#include <vector>

class LLGLSLShader;
class LLPanel;
class LLRenderTarget;
class LLVOAvatar;

/**
 * Luminous's rendering for pictures: light, lens and colour effects added to
 * Firestorm's. **Always on**, and kept quick: the costly effects are drawn
 * only in the rendered picture unless the user wants them live (each
 * effect's button), and the live view shows Firestorm's own in their place.
 *
 * Each feature has its own settings. The pipeline asks here rather than
 * reading them, so that what draws when lives in one place.
 */
namespace LuminousPhotoMode
{
    /// True with the OpenGL renderer; with Metal while LuminousMetalPhotoModeDev
    /// is on, each effect then by its own switch (LuminousMetal::on). Asked so
    /// that photo mode's hooks in Firestorm's files stay marked as such. Off,
    /// every feature below is off, and nothing of photo mode is drawn,
    /// allocated or bound.
    bool isOn();
    /// Renders (accumulated frames, read back as light): with OpenGL always,
    /// with Metal once the render group's native passes are on.
    bool rendersAvailable();
    /// rendersAvailable(); when not, the notice that a render needs OpenGL.
    bool rendersAvailableOrSay();
    /// What the sidebar and the ways into a render say when photo mode is off.
    std::string needsOpenGLText();
    /// isOn(); when off, a notice that photo mode needs OpenGL first. For the
    /// commands that start a render.
    bool availableOrSay();
    /// While photo mode is off, and with it the sidebar: shows Firestorm's own
    /// controls for what the sidebar sets, which Luminous hides in `which` --
    /// "display" (Preferences > Graphics) or "phototools". Called from each
    /// one's postBuild; does nothing while photo mode is on. The lists are in
    /// luminousphotomode.cpp, at its end.
    void showFirestormControls(LLPanel* window, const std::string& which);

    /// A feature is wanted: photo mode is on and so is the feature. Each
    /// decides whether its shaders are built (and buffers allocated), so the
    /// answer may only change through a reload -- which the listeners on these
    /// settings do.
    bool volumetricLight();
    bool projectorBeams();
    bool sunShafts();
    bool vignette();

    /// The costly effects can be kept for renders (LuminousPhoto*RenderOnly):
    /// left out of the live preview, which shows Firestorm's own in their
    /// place where it has one, and drawn in every picture -- Luminous's
    /// renders, Firestorm's snapshots. Each ...Now() says whether the effect is drawn in this
    /// frame; its shaders are built while it is wanted at all, so the switch
    /// between preview and picture needs no reload. Depth of field's is
    /// drawsDepthOfField().
    bool volumetricLightNow();
    bool projectorBeamsNow();
    bool softShadowsNow();
    bool ambientOcclusionNow();
    /// How much Firestorm's softening pass blurs ambient occlusion while
    /// photo mode's is on (LuminousPhotoAOSoften): the y of
    /// RenderShadowGaussian, set with GTAO's other settings.
    F32 aoSoften();
    bool reflectionsNow();
    bool bloomNow();
    /// A picture with light the live preview did not have -- an effect kept
    /// for renders, drawn before the exposure is measured -- meters it afresh
    /// instead of easing on from the preview's (LLPipeline::generateExposure
    /// without history). In a still scene that is where the easing would end.
    bool meterAfresh();

    /// Called from LLPipeline::allocateScreenBufferInternal and
    /// releaseScreenBuffers, beside Firestorm's own post-process buffers.
    /// Alpha sorting, in a render's frame of several: (frame + 0.5) / frames,
    /// each worn see-through pixel drawn solid where its alpha is above a
    /// threshold that steps evenly through the frames from one offset per
    /// pixel, so their average is its alpha and every layer sorts by depth;
    /// -1 otherwise (LLDrawPoolAlpha, the alpha shaders' rigged variants).
    F32 alphaSortStep();
    /// Alpha sorting in the live view (and a single-frame picture): worn
    /// see-through things drawn in their place by distance among the rest,
    /// instead of before them all.
    bool alphaSortLive();
    /// Alpha sorting drawn now: worn alpha's depth only where it covers
    /// half, blended materials cut below their minimum alpha, and worn mesh's
    /// glare only as far as its texture covers. Off -- and the live view when
    /// it is kept for renders -- is Second Life's drawing exactly, to
    /// compare with.
    bool alphaSortFix();
    /// Faint worn layers drawn as Second Life draws them, writing their
    /// depth (LuminousPhotoAlphaSortFaintSL).
    bool alphaSortFaintAsSecondLife();
    void allocateBuffers(U32 resX, U32 resY);
    void releaseBuffers();
    /// A 1 x 1 shadow map read in place of an empty projector slot's: the
    /// sun pass reads both slots' maps always, and Apple's GL gives a map
    /// its memory once it is read -- 250 MB at the peak of a render at
    /// twice a 2560-wide window, no projector casting shadows.
    void allocateNoSpotShadow();
    LLRenderTarget* noSpotShadow(); ///< null until allocated
    /// At start-up (LLAppViewer::init), once per install: a word on a Mac
    /// with less than 16 GB about what Luminous needs.
    void warnIfLowMemory();
    /// After a render (LuminousHDRSnapshot::takeAndSave): the effects'
    /// targets, sized to the picture, given back.
    void releaseRenderSizedTargets();

    /// Adds photo mode's light to the HDR frame, before exposure and
    /// tonemapping: volumetric light, projector beams, then sun shafts. Called from
    /// LLPipeline::renderFinalize, only while isOn().
    void render(LLRenderTarget* hdr_screen);

    /// Darkens the HDR frame's corners, after the exposure has been measured
    /// and before tonemapping. Called from LLPipeline::renderFinalize, only
    /// while isOn().
    void renderVignette(LLRenderTarget* hdr_screen);

    /// Photo mode's lens, after depth of field and before tonemapping:
    /// clarity, halation, bloom, streaks, flare, chromatic aberration and
    /// distortion. scratch is a frame-sized HDR target free at that point;
    /// the effects that draw the whole frame anew go back and forth between
    /// the two. Returns the one that holds the frame at the end.
    bool bloom();
    bool chromaticAberration();
    LLRenderTarget* renderLens(LLRenderTarget* hdr_screen, LLRenderTarget* scratch);
    /// Live, in a shape chosen on the Render tab: what a render will keep,
    /// the rest dimmed, drawn from src into dst. False (nothing drawn) in a
    /// snapshot, with the interface hidden, or in the window's own shape.
    bool renderPictureFrame(LLRenderTarget* src, LLRenderTarget* dst);

    /// Photo mode's depth of field, LuminousPhotoDoF: Firestorm's, with its
    /// focus and its lens settings, but blurred at full resolution in HDR,
    /// before tonemapping. depthOfField() says whether its shader is built;
    /// drawsDepthOfField() whether it replaces Firestorm's blur this frame
    /// (it falls back to Firestorm's if its shader did not build).
    bool depthOfField();
    bool drawsDepthOfField();
    /// Whether depth of field (RenderDepthOfField) is drawn in this frame:
    /// false in the live view while it is kept for renders
    /// (LuminousPhotoDepthOfFieldRenderOnly). LLPipeline::renderDoF still
    /// follows the focus then, so a render is focused as the live view is.
    bool depthOfFieldNow();

    /// The target Firestorm's circle-of-confusion pass draws into for the
    /// blur below, at the frame's size, with mip levels its flush makes.
    LLRenderTarget* depthOfFieldSource(U32 width, U32 height);
    /// The blur itself, called from LLPipeline::renderDoF after Firestorm's
    /// circle-of-confusion pass has written colour and blur radius to cof
    /// (depthOfFieldSource(), or any target, which is then copied there).
    /// Writes hdr_screen's colour; max_cof is the largest radius, in pixels.
    void renderDepthOfField(LLRenderTarget* cof, LLRenderTarget* hdr_screen, F32 max_cof);

    /// Photo mode's soft shadows, LuminousPhotoSoftShadows: sharp at contact,
    /// softening with the distance to what casts them (shadowUtil.glsl,
    /// LUMINOUS_SOFT_SHADOWS). The sun's shadow maps are then bound without
    /// hardware comparison, so this decides both the shaders' define and
    /// LLPipeline::allocateShadowBuffer's compare mode; its listeners reload
    /// both.
    bool softShadows();
    /// Called from LLPipeline::bindDeferredShader, beside the shadow bias.
    void bindShadowUniforms(LLGLSLShader& shader);
    /// Shadow strength (LuminousPhotoShadowStrength): how much light the
    /// sun's, moon's and projectors' shadow maps take, live and in pictures,
    /// for every shader that reads them -- from LLPipeline::bindShadowMaps,
    /// which the deferred, alpha and water passes all go through.
    void bindShadowStrength(LLGLSLShader& shader);

    /// Contact shadows (LuminousPhotoContactShadows): short, sharp shadows
    /// where things touch, traced on screen toward the light in Firestorm's
    /// sun-shadow pass (sunLightF / sunLightSSAOF) and projector pass
    /// (spotLightF), and laid over the shadow maps' shadow there. Their uniforms are bound with every
    /// deferred shader; luminous_contact_length 0 leaves them out.
    bool contactShadows();
    bool contactShadowsNow();
    void bindContactShadowUniforms(LLGLSLShader& shader);

    /// Accumulated snapshots: while one is taken, each frame's camera is
    /// shifted by a fraction of a pixel (LLViewerCamera::setPerspective asks
    /// here) and the soft shadows' and AO's noise is seeded afresh, so that
    /// averaging the frames smooths edges and noise alike.
    /// Photo mode's sun shadow maps, square, LuminousPhotoShadowMapSize on a
    /// side; 0 when Firestorm's sizing applies (photo mode off, or the setting 0).
    U32 shadowMapSize();
    /// While a Luminous snapshot renders: the shadow maps at their chosen size
    /// (the snapshot reallocates them).
    /// size: the render's own choice of shadow map size (smaller where
    /// memory is short), 0 for LuminousPhotoShadowMapSize.
    void setSnapshotShadows(bool on, U32 size = 0);
    /// The largest side for the two projector shadow maps
    /// (LLPipeline::allocateShadowBuffer).
    U32 spotShadowMapLimit();
    /// A render of more than one frame is being drawn: its jittered frames
    /// smooth the edges, so the anti-aliasing pass and its buffers are left
    /// out (LLPipeline::allocateScreenBufferInternal).
    bool averagingFrames();
    /// Film grain after Firestorm's sharpening: renderFinalize says whether
    /// this frame's sharpening pass follows its tonemap pass. If so, the Look
    /// leaves grain out and bindGrainUniforms gives it to the sharpening.
    void setGrainAfterSharpening(bool on);
    void bindGrainUniforms(LLGLSLShader& shader);
    /// A dither of one step where the picture becomes eight bits (the tonemap
    /// or sharpening pass writing the finished picture); none for finer.
    void bindDither(LLGLSLShader& shader, bool eight_bit);
    /// Low quality in the live view, for the effects where it saves
    /// (LuminousPhotoLowQualityLive*): volumetric light (and sun shafts),
    /// projector beams and GTAO at half size, and Firestorm's shadow maps;
    /// never in a picture.
    enum class LiveQuality { Volumetric, Shadows, Beams, AO };
    constexpr LiveQuality LIVE_QUALITIES[] = { LiveQuality::Volumetric, LiveQuality::Shadows, LiveQuality::Beams, LiveQuality::AO };
    const char* lowQualityLiveSetting(LiveQuality effect);
    /// Whether this frame draws the effect at full quality: always in a
    /// picture (any of Firestorm's snapshots too), live unless its low
    /// quality is ticked.
    bool fullQuality(LiveQuality effect);
    /// The size the volumetric light is marched at this frame, for a width x height frame: the frame's own in a
    /// picture, or live at full quality; live at low quality, half of the window above half its size, and never
    /// more than LuminousPhotoVolumetricLiveMegapixels million pixels (the same share of the frame each way). True
    /// when smaller than the frame: it is drawn into a sum of that size and added to the frame through bloom's tent.
    bool volumetricLiveSize(U32 width, U32 height, U32& size_w, U32& size_h);

    /// Photo mode's live view (LuminousPhotoLiveScale): while a shot is set
    /// up, the 3D frame renders at this fraction of the window's pixels each
    /// way and is scaled up to it (upscaling() then), the interface drawn
    /// sharp over it. 0 in the setting, Standard, as Luminous ships: one pixel
    /// per point, one over the backing scale of the screen the window is on,
    /// so a Retina display renders as many pixels as a standard one of its
    /// size, and a 1x display all of its own. 1 -- full -- when photo mode is
    /// off, with FXAA, while MetalFX temporal is held at full size
    /// (temporalHeldAtFull), and while a FullResolution is held. LLPipeline sizes the main
    /// targets by it (never the reflection probes' or mirrors').
    F32 liveRenderScale();
    /// The scale the setting comes to, photo mode on or off (for the window): full with FXAA unless MetalFX temporal
    /// scales, and while MetalFX temporal is held at full size.
    F32 chosenLiveScale();
    /// The scale the Preview resolution setting itself comes to, FXAA and MetalFX temporal aside: Standard is one
    /// over the display's backing scale.
    F32 settingLiveScale();
    /// MetalFX temporal (LuminousMetalFXTemporal) at the chosen preview resolution: Off -- switched off, or Metal
    /// cannot run it here (OpenGL, no temporal scaler) -- Scales, or rests: at full size there is nothing to scale,
    /// and below a third each way (Quarter) is beyond the scaler's range, where the plain filter scales.
    enum class Temporal { Off, Scales, RestsAtFull, RestsBeyondRange };
    Temporal temporal();
    /// MetalFX temporal would scale the live view (Scales) but cannot (LuminousMetal::temporalUsable false: refused at
    /// the window's size): the live view is at full size then (chosenLiveScale), never smaller and scaled up the plain
    /// way.
    bool temporalHeldAtFull();
    /// The grey line under the MetalFX temporal check boxes while it rests, or while it is held at full size for the
    /// window's size; empty otherwise.
    std::string temporalRestText();
    /// FXAA keeps the live view at full size (chosenLiveScale; FXAA sets the window's viewport on its target): FXAA
    /// is chosen and MetalFX temporal, which smooths the edges in its place, is Off.
    bool fxaaKeepsFullSize();
    /// FXAA is left out of this frame: the live view is smaller than the window for MetalFX temporal, and FXAA draws
    /// at the window's size (a frame not drawn for the scaler, as it settles). Where MetalFX cannot scale
    /// (LuminousMetal::temporalUsable false), the live view is at full size and FXAA runs.
    bool fxaaLeftOut();
    /// The screen MetalFX temporal would scale to, from the window's pixels: Retina where the window has a Retina
    /// screen's pixels (HiDPI on, a backing scale of 2), HiDPIOff on a Retina screen with HiDPI off, NotRetina on a
    /// screen of one pixel per point. Away from Retina, the live view MetalFX builds up has pixels large enough to see:
    /// the edges of what moves look grainy, without anti-aliasing, until they settle.
    enum class TemporalScreen { Retina, HiDPIOff, NotRetina };
    TemporalScreen temporalScreen();
    /// Called from settings_setup_listeners: switching MetalFX temporal on away from Retina (temporalScreen) asks
    /// first, and Cancel switches it off again; switched on where the live view is at full size or at Quarter, it
    /// sets Preview resolution to Half (Three quarters away from Retina), with a tip; choosing full size while it is
    /// on says that it rests. Only for the user's own changes in the world, never while settings are set together
    /// (settingTipsHeld).
    void initTemporalTips();
    /// Held while Luminous sets settings for the user rather than the user setting them -- the Optimise window's
    /// measures, Apply and Put back, the settings for the Mac at the first start -- so that the tips that answer the
    /// user's own change of a setting stay quiet, as they do while a HoldShaderRebuilds is held (a style, a preset,
    /// a tab's reset, Preferences' Cancel).
    class HoldSettingTips
    {
    public:
        HoldSettingTips();
        ~HoldSettingTips();
        HoldSettingTips(const HoldSettingTips&) = delete;
        HoldSettingTips& operator=(const HoldSettingTips&) = delete;
    };
    /// A HoldSettingTips or a HoldShaderRebuilds is held.
    bool settingTipsHeld();
    /// The present pass scales a smaller frame up to the window.
    bool upscaling();
    /// The main targets are smaller than the world view: the live view is
    /// rendered at a smaller scale and must be scaled up when presented.
    bool liveViewSmaller();
    /// Held while a snapshot renders, so that it renders at full resolution:
    /// the first hold puts the main targets back to full size (and asks for
    /// one warm-up frame, takeWarmUp, so that reflections have a full-size
    /// frame to read); the last one lets the live scale return. `wanted`
    /// false holds nothing (a preview thumbnail, never saved), and with photo
    /// mode off a hold does nothing at all.
    class FullResolution
    {
    public:
        explicit FullResolution(bool wanted = true);
        ~FullResolution();
        FullResolution(const FullResolution&) = delete;
        FullResolution& operator=(const FullResolution&) = delete;
    private:
        bool mHeld;
    };
    /// True once after a hold has put the targets back to full size, or when
    /// the caller says it reallocated them (in photo mode, for the first frame
    /// of an accumulated snapshot): the caller draws one frame, unread, before
    /// the one it keeps, so that screen-space reflections have a frame to
    /// read. warmingUp() is true while it does, so that no snapshot takes it.
    bool takeWarmUp(bool reallocated);
    void setWarmingUp(bool on);
    bool warmingUp();
    /// The next takeWarmUp is true: a render's piece starts with a frame of
    /// its own for the reflections to read, not the piece before's.
    void askWarmUp();

    /// Held round all the frames of one of Luminous's renders. A render
    /// larger than the window makes rawSnapshot size the targets up to the
    /// picture and back down again; under the hold they stay at the
    /// picture's size from frame to frame (keepSnapshotTargets, asked by
    /// rawSnapshot instead of sizing them down), and the hold's end has the
    /// next frame size them for the window. Resizing every frame would empty
    /// the scene map that reflections read, and leave a full set of targets
    /// behind each frame until LLImageGL::flushDeletedTextures.
    class KeepSnapshotTargets
    {
    public:
        KeepSnapshotTargets();
        ~KeepSnapshotTargets();
        KeepSnapshotTargets(const KeepSnapshotTargets&) = delete;
        KeepSnapshotTargets& operator=(const KeepSnapshotTargets&) = delete;
    };
    bool keepSnapshotTargets();
    bool keepingSnapshotTargets(); ///< held, without noting anything kept

    /// Held while settings are set together -- a style, a preset, a tab's
    /// reset -- so that the shaders are rebuilt once, as the hold ends, and
    /// not once for every setting that changes them (handleSetShaderChanged
    /// rebuilds all of them at once). Apple's OpenGL keeps about 1.5 MB of
    /// every rebuild, and without the hold twenty styles applied in turn
    /// rebuild them 28 times.
    class HoldShaderRebuilds
    {
    public:
        HoldShaderRebuilds();
        ~HoldShaderRebuilds();
        HoldShaderRebuilds(const HoldShaderRebuilds&) = delete;
        HoldShaderRebuilds& operator=(const HoldShaderRebuilds&) = delete;
    };
    /// True while held: the rebuild asked for is noted, for the hold's end.
    bool holdShaderRebuild();
    /// On Metal, true while held: the pipeline's buffers asked to be made again (releaseGLBuffers and
    /// createGLBuffers) are made again once, as the hold ends, before the shaders. Metal gives each set of targets
    /// its memory at once and keeps the sets it replaces until the frame ends, so a change of graphics level,
    /// whose settings each made them again, held eight sets at once (7-10 GB at a 5K window). False on OpenGL.
    bool holdBufferRebuild();

    bool holdExposure(); ///< a frame after the first of an accumulated render: keep the exposure
    void setAccumulationFrame(S32 frame); ///< -1 when no snapshot is being accumulated
    void setAccumulationFrames(S32 frames); ///< how many the render has; 0 after it
    /// A render's margin (LuminousSnapshotMargin): the frame is drawn this
    /// much larger each way, with the field of view widened to match, and the
    /// picture cut from its middle -- so that what looks at its neighbours on
    /// screen (reflections, GTAO, contact shadows, depth of
    /// field, bloom) has something there at the picture's edges. 1 without.
    /// Depth of field takes its focal length, and the lens effects their
    /// corners, from the picture, not the larger frame.
    void setFrameMargin(F32 scale);
    F32 frameMarginScale();
    /// The frame scale (as setFrameMargin's) a render of a picture of this shape needs to have the sun, or the moon at
    /// night, in its frame: the sun shafts take their mask from the sky round it on screen and the lens flare its
    /// light, both fading as it leaves the frame. A shape narrower than the window (a square, an Insta print) cuts off
    /// a sun the live view shows. 0 when neither is drawn, or the live view does not show the sun either; at most 2.
    F32 sunFrameScale(F32 picture_aspect);
    /// How much larger a render's frame is than its usual margin, for the sun (sunFrameScale): the shafts' radius is
    /// that much smaller, keeping its size in the picture. 1 after the render.
    void setSunWidening(F32 widening);
    bool snapshotJitter(F32& x, F32& y);  ///< in pixels, -0.5 to 0.5
    /// The live view's jitter for MetalFX temporal, in clip units, for a perspective set up for this rect: the main
    /// world view's only, never a preview's, a probe's, a snapshot's or a render frame's. False without.
    bool liveJitter(S32 x, S32 y_from_bottom, S32 width, S32 height, F32& ndc_x, F32& ndc_y);
    /// Film grain for MetalFX temporal's present, drawn on the scaled frame (0 without); size in pixels of a
    /// 1080-line frame.
    F32 grainAfterUpscale(F32& size);

    /// Depth of field and soft shadows sampled across the frames of an
    /// accumulated render (LuminousSnapshotSampledDoF, ...SampledShadows):
    /// each frame looks through another point of the lens's aperture, its
    /// focus plane held, and draws the sun's shadows from another point of
    /// its disc, so the frames' average blurs and softens as a lens and the
    /// sun do -- through hair and leaves too, which a depth-buffer blur
    /// cannot. Each frame's own blur gives what the sampled aperture does not
    /// and a share to fill the gaps between the samples (lensShare, lensFill,
    /// cofF.glsl); the soft shadows' softness is scaled down the same way. renderDoF notes the focus and the aperture its circle of
    /// confusion implies (noteDepthOfField); setPerspective asks
    /// snapshotLens; generateSunShadow, jitterShadowCaster.
    void noteDepthOfField(F32 focus, F32 aperture); ///< metres: the distance in focus, the aperture's radius
    /// Second Life's depth of field runs on the finished picture, after the
    /// lens distortion has moved it: its circle-of-confusion pass reads each
    /// pixel's depth where the distortion took the pixel from (cofF.glsl).
    /// Lens blur comes before the distortion, so after_lens is false there.
    void bindDistortedDepth(LLGLSLShader& shader, bool after_lens);
    bool snapshotLens(F32& x, F32& y, F32& focus);  ///< this frame's point in the aperture, eye-space metres
    F32 lensShare(F32 aperture);                    ///< sampled aperture over the f-number's; 0 unless sampled
    F32 lensFill();                                 ///< of the sampled blur, what each frame's own keeps
    void jitterShadowCaster(LLVector3& caster_dir); ///< toward the sun or moon: moved across its disc
    /// The tangent radius of the light each frame's soft shadow filter spreads round the frame's point on the
    /// sun's disc (luminous_shadow_softness), 0 when soft shadows are not drawn now
    F32 shadowFillRadius();

    /// Photo mode's ambient occlusion, LuminousPhotoAO: GTAO in place of
    /// Linden's (aoUtil.glsl, LUMINOUS_GTAO), where Firestorm computes AO --
    /// so it needs ambient occlusion on, as Firestorm's does.
    bool ambientOcclusion();
    /// Photo mode's screen-space reflections (LuminousPhotoSSR, with
    /// Firestorm's RenderScreenSpaceReflections on): screenSpaceReflUtil.glsl
    /// under LUMINOUS_SSR, a mipmapped scene map, and their uniforms.
    bool reflections();
    void bindSSRUniforms(LLGLSLShader& shader);
    /// Firestorm's screen-space reflections (RenderScreenSpaceReflections, on at Ultra) kept for pictures: with
    /// photo mode on, unless LuminousScreenSpaceReflectionsLive. The live view then copies no scene map and marches
    /// no reflections; it has the probes' reflections, as Firestorm's Ultra on a Mac.
    bool screenReflectionsKept();
    /// Whether this frame copies itself into the scene map for the next frame's march: always unless kept, and in
    /// every picture's frame.
    bool screenReflectionsCopyNow();
    /// Whether this frame's march is skipped (reflectionProbeF.glsl's luminous_ssr_skip): kept, and a live frame or
    /// a picture's first, whose scene map holds no frame before it (its warm-up frame: screenReflectionsWantWarmUp).
    bool screenReflectionsSkippedNow();
    /// Kept, and the scene map holds no frame: a snapshot draws one warm-up frame first (takeWarmUp).
    bool screenReflectionsWantWarmUp();
    /// The scene map is made at the main targets' size, not 1x1: the reflections are not kept, or a picture is
    /// being taken (a picture's frame, or a render holding its targets, KeepSnapshotTargets).
    bool sceneMapAtFrameSize();
    /// LLPipeline's scene map: copied this frame; not copied this frame (kept, live; it goes back to 1x1);
    /// made anew, empty.
    void sceneMapCopied();
    void sceneMapSkipped();
    void sceneMapEmptied();
    /// Called from LLPipeline::bindDeferredShader, beside the shadow bias.
    void bindAOUniforms(LLGLSLShader& shader);
    /// The share of GTAO the deferred lamps and projectors take
    /// (`LuminousPhotoAOLights`), 0 unless GTAO is drawn in this frame.
    void bindAOOnLights(LLGLSLShader& shader);
    /// With low quality live for GTAO: GTAO drawn at half size and multiplied
    /// into light_target's ambient occlusion, which the sun pass then left at
    /// 1 (luminous_gtao 2). Called after the sun pass, before the softening.
    void renderHalfGTAO(LLRenderTarget* light_target);

    /// Photo mode's Look (tonemapUtilF.glsl, LUMINOUS_LOOK): exposure,
    /// contrast, saturation, white balance, black and white and sepia on the
    /// exposed scene-linear frame, and a choice of tonemapper -- Firestorm's
    /// two, AgX, AgX Punchy, Hable's filmic. At its defaults it changes
    /// nothing. Always on in photo mode with OpenGL; with Metal by its switch.
    bool look();
    /// Called from LLPipeline::tonemap, after Firestorm's own uniforms.
    void bindLookUniforms(LLGLSLShader& shader);
    /// The settings the Look tab's Reset button puts back.
    void resetLook();
    /// The settings named, comma-separated, back to their defaults (a tab's Reset button, Luminous.ResetSettings).
    void resetSettings(const std::string& names);

    /// Colour lookup tables (.cube) for the Look's last step
    /// (LuminousPhotoLUT, by name; LuminousPhotoLUTStrength). Luminous's own
    /// are in app_settings/luminous_luts; the user's in
    /// user_settings/luminous_luts, where importLUT copies a chosen file.
    std::vector<std::string> lutNames(); ///< Luminous's first, then the user's
    bool importLUT(const std::string& path, std::string& name, std::string& error);

    /// Saved shots: the camera's place and aim (global, so a shot belongs to
    /// a place), the field of view, and depth of field's settings -- on or
    /// off, f-number, focal length, largest blur. The aim is the camera's focus,
    /// which is also where depth of field focuses. Per account, in
    /// luminous_shots.xml. Going to a shot more than 256 m from the avatar is
    /// refused: the camera cannot reach it.
    std::vector<std::string> shotNames();
    bool saveShot(const std::string& name);
    bool goToShot(const std::string& name, std::string& error);
    bool deleteShot(const std::string& name);

    /// Presets: everything set on the Lighting, Tone, Colour and Effects
    /// tabs under a name -- each effect's switch and whether it is kept for
    /// the picture, every slider, the LUT -- but not the camera, which
    /// saved shots keep, nor the Render and Settings tabs. One
    /// LLSD file each in user_settings/luminous_presets, to share by copying.
    /// A preset is complete: what it does not name goes back to its default.
    /// Luminous ships none (its styles do that job, with light and camera).
    std::vector<std::string> presetNames();
    bool applyPreset(const std::string& name);
    /// Luminous's environments (app_settings/luminous_environments): skies
    /// made for photographing people, each a sky's settings and the sun's
    /// height it was made for. Shown as the personal environment, on this
    /// screen only, as Personal Lighting does.
    std::vector<std::string> environmentNames();
    /// The user's own PBR skies in inventory known so far, as (name, Sky menu
    /// value) sorted by name; scanInventorySkies asks about the rest (each
    /// sky's asset fetched once) and calls `changed` as answers come.
    std::vector<std::pair<std::string, std::string>> inventoryPBRSkies();
    void scanInventorySkies(std::function<void()> changed);
    /// Luminous's environments as environment items in #Luminous/Environments,
    /// once per account (at login).
    void addEnvironmentsToInventory();
    /// True, and counted off, for each "Setting updated" alert a grid sends
    /// back for the items addEnvironmentsToInventory just made (OpenSim
    /// confirms every settings item made; Second Life sends none), so they
    /// do not fill the chat.
    bool takeOwnSettingAlert();
    /// Shows the environment of that name, its sun from the direction it
    /// came from before and at the height it was made for; "" the region's
    /// own sky again. LuminousEnvTemplate, ...EnvSunAzimuth and
    /// ...EnvSunElevation follow.
    bool applyEnvironment(const std::string& name);
    /// The sun moved to LuminousEnvSunAzimuth / ...Elevation: in the
    /// environment showing, or in the region's sky, frozen as Personal
    /// Lighting freezes it.
    void moveEnvironmentSun();
    /// While the region's own sky shows: the sun settings follow its sun.
    void followShownSun();
    /// The moon moved to LuminousEnvMoonAzimuth / ...Elevation in the sky
    /// showing, its sun left where it is; kept as the sun moves, until
    /// another sky (as a style's moon). The region's sky freezes as for the sun.
    void moveEnvironmentMoon();
    /// LuminousEnvMoonAzimuth / ...Elevation follow the moon showing: the
    /// sky's own, or where it was placed. Only when it has moved since the
    /// last time, unless `now` (a sky chosen, the moon button).
    void followShownMoon(bool now = false);
    /// As applyEnvironment, the sun where given instead, and the moon where
    /// given (kept as the sun moves, until another sky).
    bool applyEnvironmentWithSun(const std::string& name, const F32* sun_azimuth, const F32* sun_elevation,
                                 const F32* moon_azimuth = nullptr, const F32* moon_elevation = nullptr);
    /// Luminous's styles (app_settings/luminous_styles): looks of light,
    /// blur, volumetric light, colour, tone, sky, water and fog, each an
    /// environment, the sun placed round from behind the camera, a preset's
    /// settings (complete), and a framing of her.
    std::vector<std::string> styleNames();
    bool applyStyle(const std::string& name);
    /// The look before a style: saved at the first style since the last
    /// Portraits Reset, preset load or tab Reset of the look (the setting
    /// LuminousLookBeforeStyle, so it outlives a relog). Whether there is one, with
    /// that style's name and when it was saved ("28 Nov, 21:40").
    bool lookBeforeStyle(std::string& style, std::string& saved_at);
    /// The Portraits tab's Reset: the look before the first style (its
    /// settings, sky and view angle; Optimise's choices made since the last
    /// style stay), or, with none saved, the look as Luminous ships it with
    /// the region's own sky; then the tab itself: of me again, no print
    /// frame. Saved: the saved look came back; SavedRegionSky: it did, but
    /// its sky could not be shown, so the region's own shows.
    enum class PortraitsReset { Shipped, Saved, SavedRegionSky };
    PortraitsReset resetPortraits();
    /// The camera's view angle as Luminous ships it (View > Zoom Default),
    /// also the one a pause gives back when it ends.
    void resetViewAngle();

    /// The lens as a full-frame camera's: the picture's height is 24 mm, so a
    /// vertical view angle (radians) is a focal length of 12 / tan(view / 2)
    /// mm. Every picture shape is a centred crop of the camera's view, so a
    /// shape never changes the number; a 3:2 picture is exactly full frame.
    F32 lensMillimetres(F32 view);
    F32 lensViewAngle(F32 millimetres);
    /// The live camera's vertical view angle: the camera's own, or during a
    /// render or snapshot the one it had before the frame's margin and the
    /// picture's shape changed it (beginLensView). Depth of field takes its
    /// focal length from this.
    F32 lensView();
    /// Called at the start of a render or snapshot with the camera's view
    /// before it is changed, and endLensView when it is put back; nested
    /// calls keep the outermost view. True if this call set it (and so ends it).
    bool beginLensView(F32 view);
    void endLensView();
    /// The one way the Lens control, its notches, its text, its D button and
    /// LEAP change the lens. While the scene is paused the camera moves along
    /// its axis so the plane in focus keeps its size in the picture (the
    /// perspective changes); otherwise, or where that move would pass the
    /// camera's distance limits or the focus is far (a building), the camera
    /// stays and only the view angle changes, as View > Zoom does. Nothing in
    /// mouselook or under the joystick's flycam, which keep their own view.
    /// Play gives back the view angle from before the pause.
    void setLens(F32 view);
    /// The vertical view the Portraits tab's D button gives (about 21 mm).
    F32 defaultLensView();

    /// The f-number of a real full-frame lens for the stored CameraFNumber:
    /// Second Life's depth of field counts the view angle in CameraFieldOfView
    /// as a CameraFocalLength lens and takes 1.414 f / N as the aperture's
    /// radius, so its blur at an f-number is a real lens's at that f-number
    /// times 1 / apertureScale() (0.147 at the defaults). The setting keeps
    /// its meaning; the Aperture control shows and sets real stops through it.
    F32 apertureScale();
    F32 realFNumber();                ///< apertureScale() * CameraFNumber
    void setRealFNumber(F32 fnumber); ///< CameraFNumber = fnumber / apertureScale()
    /// CameraMaxCoF at or above this is no limit of the user's: Maximum blur Off.
    constexpr F32 MAX_BLUR_OFF = 1000.f;
    bool maxBlurOff();
    /// The safety cap on the blur that is always on, in window pixels
    /// (CameraMaxCoF's unit): 8 % of the picture's height or the lens's
    /// frame's, whichever is smaller. frame_view is the vertical view of the
    /// frame being drawn, the lens's own in the live view; a render's frame
    /// is larger or smaller by its margin and shape.
    F32 blurSafetyCap(F32 frame_view);
    /// The Aperture control's scale, in thirds of a stop from f/1 (6 log2 N):
    /// f/0.4 to f/32, and the f-number marked on a lens at each.
    constexpr S32 APERTURE_FASTEST_THIRD = -8;
    constexpr S32 APERTURE_SLOWEST_THIRD = 30;
    F32 apertureThirdStop(S32 third);
    std::string fNumberText(F32 fnumber); ///< "0.45", "2.8", "11"
    /// "85 mm f/2.8, focus 2.1 m, blur limit off", for a render's log.
    std::string lensSummary();
    /// The camera framed on the subject: [framing] face, half, low, tilted,
    /// behind or sidelow; [around] and [pitch] in degrees change it.
    /// view_direction, if given, gets where it looks. A person is framed
    /// from the skeleton; an animesh from a box round its mesh as posed:
    /// for a face its head where the mesh is rigged to the head, else and
    /// for the other framings all of it, fitted to the picture's height and
    /// width.
    bool frameAvatar(const LLSD& camera, LLVector3* view_direction);
    // While the camera is the one a framing set: the framed avatar's eyes
    // (an animesh's eyes or the near side of its head), in agent
    // coordinates, for depth of field to focus on.
    bool eyeFocus(LLVector3& focus_agent);
    /// Whom styles and framings are of (LuminousPortraitSubject: an avatar's
    /// UUID, an animesh's root object's UUID, "" for my own): that avatar
    /// while it is a person's, drawn, with a head and a pelvis, drawn within
    /// 64 m of mine, and RLV lets nearby people show; or that animesh (its
    /// control avatar) while it is drawn in full within 64 m, free-standing,
    /// worn by me, or worn by someone who could be chosen; otherwise my own,
    /// and the setting goes back to "" with a notice. nullptr only while my
    /// own avatar is not there either.
    LLVOAvatar* portraitSubject();
    /// What the Portraits tab offers besides mine: the avatars drawn within
    /// 30 m, nearest first, and the animesh drawn within 30 m (as
    /// portraitSubject takes them), the 8 nearest; the chosen one stays in
    /// either list while portraitSubject keeps it.
    void portraitSubjects(std::vector<LLVOAvatar*>& avatars, std::vector<LLVOAvatar*>& animesh);
    /// What LuminousPortraitSubject holds for a subject: an animesh's root
    /// object's UUID (which outlives its control avatar), else the avatar's.
    LLUUID subjectID(const LLVOAvatar* subject);
    /// The avatar wearing an animesh; nullptr for one that stands free.
    LLVOAvatar* animeshWearer(LLVOAvatar* animesh);
    /// An animesh's own name: the inventory item's for one I wear, else the
    /// object's name from the region, asked for once (as a hover tip asks).
    /// False while it is not known.
    bool animeshName(LLVOAvatar* animesh, std::string& name);
    /// True while only the sun of the sky showing is being moved: then
    /// LLEnvironment keeps the reflection probes, which catch up as they
    /// update, instead of emptying them all (emptied, they would turn the
    /// frame bright, then slowly darker as they fill again).
    bool keepingProbes();
    bool savePreset(const std::string& name);
    bool deletePreset(const std::string& name);

    /// An older Luminous's photo mode swapped in graphics settings of its
    /// own and kept the user's aside. Called from LLAppViewer::init before
    /// settings_to_globals: a session that ended with them aside gets them
    /// back, before anything reads them, and the swap's files go.
    void restoreGraphicsAfterRestart();
    /// Called from settings_setup_listeners: the window's commands (resets,
    /// presets, LUTs, shots).
    void initCommands();
    /// Called from settings_setup_listeners: connects LuminousAnimationSpeed,
    /// which sets every avatar's animation speed as Advanced > Animation
    /// Speed does, down to 0, which holds every pose still; and
    /// LuminousScenePaused.
    void initSceneTools();
    /// The scene paused (LuminousScenePaused, the pause button by Render
    /// image): Linden's FreezeTime -- objects no longer move on screen,
    /// whatever the server says, flexible prims, texture animations,
    /// spinning, trees and grass stand still -- and with it every
    /// animation, particles, water, clouds, stars and the day's course.
    /// The camera moves freely, and everything worked out from it (light,
    /// shadows, reflections) follows it.
    bool scenePaused();
    /// A paused scene let go on for a moment (go), then paused again: for a
    /// photo booth's strip, the pose changing a little between its four
    /// pictures. While let go it runs as unpaused -- FreezeTime off,
    /// animations at the playback speed, the day, water, clouds and
    /// particles -- but the pause's view angle stays, and so does the pause
    /// button; the pause chosen or lifted meanwhile takes over. Nothing when
    /// the scene is not paused.
    void letSceneGo(bool go);
    /// Seconds since start, standing still while the scene is paused: for
    /// water's waves and the stars, in place of the clock.
    F64 sceneSeconds();
}

#endif // LUMINOUS_PHOTO_MODE_H

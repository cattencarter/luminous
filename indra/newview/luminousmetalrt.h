/**
 * @file luminousmetalrt.h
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

#ifndef LUMINOUS_METAL_RT_H
#define LUMINOUS_METAL_RT_H

#include "stdtypes.h"

class LLGLSLShader;
class LLRenderTarget;

namespace LL::RHI
{
class Texture;
}

// Main thread only. With LuminousRTReflections off nothing here traces or allocates: the lighting gets the 1x1
// stand-in and luminous_rt.x = 0, which leaves its reflection as it is.
namespace LuminousRT
{
/// What the hit shading reads of the raster's lighting this frame, filled by the pipeline (whose classes own it).
struct ShadeInputs
{
    const void* probeData = nullptr;             // the reflection probes' uniform block, eye space of this frame
    U32 probeBytes = 0;
    LL::RHI::Texture* probes = nullptr;          // the probes' radiance cube array; null: probes off, nothing traced
    LL::RHI::Texture* irradiance = nullptr;      // the probes' irradiance cube array
    LL::RHI::Texture* brdf = nullptr;            // the split-sum BRDF table
    LL::RHI::Texture* lightFunc = nullptr;       // the legacy highlight's lookup
    F32 maxProbeLod = 0.f;
    S32 probeLevel = 0;                          // RenderReflectionProbeLevel as the shaders are built with it
    F32 envMat[9] = { 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f }; // row-major, as setEnvMat uploads it
    F32 shadowFar = 0.f;                         // the drawn sun shadows' distance, metres of eye depth
    F32 shadowSplit = 0.f;                       // the drawn sun shadows' last split, metres of eye depth
    F32 shadowSplits[2] = { 0.f, 0.f };          // the drawn sun shadows' first two splits, metres of eye depth
    F32 shadowMatrix[4][16] = {};                // the sun cascades' eye-to-shadow-map matrices, column-major
    F32 shadowBias = 0.f;                        // the drawn lookup's shadow_bias, cascade depth (negative: lit side)
    F32 shadowOffset = 0.f;                      // the drawn lookup's shadow_offset, metres
    bool sunShadows = false;                     // sun shadows are drawn
};

void pollKernels();                       // idle, after login, only while LuminousRTReflections is on: readSource of
                                          // "luminous/rt/programs.json" library "rt" -> Tracer::loadKernels (async)
bool kernelsReady();
void drawTracedReflections(const ShadeInputs& in); // pipeline hook 1: Life::frameNow(), then the frame's batches;
                                          // the roughness limit and fade from FrameState, the piece's origin into
                                          // the frame constants (pieceX, pieceY) so samples follow whole-frame pixels
void bindTracedReflection(LLGLSLShader& soften); // pipeline hook 2: texture or 1x1 stand-in, and luminous_rt
void bindTracedGlow(LLGLSLShader& extract);      // pipeline hook 4: the traced glow or the 1x1 stand-in, and luminous_rt
void bindTracedWater(LLGLSLShader& water);   // pipeline hook 5: the water's traced reflection or the 1x1 stand-in, and luminous_rt
void drawDebugView(LLRenderTarget* screen);      // pipeline hook 3: over the finished frame, after the post chain
U32  bytesPerPixel();                     // bytes a pixel of the traced frame (a piece's frame in pieces) the pass adds:
                                          // an explicit term of the snapshot's one-piece and pieces estimates
U64  fixedBytes();                        // the pass's buffers that do not grow with the render (one batch's rays)
void releaseTargets();                    // from LuminousMetal::releaseRenderSizedTargets, and from
                                          // Life::restartFromStart when a render is drawn again untraced
}

#endif // LUMINOUS_METAL_RT_H

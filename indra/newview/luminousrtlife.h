/**
 * @file luminousrtlife.h
 * @brief Traced reflections: a render's lifecycle around the tracer, from the wait before it to the release
 * after it, with every way it falls back to an untraced picture.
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

#ifndef LUMINOUS_RT_LIFE_H
#define LUMINOUS_RT_LIFE_H

#include "stdtypes.h"
#include "v3math.h"
#include "llrhiraytrace.h"

#include <functional>
#include <string>

class LLFace;

// Traced reflections in a Render image (LuminousRTReflections, Metal, ray tracing in the GPU's hardware). With the
// option off, or for a preview or a picture kept as an image, nothing here does anything: no wide cull, no texture
// boost, no pause, no capture. Main thread only.
namespace LuminousRT::Life
{
bool wanted();                       // option on, Metal, rayTracingHardware (or the debug allowance), not off for the
                                     // session, a Render image (not a preview, not takePicture's thumbnails)
std::string unavailableReason();     // one sentence, for the log
bool supported();                    // this Mac can trace, whatever the option holds: Metal, rayTracingHardware (or the
                                     // debug allowance); logs nothing
bool loopbackGrid();                 // every login address is this Mac's own (127.0.0.1, localhost, ::1) and the
                                     // grid is not Second Life: the only grid where the time cap is lifted, a real
                                     // time-out may be forced, or the own avatar's bakes may be made again
LL::RHI::RayTrace::Tracer* tracer(); // made once on demand; null when not supported
void beginWait();                    // whenSharp's start, and the end of each pause between a photo booth's pictures:
                                     // wide cull, texture boost, rear radius; nothing when !wanted();
                                     // a pair's untraced half has none of them (LuminousRTPairRasterWait 1: it has)
/// takeAndSave's second render of the same picture, after the first ended (its endRender ran), when the first was a
/// Render image that wanted traced reflections (wanted() before it): the second is drawn untraced, and prepare says
/// why (its line, the note over the render, "Render ended: untraced: why"). Nothing with the option off or in a pair.
void retryUntraced(const std::string& why);
void tickWait();                     // each idle iteration of the wait: the wide cull, the bakes read on the GPU and
                                     // a trial capture's counts, a few times a second
bool waitHolds();                    // once the snapshot's own wait is over: true while the traced scene still
                                     // settles (counts moving, bakes pending, kernels loading, textures within the
                                     // boost below the level their distance asks for), at most
                                     // LuminousRTSettleSeconds; the line that ends it says what still moved
bool boosted(const LLFace* face);    // llviewertexturelist.cpp: face within the boost's radius of the camera, waiting
                                     // or drawing: LuminousRTBoostFar (0 the reach), stepped back toward
                                     // LuminousRTBoost by the wait's tick while the textures it holds pass
                                     // LuminousRTBoostShare of the texture budget
F32 boostedImportance(const LLFace* face); // llviewertexturelist.cpp: for a face within the boost and out of the
                                     // camera's view, the importance a face straight ahead at its distance has
                                     // (LLFace::calcImportanceToCamera), so a mirrored face loads the detail the
                                     // raster gives one drawn at that distance; 0 for every other face
bool prepare(U32 render_w, U32 render_h, std::string& why); // start of takeAndSave, before its footprint:
                                     // capture, estimate, build (the scene paused only with LuminousRTPauseScene).
                                     // The scene's share (LuminousRTMemoryShare of renderMemoryLimit()) holds the
                                     // build's peak and the capture's CPU copies; the traced pass's bytes a pixel
                                     // are the snapshot's to count (one piece and pieces alike). false: untraced,
                                     // why logged and shown
struct Core { U32 x0, y0, w, h; };   // the pixels that send rays, in the frame's own pixels
enum class Mode : U8 { Off, Check, CheckAndReflect, Reflect, Debug };
/// A render in pieces: the piece about to be drawn. The snapshot sets it before the piece's first frame (its
/// warm-up included), and a Piece with count 0 after the last piece. Each piece starts its frames at index 0 and
/// runs its own depth check on its warm-up frame.
struct Piece
{
    U32 index = 0;      ///< 0-based, in the order drawn
    U32 count = 0;      ///< pieces in the render; 0: no piece is being drawn
    S32 originX = 0;    ///< this piece's frame origin in the whole frame, render pixels; negative where its overlap
    S32 originY = 0;    ///< lies outside the whole frame
    U32 wholeW = 0;     ///< the whole frame (picture and margin), render pixels
    U32 wholeH = 0;
    Core core{};        ///< the pixels of this piece's frame that send rays: the whole render's ray core (setFrame)
                        ///< cut to this piece's frame, its overlap included, in the piece's own pixels
};
struct FrameState { Mode mode; LL::RHI::RayTrace::Tracer* tracer; LL::RHI::RayTrace::Scene* scene;
                    LLVector3 origin_agent; Core core; U32 frameIndex; U32 frames;
                    U32 lightCount = 0;      // the scene's RTLight entries (Capture::lightCount)
                    U32 forwardLights = 0;   // of them the first ones flagged RT_LIGHT_FORWARD (Capture::forwardLights)
                    Piece piece{};           // the piece drawn (count 0 in one piece); core above is piece.core then
                    F32 roughLimit = 0.3f;   // the roughness limit in force: LuminousRTRoughLimit, or
                                             // LuminousRTNarrowRoughLimit once the time cap narrowed the render
                    F32 roughFade = 0.25f;   // the fade's start, narrowed in the same proportion
                    F32 reach = 128.f;       // the capture's reach in force (after any shrink), metres
                  };
FrameState frameNow();               // at the trace pass's hook: Capture::frameUpdate, then Scene::updateMeshes when
                                     // anything changed, Scene::setInstances and setTextures, one log line of what
                                     // changed; says what this frame does. Off whenever anything failed, while the
                                     // pieces' exposure is metered or the whole picture finished (pieces on, no
                                     // piece set), and on a teleport, quit or logout (taken as a stop)
LL::RHI::RayTrace::Poll betweenBatches(); // the batch loop: keepCircuits(false), pingMainloopTimeout, pollStop,
                                     // the time cap, a teleport, quit or logout (a stop); an exception inside ends
                                     // tracing (Stop + fail)
/// The check's counts; solid: a mismatch whose four edge neighbours are in the same share. The limits judge the
/// solid and the raw shares alike (LuminousRTCheckNearer, LuminousRTCheckNearerRaw, LuminousRTCheckFartherRaw,
/// LuminousRTCheckFarther). The culprits: the instance (descriptor index) holding most of the nearer pixels, and
/// the one holding most of the farther pixels' hits, with their pixel counts; NO_CULPRIT when none. nearerMost: the
/// instances holding most nearer pixels, most first, NO_CULPRIT past the last.
constexpr U32 NO_CULPRIT = 0xFFFFFFFFu;
constexpr U32 NEARER_MOST = 4;
struct CheckShares { U32 checked, agree, nearer, fartherOrMissed, excluded, solidNearer, solidFartherOrMissed;
                     U32 nearerCulprit = NO_CULPRIT, nearerCulpritPixels = 0;
                     U32 fartherCulprit = NO_CULPRIT, fartherCulpritPixels = 0;
                     U32 nearerMost[NEARER_MOST] = { NO_CULPRIT, NO_CULPRIT, NO_CULPRIT, NO_CULPRIT };
                     U32 nearerMostPixels[NEARER_MOST] = {}; };
/// false: this frame draws no traced reflections. A nearer share over its limit first leaves the instances holding
/// most of the nearer pixels out of the rays' scene (Capture::leaveOutObject) and checks again on the next frame, the
/// render drawn again from its first frame when this frame counted; after LEAVE_OUT_ROUNDS such rounds, or for any
/// other share, the render is redone untraced. Both are said on screen in plain words and in the log with the shares.
bool noteCheck(const CheckShares& shares);
struct FrameReport { bool traced; U32 rays, batches; F64 gpuMs, maxBatchMs, wallMs; };
void frameDone(const FrameReport& report);
enum class Failure : U8 { Build, Memory, Kernels, Overran, TimedOut, Check, TimeCap, Exception, Test };
void fail(Failure failure, const std::string& why); // TimedOut: off for the session; others: this render
/// The frame loops ask after each frame (in pieces too): true once when the whole render must be drawn again from
/// its first frame (in pieces, from the first piece's first frame): untraced after a failure in any frame or piece,
/// or still traced after the time cap's projection narrowed the roughness limit. The log says which.
bool restartFromStart();
bool stopAsked();                    // a Stop taken between batches, or a teleport, quit or logout: the frame loops
                                     // end the render as stopped
/// Test switches: true when LuminousRTTestFail is `which` and this is where it is forced: in a render in pieces only
/// in the piece LuminousRTTestFailPiece names (1-based; 0 the first piece the failure can reach).
bool testFailHere(U32 which);
/// LuminousRTTestFail 7: true once, at the traced frame LuminousRTTestFailAt (counted over the whole render, pieces
/// included): the frame loop takes it as the viewer's memory limit reached before that frame.
bool testFootprintReached();
void endRender();                    // release the scene; the pause, the sleep guard and the rear radius put back
                                     // (each one DEBUG line); the wide cull's results cleared, boosts off; a render
                                     // that reached prepare ends with one line: outcome (narrowed said), check shares
                                     // (the worst piece's), avatars; the note on screen names each avatar left out
                                     // and why (Capture::leftOutAvatars)

/// The render's final frame, once takeAndSave has chosen its size and pieces: the ray core (the picture inside the
/// margin grown by the blur band, the largest blur radius depth of field and glow use, within the frame), the frame
/// count of one piece, and the pieces (tiles x tiles; 0 in one piece). With pieces, frameNow() traces only while a
/// piece is set (setPiece).
void setFrame(const Core& core, U32 frames, U32 pieces = 0);
void setPiece(const Piece& piece);
/// True from a prepare() that built a scene until the render goes untraced or ends.
bool tracing();
/// LuminousRTBoardPair: one press renders the same held moment twice, untraced then traced. True when the pair
/// is wanted; begin() then holds the scene still, and second runs from the main loop once the first is saved.
bool pairWanted();
void beginPair(std::function<void()> second);
/// Stopped while it waited, before anything was rendered: the pair ends with it.
void cancelPair();
}

#endif // LUMINOUS_RT_LIFE_H

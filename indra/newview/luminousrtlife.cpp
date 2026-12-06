/**
 * @file luminousrtlife.cpp
 * @brief Traced reflections: a render's lifecycle around the tracer.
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

#include "luminousrtlife.h"
#include "llvocache.h"

#include "llagent.h"
#include "llagentcamera.h"
#include "llappviewer.h"
#include "llcallbacklist.h"
#include "llface.h"
#include "llgl.h"
#include "llimagegl.h"
#include "lluri.h"
#include "llviewercamera.h"
#include "llviewercontrol.h"
#include "llviewernetwork.h"
#include "llviewerobjectlist.h"
#include "llviewerregion.h"
#include "llviewertexture.h"
#include "llviewertexturelist.h"
#include "llworld.h"
#include "luminousfloater.h"
#include "luminoushdrsnapshot.h"
#include "luminousmetal.h"
#include "luminousmetalrt.h"
#include "luminousphotomode.h"
#include "luminousrtscene.h"
#include "pipeline.h"
#if LL_DARWIN
#include "llappviewermacosx-objc.h"
#endif

#include <cxxabi.h>
#include <memory>
#include <stdexcept>
#include <typeinfo>
#include <unordered_set>
#include <vector>

extern bool gCubeSnapshot;

namespace LuminousRT::Life
{
namespace
{
    using LL::RHI::Ref;
    using LL::RHI::RayTrace::Poll;
    using LL::RHI::RayTrace::Scene;
    using LL::RHI::RayTrace::Tracer;

    // The session
    Ref<Tracer> sTracer;
    bool sReleaseHooked = false;
    bool sLost = false;           // a trace stopped responding: off until the viewer starts again

    // The wait before a render
    bool sRenderImage = false;    // beginWait found the option on for this Render image
    bool sWaiting = false;
    bool sBoost = false;
    F32 sBoostRadius = 20.f;      // faces within it of sEye count as in view while boosted
    F64 sBoostBaseBytes = 0.0;    // the textures' bytes when the wait began: what the boost holds is counted from it
    // The textures of faces within the boost, weighed again when the boost reached them: the wait holds until each
    // has the level its distance asks for. A new radius starts the list again.
    std::vector<LLPointer<LLViewerFetchedTexture>> sBoostTextures;
    std::unordered_set<const LLViewerFetchedTexture*> sBoostKnown;
    F32 sBoostListRadius = -1.f;  // the radius the list was made for
    LLVector3 sEye;
    LLTimer sCullClock;
    F32 sRearSaved = -1.f;        // SceneLoadRearMaxRadiusFraction before the wait raised it
    bool sWideUsed = false;       // the wide cull's six results hold this wait's groups until the render ends
    U32 sCacheCamera = 0;         // the wide cull's camera whose object-cache cull runs next
    bool sKeepAll = false;        // the object cache keeps and makes everything within the reach (LLVOCacheEntry)
    S32 sObjectsBefore = 0;       // the viewer's object count when the wait began
    U64 sFootprintBefore = 0;     // the viewer's memory footprint when the wait began

    // The wait's trial captures: the counts a capture would have now, compared a few times a second
    struct TrialCounts
    {
        U32 facesDrawn = 0, facesTraced = 0, avatarsWhole = 0, avatarsLeftOut = 0;
        U64 uniqueTriangles = 0, placedTriangles = 0;
        U32 objectsInReach = 0, objectsWaiting = 0;
        bool operator==(const TrialCounts&) const = default;
        /// The same scene within a flicker: avatars equal, faces and objects within a few, triangles within a
        /// thousandth
        bool near(const TrialCounts& o) const
        {
            constexpr U32 FACES = 4;
            const auto faces_near = [](U32 a, U32 b) { return (a > b ? a - b : b - a) <= FACES; };
            const auto triangles_near = [](U64 a, U64 b)
            { return (a > b ? a - b : b - a) <= std::max<U64>(64, std::max(a, b) / 1000); };
            return avatarsWhole == o.avatarsWhole && avatarsLeftOut == o.avatarsLeftOut &&
                   faces_near(facesDrawn, o.facesDrawn) && faces_near(facesTraced, o.facesTraced) &&
                   triangles_near(uniqueTriangles, o.uniqueTriangles) && triangles_near(placedTriangles, o.placedTriangles) &&
                   faces_near(objectsInReach, o.objectsInReach) && faces_near(objectsWaiting, o.objectsWaiting);
        }
    };
    LLTimer sTrialClock;
    U32 sTrials = 0;              // trial captures since the wait began
    TrialCounts sTrialLast;
    TrialCounts sTrialStill;      // the counts when the still time began; later trials near them count as still
    LLTimer sStillClock;          // since the trial counts last left sTrialStill's neighbourhood
    std::string sMoved;           // what the last change was, for the line that ends a capped wait
    std::string sWaitFault;       // an error the wait met: the render is drawn untraced, with this as its reason
    std::string sBuildStop;       // why the scene's build was stopped between its batches (the cap, an error)
    bool sHolding = false;        // waitHolds is holding the render
    bool sHoldOver = false;       // the hold ended for this wait
    LLTimer sHoldClock;

    // The render
    bool sBegun = false;          // prepare ran for this render
    bool sTracing = false;
    bool sFailed = false;
    bool sRedo = false;
    bool sStop = false;
    bool sInFrames = false;
    bool sChecked = false;
    bool sProjected = false;
    bool sCapLifted = false;
    bool sPaused = false;         // the render paused the scene and lets it go at its end
    bool sLongWork = false;
    Mode sMode = Mode::Off;
    U32 sPolls = 0;
    std::unique_ptr<Capture> sCapture;
    Ref<Scene> sScene;
    LLVector3 sOrigin;
    Core sCore{ 0, 0, 0, 0 };
    U32 sFrames = 0;
    U32 sFrameIndex = 0;
    LLTimer sClock;               // from the start of takeAndSave: the blocked time the cap counts
    F64 sLastFrameAt = -1.0;      // sClock's time at the end of the frame before, -1 before the first
    std::vector<LL::RHI::RayTrace::Instance> sInstances;
    std::vector<std::byte> sRecords;
    std::vector<LL::RHI::RayTrace::TextureRef> sRefs;
    U32 sPieces = 0;              // the render's pieces (setFrame); 0 in one piece
    Piece sPiece{};               // the piece drawn now; count 0: none
    U32 sTracedFrames = 0;        // frames handed out to the tracer over the whole render, pieces included
    bool sFootprintTested = false; // LuminousRTTestFail 7 taken in this render
    F32 sRoughLimit = 0.3f;       // the roughness limit in force (FrameState::roughLimit)
    F32 sRoughFade = 0.25f;       // the fade's start in force
    bool sNarrowed = false;       // the time cap's projection narrowed the roughness limit
    bool sRestartTraced = false;  // restartFromStart: once, still traced, after the narrowing
    bool sAvatarsLimited = false; // the memory share limited the whole avatars to the nearest
    U32 sAvatarsKept = 0;         // then: how many of how many
    U32 sAvatarsAll = 0;
    F32 sReachShrunk = 0.f;       // the reach the memory share shrank the scene to; 0: not shrunk
    F32 sReach = 128.f;           // the reach the scene was captured with (FrameState::reach)

    // The render's line at its end
    std::string sOutcome;         // traced, given up and why, or untraced and why
    CaptureCounts sCounts;        // the render's capture, kept after the scene is released
    bool sHaveCounts = false;
    CheckShares sShares{};        // the render's worst depth check as judged (in pieces: the pieces' sums)
    bool sHaveShares = false;
    std::vector<CheckShares> sPieceChecks; // in pieces: each piece's latest depth check, by the piece's index
    std::vector<LeftOutAvatar> sLeftOut; // the avatars left out of the traced scene, nearest first
    std::string sNote;            // what the traced render's note says, in order
    std::string sAvatarNote;      // its sentences on the avatars left out
    std::string sObjectNote;      // its sentence on the objects the depth check left out
    U32 sLeaveOutRounds = 0;      // the depth check's rounds of leaving objects out in this render
    U32 sObjectsLeftOut = 0;      // the objects and avatars they left out
    std::string sWaitPlain;       // sWaitFault in a user's words, for the note

    // The untraced and traced pair (LuminousRTBoardPair)
    U32 sPairStage = 0;           // 0 none, 1 the untraced render, 2 the traced one
    U32 sPairWaits = 0;
    bool sPairPaused = false;
    std::function<void()> sPairSecond;

    U32 testFail()
    {
        static LLCachedControl<U32> mode(gSavedSettings, "LuminousRTTestFail", 0);
        return mode;
    }

    U32 testFailAt()
    {
        static LLCachedControl<U32> at(gSavedSettings, "LuminousRTTestFailAt", 1);
        return llmax((U32)at, 1U);
    }

    /// Why the render must end now: a teleport, the viewer quitting or logging out, the region gone; empty if none.
    std::string leaving()
    {
        if (LLApp::isExiting())
        {
            return "the viewer quits";
        }
        if (LLAppViewer::instance() && LLAppViewer::instance()->logoutRequestSent())
        {
            return "the viewer logs out";
        }
        if (gAgent.getTeleportState() != LLAgent::TELEPORT_NONE)
        {
            return "a teleport began";
        }
        if (!gAgent.getRegion())
        {
            return "the viewer left the region";
        }
        return std::string();
    }

    /// The render ends as stopped: the frame loops end it, nothing more is traced.
    void stopFor(const std::string& reason)
    {
        if (sStop)
        {
            return;
        }
        sStop = true;
        sOutcome = "stopped: " + reason;
        LL_INFOS("LuminousRT") << "Traced render stopped: " << reason << LL_ENDL;
    }

    const char* failureName(Failure failure)
    {
        switch (failure)
        {
        case Failure::Build: return "the scene was not built";
        case Failure::Memory: return "not enough memory";
        case Failure::Kernels: return "the kernels were not ready";
        case Failure::Overran: return "a batch ran too long";
        case Failure::TimedOut: return "the graphics processor stopped responding";
        case Failure::Check: return "the rays did not see the drawn scene";
        case Failure::TimeCap: return "the time allowed ran out";
        case Failure::Exception: return "an error";
        case Failure::Test: return "a test";
        }
        return "a failure";
    }

    /// The exception being handled, read inside any catch by its type's name (LL::RHI::RayTrace::currentError), as a
    /// render's reason: "not enough memory <during> (its type)" for a std::bad_alloc or std::length_error, else
    /// "an error <during>: its type and message". memory: which of the two.
    std::string currentErrorReason(const std::string& during, bool& memory)
    {
        const LL::RHI::RayTrace::CurrentError error = LL::RHI::RayTrace::currentError();
        memory = error.memory;
        return memory ? "not enough memory " + during + " (" + error.text() + ")" : "an error " + during + ": " + error.text();
    }

    /// Seconds in the time cap's lines: whole from 10 up, else to two decimals (a test's cap of 0.01 s)
    std::string seconds(F64 value)
    {
        return value >= 10.0 ? llformat("%.0f", value) : llformat("%.2f", value);
    }

    /// As currentErrorReason, for a failure of this render: Failure::Memory or Failure::Exception with the reason.
    void failWithCurrentError(const std::string& during)
    {
        bool memory = false;
        const std::string reason = currentErrorReason(during, memory);
        fail(memory ? Failure::Memory : Failure::Exception, reason);
    }

    bool available(std::string* why)
    {
        static LLCachedControl<bool> option(gSavedSettings, "LuminousRTReflections", false);
        static LLCachedControl<bool> before_apple9(gSavedSettings, "LuminousRTAllowBeforeApple9", false);
        auto no = [why](const char* text)
        {
            if (why)
            {
                *why = text;
            }
            return false;
        };
        if (!option)
        {
            return no("ray-traced reflections are switched off");
        }
        if (!LuminousMetal::metal())
        {
            return no("traced reflections need the Metal renderer, and Luminous draws with OpenGL here");
        }
        LL::RHI::Device* device = LL::RHI::viewerDevice();
        if (!device)
        {
            return no("traced reflections need the Metal renderer's device, which is not ready yet");
        }
        const LL::RHI::Capabilities& caps = device->capabilities();
        // Once a session, with the option on: what the device can trace
        static bool caps_logged = false;
        if (!caps_logged)
        {
            caps_logged = true;
            LL_INFOS("LuminousRT") << "Metal ray tracing: " << (caps.rayTracing ? "yes" : "no")
                                   << ", Apple9 family (hardware ray tracing): " << (caps.rayTracingHardware ? "yes" : "no")
                                   << LL_ENDL;
        }
        if (!caps.rayTracing)
        {
            return no("this Mac's graphics processor cannot trace rays");
        }
        if (!caps.rayTracingHardware && !before_apple9)
        {
            return no("traced reflections need ray tracing in the graphics processor's hardware, which Macs with M3 and later have");
        }
        if (sLost)
        {
            return no("an earlier trace stopped responding on the graphics processor, so traced reflections are off until Luminous starts again");
        }
        return true;
    }

    F32 reachSetting()
    {
        static LLCachedControl<F32> reach(gSavedSettings, "LuminousRTReach", 128.f);
        return llclamp((F32)reach, 1.f, llmax(gAgentCamera.mDrawDistance, 1.f));
    }

    // ---- the texture boost ------------------------------------------------------------------------------------

    F32 boostNear()
    {
        static LLCachedControl<F32> boost(gSavedSettings, "LuminousRTBoost", 20.f);
        return llmax((F32)boost, 0.f);
    }

    /// The far boost's radius: LuminousRTBoostFar, 0 the reach; never under the near boost
    F32 boostFar()
    {
        static LLCachedControl<F32> boost_far(gSavedSettings, "LuminousRTBoostFar", 0.f);
        return llmax((F32)boost_far > 0.f ? (F32)boost_far : reachSetting(), boostNear());
    }

    F32 boostShare()
    {
        static LLCachedControl<F32> share(gSavedSettings, "LuminousRTBoostShare", 0.5f);
        return llclamp((F32)share, 0.f, 1.f);
    }

    /// The texture memory budget in MB as LLViewerTexture::updateClass reckons it
    F32 textureBudgetMB()
    {
        static LLCachedControl<U32> divisor(gSavedSettings, "RenderTextureVRAMDivisor", 2);
        static LLCachedControl<U32> max_budget(gSavedSettings, "RenderMaxVRAMBudget", 0);
        static LLCachedControl<bool> max_budget_enabled(gSavedSettings, "FSLimitTextureVRAMUsage", false);
        return !max_budget_enabled ? llmax(1024.f, (F32)gGLManager.mVRAM / ((U32)divisor > 0 ? (F32)(U32)divisor : 1.f))
                                   : (F32)(U32)max_budget;
    }

    /// What the textures hold beyond their bytes when the wait began, MB
    F32 boostHeldMB()
    {
        return (F32)(llmax((F64)LLImageGL::getTextureBytesAllocated() - sBoostBaseBytes, 0.0) / (1024.0 * 1024.0));
    }

    /// The wait's start: the boost reaches out to the far radius
    void startBoost()
    {
        sBoostBaseBytes = (F64)LLImageGL::getTextureBytesAllocated();
        sBoostRadius = boostFar();
        sBoostTextures.clear();
        sBoostKnown.clear();
        sBoostListRadius = -1.f;
    }

    /// The wait's tick: past the share of the texture budget, or with the viewer's textures over its own target, the
    /// far boost steps back toward LuminousRTBoost
    void tickBoost()
    {
        const F32 near_radius = boostNear();
        if (sBoostRadius <= near_radius)
        {
            return;
        }
        if (boostHeldMB() > boostShare() * textureBudgetMB() || LLViewerTexture::sFreeVRAMMegabytes <= 0.f)
        {
            sBoostRadius = llmax(near_radius, sBoostRadius * 0.75f);
        }
    }

    /// Calls fn for each face of the texture, in every channel
    template <typename Fn> void forEachFace(LLViewerFetchedTexture* image, Fn fn)
    {
        for (U32 ch = 0; ch < LLRender::NUM_TEXTURE_CHANNELS; ++ch)
        {
            const S32 count = image->getNumFaces(ch);
            const LLViewerTexture::ll_face_list_t* faces = image->getFaceList(ch);
            for (S32 i = 0; i < count && i < (S32)faces->size(); ++i)
            {
                LLFace* face = (*faces)[i];
                if (face && face->getViewerObject())
                {
                    fn(face);
                }
            }
        }
    }

    /// Each texture with a face within the boost that the boost has not reached yet: those faces are weighed again
    /// at once (the texture list comes to a texture only every few dozen frames, and weighs a face at most every
    /// ten), the texture's wanted level is worked out from them and its fetch updated, and the wait holds for it.
    /// Textures the texture list does not weigh by their faces (boost level high and up) are left to their boost.
    /// The wait's start and each of its ticks, between frames.
    void boostTextures()
    {
        if (!sBoost || gCubeSnapshot)
        {
            return;
        }
        if (sBoostListRadius != sBoostRadius)
        {
            sBoostListRadius = sBoostRadius;
            sBoostTextures.clear();
            sBoostKnown.clear();
        }
        std::vector<LLPointer<LLViewerFetchedTexture>> reached;
        for (const LLPointer<LLViewerFetchedTexture>& entry : gTextureList)
        {
            LLViewerFetchedTexture* image = entry; // the list's own conversion, as its updates take it
            if (!image || image->getBoostLevel() >= LLGLTexture::BOOST_HIGH || !image->getGLTexture()
                || sBoostKnown.count(image))
            {
                continue;
            }
            bool within = false;
            forEachFace(image, [&within](LLFace* face) { within = within || boosted(face); });
            if (within)
            {
                reached.push_back(image);
            }
        }
        for (LLPointer<LLViewerFetchedTexture>& image : reached)
        {
            forEachFace(image.get(), [](LLFace* face)
            {
                if (boosted(face))
                {
                    face->mLastTextureUpdate = 0; // weighed again by the update below
                }
            });
            gTextureList.updateImageDecodePriority(image.get(), false); // false: the list is not changed under the walk
            if (!image->isDeleted())
            {
                image->updateFetch();
            }
            sBoostKnown.insert(image.get());
            sBoostTextures.push_back(image);
        }
    }

    /// The textures within the boost below the level their distance asks for (a texture not wanted at all, or
    /// missing, counts as there); the first of them for the log
    U32 boostTexturesShort(std::string& first)
    {
        U32 count = 0;
        for (LLPointer<LLViewerFetchedTexture>& image : sBoostTextures)
        {
            if (image->isDeleted() || image->isMissingAsset())
            {
                continue;
            }
            const S32 have = image->getDiscardLevel();
            const S32 want = image->getDesiredDiscardLevel();
            if (want <= MAX_DISCARD_LEVEL && (have < 0 || have > want))
            {
                if (count == 0)
                {
                    first = image->getID().asString() + llformat(" at level %d, wanting %d", have, want);
                }
                ++count;
            }
        }
        return count;
    }

    /// The wait is over: the textures are let go
    void dropBoostTextures()
    {
        sBoostTextures.clear();
        sBoostKnown.clear();
        sBoostListRadius = -1.f;
    }

    /// Six cube faces at the eye out to the reach, culled and sorted as the world camera is, so the viewer makes
    /// the objects and builds the geometry behind and beside the camera too.
    /// The culls leave the main camera's occlusion state alone: they neither read nor write it, as the probe faces
    /// do. With occlusion on, a group these cameras queue for a query gets no query, since only the main camera's
    /// list is queried, and it stays hidden from the main camera after that.
    LLCullResult* wideResults()
    {
        static LLCullResult results[6];
        return results;
    }

    /// Cube face i of six at the eye out to the reach
    void wideCamera(int i, const LLVector3& eye, F32 reach, LLCamera& camera)
    {
        const LLVector3 ahead[6] = { LLVector3::x_axis, LLVector3::x_axis_neg, LLVector3::y_axis,
                                     LLVector3::y_axis_neg, LLVector3::z_axis, LLVector3::z_axis_neg };
        const LLVector3 up[6] = { LLVector3::z_axis, LLVector3::z_axis, LLVector3::z_axis,
                                  LLVector3::z_axis, LLVector3::y_axis, LLVector3::y_axis };
        camera.setView(F_PI_BY_TWO);
        camera.setAspect(1.f);
        camera.setNear(0.1f);
        camera.setFar(reach);
        camera.lookAt(eye, eye + ahead[i], up[i]);
        // The planes culling reads, from the frustum's corners in the order LLViewerCamera gives them:
        // the near plane's bottom left, bottom right, top right, top left, then the far plane's
        const LLVector3 left = up[i] % ahead[i];
        LLVector3 corners[8];
        const F32 depths[2] = { 0.1f, reach };
        for (int d = 0; d < 2; ++d)
        {
            const F32 t = depths[d]; // tan(45 degrees) = 1: the half width equals the depth
            corners[d * 4 + 0] = eye + (ahead[i] + left - up[i]) * t;
            corners[d * 4 + 1] = eye + (ahead[i] - left - up[i]) * t;
            corners[d * 4 + 2] = eye + (ahead[i] - left + up[i]) * t;
            corners[d * 4 + 3] = eye + (ahead[i] + left + up[i]) * t;
        }
        camera.calcAgentFrustumPlanes(corners);
    }

    void wideCull()
    {
        LLCullResult* results = wideResults();
        static LLCachedControl<U32> test_mode(gSavedSettings, "LuminousRTTestWideCull", 0);
        if (test_mode == 2)
        {
            return; // test: no wide cull
        }
        sWideUsed = true;
        const S32 occlusion = LLPipeline::sUseOcclusion;
        if (test_mode != 1) // 1, a test: the culls with the occlusion state as the main camera has it
        {
            LLPipeline::sUseOcclusion = 0;
        }
        const LLViewerCamera::eCameraID camera_id = LLViewerCamera::sCurCameraID;
        LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
        sEye = LLViewerCamera::getInstance()->getOrigin();
        const F32 reach = reachSetting();
        // The object cache is culled by cacheCull, one of these cameras a frame; here it is left alone, so these
        // culls do not take the frame's own world-camera cull of the cache
        LLVOCachePartition::sExtraCull = -1;
        for (int i = 0; i < 6; ++i)
        {
            LLCamera camera;
            wideCamera(i, sEye, reach, camera);
            gPipeline.updateCull(camera, results[i]);
            gPipeline.stateSort(camera, results[i]);
        }
        LLVOCachePartition::sExtraCull = 0;
        LLViewerCamera::sCurCameraID = camera_id;
        LLPipeline::sUseOcclusion = occlusion;
    }

    /// One of the wide cull's six cameras culls the object cache of every region, as an extra cull of this frame,
    /// so that over six frames objects all round the camera are made from the cache.
    void cacheCull()
    {
        LLCamera camera;
        wideCamera(int(sCacheCamera), LLViewerCamera::getInstance()->getOrigin(), reachSetting(), camera);
        sCacheCamera = (sCacheCamera + 1) % 6;
        const LLViewerCamera::eCameraID camera_id = LLViewerCamera::sCurCameraID;
        LLViewerCamera::sCurCameraID = LLViewerCamera::CAMERA_WORLD;
        LLVOCachePartition::sExtraCull = 1;
        for (LLViewerRegion* region : LLWorld::getInstance()->getRegionList())
        {
            if (LLVOCachePartition* part = region ? region->getVOCachePartition() : nullptr)
            {
                const U32 groups_before = region->getNumOfVisibleGroups();
                const S32 culled = part->cull(camera, false);
                static U32 sLogged = 0;
                if (sLogged < 24)
                {
                    ++sLogged;
                    LL_DEBUGS("LuminousRT") << "Cache cull face " << ((sCacheCamera + 5) % 6) << ": culled " << culled
                                           << ", region paused " << region->isPaused() << ", cache culling "
                                           << LLViewerRegion::sVOCacheCullingEnabled << ", visible groups " << groups_before << " -> "
                                           << region->getNumOfVisibleGroups() << ", camera at "
                                           << camera.getOrigin() << " looking " << camera.getAtAxis() << LL_ENDL;
                }
            }
        }
        LLVOCachePartition::sExtraCull = 0;
        LLViewerCamera::sCurCameraID = camera_id;
    }

    /// The object cache's entries near the camera in the log (diagnostic)
    void listCacheNear(const char* what)
    {
        static LLCachedControl<F32> radius(gSavedSettings, "LuminousRTCacheListRadius", 0.f);
        if (radius <= 0.f)
        {
            return;
        }
        for (LLViewerRegion* region : LLWorld::getInstance()->getRegionList())
        {
            if (region)
            {
                region->logCacheEntriesNear(LLViewerCamera::getInstance()->getOrigin(), radius, what);
            }
        }
    }

    /// The object cache's keep-all radius, set only for a traced render's wait (never saved), at most
    /// LuminousRTKeepAllCap objects made; LuminousRTKeepAll off leaves the cache to its own rules
    void keepAllOn()
    {
        static LLCachedControl<bool> keep_all(gSavedSettings, "LuminousRTKeepAll", true);
        static LLCachedControl<U32> keep_all_cap(gSavedSettings, "LuminousRTKeepAllCap", 3000);
        sCacheCamera = 0;
        if (!keep_all)
        {
            LL_INFOS("LuminousRT") << "The object cache keeps objects by its own rules in this wait (LuminousRTKeepAll off)"
                                   << LL_ENDL;
            return;
        }
        sKeepAll = true;
        LLVOCacheEntry::sKeepAllRadius = reachSetting();
        LLVOCacheEntry::sKeepAllMade = 0;
        LLVOCacheEntry::sKeepAllCap = keep_all_cap;
        sObjectsBefore = gObjectList.getNumObjects();
        sFootprintBefore = LuminousHDRSnapshot::renderFootprint();
    }

    /// The objects the keep-all radius made, its radius and its cap
    std::string keepAllCount()
    {
        const U32 made = LLVOCacheEntry::sKeepAllMade;
        const U32 cap = LLVOCacheEntry::sKeepAllCap;
        return llformat("made %u objects within %.0f m (cap %u%s)", made, LLVOCacheEntry::sKeepAllRadius, cap,
                        made >= cap ? ", reached" : "");
    }

    void putKeepAllBack()
    {
        if (sKeepAll)
        {
            sKeepAll = false;
            const std::string count = keepAllCount();
            LLVOCacheEntry::sKeepAllRadius = 0.f;
            LLVOCacheEntry::sKeepAllCap = 0;
            LL_INFOS("LuminousRT") << "Put back: the object cache keeps objects by its own rules again; while it kept "
                                   << "everything within the reach it " << count << LL_ENDL;
        }
    }

    /// What the wait's keep-all radius added, for the wait's closing line
    std::string keepAllLine()
    {
        if (!sKeepAll)
        {
            return std::string();
        }
        return llformat("; the object cache %s; objects %d -> %d; footprint %.0f -> %.0f MB", keepAllCount().c_str(),
                        sObjectsBefore, gObjectList.getNumObjects(), (F64)sFootprintBefore / 1048576.0,
                        (F64)LuminousHDRSnapshot::renderFootprint() / 1048576.0);
    }

    /// The six results let go of the groups they list, so nothing of one render's wait is held into the next.
    void clearWideCull()
    {
        if (sWideUsed)
        {
            sWideUsed = false;
            LLCullResult* results = wideResults();
            for (int i = 0; i < 6; ++i)
            {
                results[i].clear();
            }
            LL_DEBUGS("LuminousRT") << "Put back: the wide cull's six results cleared" << LL_ENDL;
        }
    }

    /// The wait raises the rear radius as an unsaved value (LLControlVariable::setValue(value, false)): the
    /// settings file keeps the user's own value through a quit or a crash during the render, so the next session
    /// starts with it. Putting it back sets the saved value again, which drops the unsaved one.
    void putRearBack()
    {
        if (sRearSaved >= 0.f)
        {
            gSavedSettings.setF32("SceneLoadRearMaxRadiusFraction", sRearSaved);
            LL_DEBUGS("LuminousRT") << "Put back: SceneLoadRearMaxRadiusFraction " << sRearSaved << LL_ENDL;
            sRearSaved = -1.f;
        }
    }

    /// LuminousScenePaused is not persisted (Persist 0), so a quit or a crash in a render cannot leave it set.
    void unpause(const char* whose)
    {
        gSavedSettings.setBOOL("LuminousScenePaused", false);
        LL_DEBUGS("LuminousRT") << "Put back: the scene let go after " << whose << LL_ENDL;
    }

    /// The render's note gains a paragraph after what it shows (the snapshot's own paragraphs among them), unless it
    /// shows that paragraph already; the log has the paragraph alone, every time.
    void say(const std::string& text)
    {
        const std::string shown = LuminousPictureView::note();
        const bool held = !shown.empty() && shown.find(text) != std::string::npos;
        sNote = shown.empty() ? text : (held ? shown : shown + "\n" + text);
        LuminousPictureView::setNote(sNote);
        LL_INFOS("LuminousRT") << "Note " << (LuminousPictureView::rendering() ? "over the render" : "with no render shown")
                               << ": " << text << LL_ENDL;
    }

    /// One avatar left out, in a user's words: who, and why it is not in mirrors.
    std::string leftOutWhy(const LeftOutAvatar& a)
    {
        switch (a.reason)
        {
        case NOT_TRACED_SYSTEM_BODY: return a.parts.empty() ? std::string("classic body parts") : a.parts;
        case NOT_TRACED_IMPOSTOR: return "drawn as an impostor";
        case NOT_TRACED_LOADING: return a.parts.empty() ? std::string("still loading") : "classic parts still loading: " + a.parts;
        case NOT_TRACED_AVATAR_LIMIT:
            if (a.arrived)
            {
                return "arrived or finished loading after the render began";
            }
            return sAvatarsLimited ? "too many avatars for this render's memory" : "past the avatar limit (LuminousRTAvatarsMax)";
        }
        return "left out";
    }

    std::string leftOutName(const LeftOutAvatar& a)
    {
        if (!a.name.empty())
        {
            return a.name;
        }
        return a.self ? "Your avatar" : a.animated ? "An animated object" : "An avatar";
    }

    /// The note's sentences on the avatars left out: your own avatar by name, the others counted, one sentence for
    /// each reason (the log names them all)
    std::string avatarNote()
    {
        std::string text;
        const auto add = [&text](const std::string& sentence) { text += (text.empty() ? "" : " ") + sentence; };
        for (const LeftOutAvatar& a : sLeftOut)
        {
            if (!a.self)
            {
                continue;
            }
            switch (a.reason)
            {
            case NOT_TRACED_IMPOSTOR: add("Your avatar is not in mirrors: it is drawn as an impostor."); break;
            case NOT_TRACED_SYSTEM_BODY: add("Your avatar is not in mirrors: it shows classic body parts."); break;
            case NOT_TRACED_LOADING: add("Your avatar is not in mirrors: it was still loading."); break;
            default: add("Your avatar is not in mirrors."); break;
            }
        }
        struct Group { U32 reason; bool arrived; const char* why; };
        const Group groups[] = {
            { NOT_TRACED_IMPOSTOR, false, "drawn far away as impostors" },
            { NOT_TRACED_SYSTEM_BODY, false, "showing classic body parts" },
            { NOT_TRACED_LOADING, false, "still loading" },
            { NOT_TRACED_AVATAR_LIMIT, true, "that arrived or finished loading during the render" },
            { NOT_TRACED_AVATAR_LIMIT, false, sAvatarsLimited ? "beyond what this render's memory holds"
                                                              : "past the avatar limit for mirrors" } };
        for (const Group& g : groups)
        {
            U32 avatars = 0, animated = 0;
            for (const LeftOutAvatar& a : sLeftOut)
            {
                if (!a.self && a.reason == g.reason && (g.reason != NOT_TRACED_AVATAR_LIMIT || a.arrived == g.arrived))
                {
                    ++(a.animated ? animated : avatars);
                }
            }
            if (avatars + animated == 0)
            {
                continue;
            }
            const auto count = [](U32 n, const char* one, const char* many)
            { return n == 1 ? llformat("1 %s", one) : llformat("%u %s", n, many); };
            const std::string who = avatars > 0 && animated > 0
                ? count(avatars, "avatar", "avatars") + " and " + count(animated, "animated object", "animated objects")
                : avatars > 0 ? count(avatars, "avatar", "avatars") : count(animated, "animated object", "animated objects");
            add(who + " " + g.why + (avatars + animated == 1 ? " is" : " are") + " not in mirrors.");
        }
        return text;
    }

    /// Every avatar left out, by name and why, on one line of the log (the note counts them)
    void logLeftOut()
    {
        if (sLeftOut.empty())
        {
            return;
        }
        std::string line;
        for (const LeftOutAvatar& a : sLeftOut)
        {
            line += (line.empty() ? "" : ", ") + leftOutName(a) + " (" + leftOutWhy(a) + ")";
        }
        LL_INFOS("LuminousRT") << "Traced scene: " << sLeftOut.size() << " not in mirrors: " << line << LL_ENDL;
    }

    /// One paragraph of the note replaced (empty: taken out), the rest of the note kept; held: what it says now
    void replaceNote(std::string& held, const std::string& sentences)
    {
        if (sentences == held)
        {
            return;
        }
        sNote = LuminousPictureView::note(); // the note as shown, the snapshot's paragraphs included
        if (!held.empty())
        {
            const size_t at = sNote.find(held);
            if (at != std::string::npos)
            {
                size_t from = at;
                size_t count = held.size();
                if (from > 0 && sNote[from - 1] == '\n')
                {
                    --from;
                    ++count;
                }
                else if (from + count < sNote.size() && sNote[from + count] == '\n')
                {
                    ++count;
                }
                sNote.erase(from, count);
            }
        }
        held = sentences;
        LuminousPictureView::setNote(sNote); // say() adds after what is shown
        if (!sentences.empty())
        {
            say(sentences);
        }
    }

    /// The avatars' sentences in the note replaced (empty: taken out)
    void setAvatarNote(const std::string& sentences)
    {
        replaceNote(sAvatarNote, sentences);
    }

    /// The sentence on what the depth check left out: the objects and the avatars counted, your own avatar named
    /// (avatars counts it; none at all: taken out)
    void setObjectNote(U32 objects, U32 avatars = 0, bool self = false)
    {
        const U32 others = avatars - (self && avatars > 0 ? 1U : 0U);
        const U32 all = objects + avatars;
        std::string sentence;
        if (all == 1)
        {
            sentence = std::string(self ? "Your avatar" : avatars ? "One avatar" : "One object") +
                       " is not in mirrors: it could not be matched with the picture.";
        }
        else if (all > 1)
        {
            std::vector<std::string> who;
            if (self)
            {
                who.push_back("Your avatar");
            }
            if (others > 0)
            {
                who.push_back(llformat("%u %savatar%s", others, self ? "other " : "", others == 1 ? "" : "s"));
            }
            if (objects > 0)
            {
                who.push_back(llformat("%u object%s", objects, objects == 1 ? "" : "s"));
            }
            for (size_t i = 0; i < who.size(); ++i)
            {
                sentence += (i == 0 ? "" : i + 1 == who.size() ? " and " : ", ") + who[i];
            }
            sentence += " are not in mirrors: they could not be matched with the picture.";
        }
        replaceNote(sObjectNote, sentence);
    }

    void releaseScene()
    {
        sScene = nullptr;
        sCapture.reset();
        sInstances.clear();
        sRecords.clear();
        sRefs.clear();
        sTracing = false;
    }

    void beginLongWork()
    {
#if LL_DARWIN
        if (!sLongWork)
        {
            luminous_begin_long_work("Rendering a picture with traced reflections");
            sLongWork = true;
        }
#endif
    }

    void endLongWork()
    {
#if LL_DARWIN
        if (sLongWork)
        {
            luminous_end_long_work();
            sLongWork = false;
            LL_DEBUGS("LuminousRT") << "Put back: the sleep guard ended" << LL_ENDL;
        }
#endif
    }

    void finishPair()
    {
        sPairStage = 0;
        sPairWaits = 0;
        sPairSecond = nullptr;
        if (sPairPaused)
        {
            sPairPaused = false;
            unpause("the untraced and traced pair");
        }
    }

    /// The wait's hold and trial captures, from the start.
    void resetHold()
    {
        sTrials = 0;
        sTrialLast = TrialCounts();
        sTrialStill = TrialCounts();
        sMoved.clear();
        sHolding = sHoldOver = false;
    }

    /// The counts a capture would have now, compared with those when the still time began: a change beyond a
    /// flicker (TrialCounts::near) restarts the still time.
    void trialCount()
    {
        static LLCachedControl<U32> avatars_setting(gSavedSettings, "LuminousRTAvatarsMax", 0);
        CaptureLimits limits;
        limits.reach = reachSetting();
        limits.avatarsMax = avatars_setting;
        limits.quiet = true; // a trial capture's lines would repeat the render's capture's
        Capture trial;
        std::string why;
        const bool captured = trial.capture(LLViewerCamera::getInstance()->getOrigin(), limits, why);
        if (testFail() == 9)
        {
            throw std::runtime_error("thrown for a test (LuminousRTTestFail 9)");
        }
        TrialCounts now;
        if (captured)
        {
            const CaptureCounts& c = trial.counts();
            now = TrialCounts{ c.facesDrawn, c.facesTraced, c.avatarsWhole, c.avatarsLeftOut, c.uniqueTriangles,
                               c.placedTriangles, c.objectsInReach, c.objectsWaiting };
        }
        trial.freeGeometry();
        if (sTrials == 0 || sTrials == 3)
        {
            listCacheNear(sTrials == 0 ? "Wait, first trial" : "Wait, fourth trial");
        }
        const bool first = sTrials++ == 0;
        if (!captured)
        {
            sMoved = "the trial capture failed (" + why + ")";
            sStillClock.reset();
        }
        else if (first || !now.near(sTrialStill))
        {
            if (!first)
            {
                sMoved = llformat("faces drawn %u -> %u, traced %u -> %u, triangles %llu -> %llu unique, %llu -> %llu "
                                  "placed, avatars whole %u -> %u, left out %u -> %u, objects in reach %u -> %u, "
                                  "waiting for geometry or a drawn face %u -> %u",
                                  sTrialStill.facesDrawn, now.facesDrawn, sTrialStill.facesTraced, now.facesTraced,
                                  (unsigned long long)sTrialStill.uniqueTriangles, (unsigned long long)now.uniqueTriangles,
                                  (unsigned long long)sTrialStill.placedTriangles, (unsigned long long)now.placedTriangles,
                                  sTrialStill.avatarsWhole, now.avatarsWhole, sTrialStill.avatarsLeftOut, now.avatarsLeftOut,
                                  sTrialStill.objectsInReach, now.objectsInReach, sTrialStill.objectsWaiting,
                                  now.objectsWaiting);
                LL_DEBUGS("LuminousRT") << "Wait: the trial counts moved: " << sMoved << LL_ENDL;
            }
            sStillClock.reset();
            sTrialStill = now;
        }
        sTrialLast = now;
    }

    /// The line that ends the render, from what is known at its end.
    std::string renderLine()
    {
        std::string line = !sOutcome.empty() ? sOutcome
                         : sNarrowed       ? llformat("traced, roughness limit narrowed to %.2f", sRoughLimit)
                                           : std::string("traced");
        if (sNarrowed && !sOutcome.empty())
        {
            line += llformat(" (the roughness limit was narrowed to %.2f before)", sRoughLimit);
        }
        if (sReachShrunk > 0.f)
        {
            line += llformat("; reach shrunk to %.0f m for memory", sReachShrunk);
        }
        if (sAvatarsLimited)
        {
            line += llformat("; avatars limited to the nearest %u of %u for memory", sAvatarsKept, sAvatarsAll);
        }
        if (sLeaveOutRounds > 0)
        {
            line += llformat("; %u objects left out by the depth check in %u rounds", sObjectsLeftOut, sLeaveOutRounds);
        }
        if (sHaveShares)
        {
            const F64 base = (F64)llmax(sShares.checked > sShares.excluded ? sShares.checked - sShares.excluded : 0U, 1U);
            line += llformat("; check raw nearer %.4f %%, farther or missed %.4f %%, solid nearer %.4f %%, farther or "
                             "missed %.4f %%", sShares.nearer / base * 100.0, sShares.fartherOrMissed / base * 100.0,
                             sShares.solidNearer / base * 100.0, sShares.solidFartherOrMissed / base * 100.0);
        }
        else
        {
            line += "; no depth check";
        }
        if (sHaveCounts)
        {
            static const struct { U32 code; const char* name; } reasons[] = {
                { NOT_TRACED_IMPOSTOR, "impostor" }, { NOT_TRACED_SYSTEM_BODY, "system body" },
                { NOT_TRACED_LOADING, "still loading" }, { NOT_TRACED_AVATAR_LIMIT, "avatar limit" } };
            std::string by;
            for (const auto& r : reasons)
            {
                if (sCounts.drawnNotTracedBy[r.code] > 0)
                {
                    by += llformat("%s%s %u", by.empty() ? "" : ", ", r.name, sCounts.drawnNotTracedBy[r.code]);
                }
            }
            line += llformat("; avatars whole %u, left out %u (faces by reason: %s)", sCounts.avatarsWhole,
                             sCounts.avatarsLeftOut, by.empty() ? "none" : by.c_str());
            constexpr size_t NAMED = 8;
            for (size_t i = 0; i < sLeftOut.size() && i < NAMED; ++i)
            {
                line += (i == 0 ? "; not in mirrors: " : ", ") + leftOutName(sLeftOut[i]) + " (" + leftOutWhy(sLeftOut[i]) + ")";
            }
            if (sLeftOut.size() > NAMED)
            {
                line += llformat(" and %u more", (U32)(sLeftOut.size() - NAMED));
            }
        }
        else
        {
            line += "; avatars not captured";
        }
        return line + llformat("; %.1f s", sClock.getElapsedTimeF64().value());
    }

    /// A render made without traced reflections, in a user's words: why (plain, no figures), then what it shows
    std::string skippedNote(const std::string& plain)
    {
        return "Ray-traced reflections were skipped for this render: " + plain + ". It was made with the usual reflections.";
    }

    /// prepare's refusal: untraced, said once in the log with why and on screen in plain words (empty: why itself).
    bool refuse(const std::string& why, const std::string& plain = std::string())
    {
        sOutcome = "untraced: " + why;
        LL_INFOS("LuminousRT") << "Traced reflections left out of this render: " << why << LL_ENDL;
        say(skippedNote(plain.empty() ? why : plain));
        releaseScene();
        return false;
    }

    /// The time cap's projection over: the roughness limit narrows once (LuminousRTNarrowRoughLimit, the fade in
    /// proportion) and the render starts again from its first frame, still traced. false: already narrowed, or the
    /// limit in force is not above the narrowed one.
    bool narrow(const std::string& over)
    {
        static LLCachedControl<F32> narrow_setting(gSavedSettings, "LuminousRTNarrowRoughLimit", 0.15f);
        const F32 narrowed = llclamp((F32)narrow_setting, 0.f, 1.f);
        if (sNarrowed || narrowed >= sRoughLimit)
        {
            return false;
        }
        const F32 fade_was = sRoughFade;
        sRoughFade = llclamp(sRoughFade * narrowed / sRoughLimit, 0.f, narrowed);
        sRoughLimit = narrowed;
        sNarrowed = true;
        sProjected = false;
        sRestartTraced = true;
        LL_INFOS("LuminousRT") << "Traced render narrowed: " << over << "; the roughness limit narrowed to "
                               << llformat("%.2f", sRoughLimit) << ", the fade from " << llformat("%.3f", fade_was)
                               << " to " << llformat("%.3f", sRoughFade)
                               << "; drawn again from its first frame, traced" << LL_ENDL;
        say("Rough surfaces in this render show the usual reflections, so that it finishes in time.");
        return true;
    }
}

bool wanted()
{
    // With the option on after a trace stopped responding, the render still goes to prepare, which says why it is
    // drawn untraced
    static LLCachedControl<bool> option(gSavedSettings, "LuminousRTReflections", false);
    return sRenderImage && (available(nullptr) || (option && sLost));
}

std::string unavailableReason()
{
    std::string why;
    if (available(&why))
    {
        return std::string();
    }
    return why;
}

bool supported()
{
    // available()'s questions about the Mac, without the option and without its log line
    static LLCachedControl<bool> before_apple9(gSavedSettings, "LuminousRTAllowBeforeApple9", false);
    if (!LuminousMetal::metal())
    {
        return false;
    }
    LL::RHI::Device* device = LL::RHI::viewerDevice();
    if (!device)
    {
        return false;
    }
    const LL::RHI::Capabilities& caps = device->capabilities();
    return caps.rayTracing && (caps.rayTracingHardware || before_apple9);
}

bool loopbackGrid()
{
    // A Second Life grid reached through an address on this Mac is still Second Life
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
    for (const std::string& text : uris)
    {
        const std::string host = LLURI(text).hostName();
        if (host != "127.0.0.1" && host != "localhost" && host != "::1" && host != "[::1]")
        {
            return false;
        }
    }
    return true;
}

LL::RHI::RayTrace::Tracer* tracer()
{
    if (sTracer.isNull())
    {
        LL::RHI::Device* device = LL::RHI::viewerDevice();
        std::string why;
        if (!device || !Tracer::supported(*device, why))
        {
            return nullptr;
        }
        sTracer = Tracer::create(*device);
        if (sTracer.notNull() && !sReleaseHooked)
        {
            sReleaseHooked = true;
            // the tracer holds what the device made: it and the scene go before the device does
            LL::RHI::onViewerDeviceRelease([]()
            {
                releaseScene();
                sTracer = nullptr;
            });
        }
    }
    return sTracer.get();
}

void beginWait()
{
    sRenderImage = false;
    // A scene let go while a command buffer was still out (a render that timed out) leaves once the GPU has let go
    // of it; null while the option was never on in this session
    if (sTracer.notNull())
    {
        sTracer->collect();
    }
    if (!available(nullptr))
    {
        // With the option on after a trace stopped responding, the render goes to prepare without a wait, and
        // prepare says why it is drawn untraced
        static LLCachedControl<bool> option(gSavedSettings, "LuminousRTReflections", false);
        sRenderImage = option && sLost;
        return;
    }
    sRenderImage = true;
    resetHold();
    if (sPairStage != 0)
    {
        ++sPairWaits;
    }
    static LLCachedControl<bool> raster_wait(gSavedSettings, "LuminousRTPairRasterWait", false);
    if (sPairStage == 1 && !raster_wait)
    {
        // The pair's untraced half renders the held moment as an untraced render does: no wide cull, no boost, no
        // rear radius, no hold; the pair's pause stays
        LL_INFOS("LuminousRT") << "Untraced half of a pair: rendered without the traced reflections' wait" << LL_ENDL;
        return;
    }
    sWaiting = true;
    sBoost = true;
    startBoost();
    // Objects behind the camera are made from the cache out to the reach while the render waits
    const F32 draw = llmax(gAgentCamera.mDrawDistance, 1.f);
    const F32 fraction = gSavedSettings.getF32("SceneLoadRearMaxRadiusFraction");
    const F32 wanted_fraction = llclamp(reachSetting() / draw, 0.f, 1.f);
    LLControlVariable* rear = gSavedSettings.getControl("SceneLoadRearMaxRadiusFraction");
    if (sRearSaved < 0.f && wanted_fraction > fraction && rear)
    {
        sRearSaved = fraction;
        rear->setValue(LLSD(wanted_fraction), false); // unsaved: see putRearBack
    }
    keepAllOn();
    LL_INFOS("LuminousRT") << "Traced reflections: the wait culls round the camera out to " << reachSetting()
                           << " m, makes every cached object within it, and loads textures within the boost as if "
                           << "on screen" << LL_ENDL;
    wideCull();
    boostTextures(); // after the wide cull, which sets the eye the boost's radius counts from
    sCullClock.reset();
}

void retryUntraced(const std::string& why)
{
    // Not in a pair: its untraced half is drawn untraced anyway, and its traced half has finished the pair by then
    static LLCachedControl<bool> option(gSavedSettings, "LuminousRTReflections", false);
    if (!option || sPairStage != 0)
    {
        return;
    }
    // prepare refuses with this reason: its line, the note over the render and the render's line
    sRenderImage = true;
    sWaitFault = why;
    sWaitPlain = why;
}

void tickWait()
{
    if (!sWaiting || !sWaitFault.empty())
    {
        return;
    }
    try
    {
        cacheCull();
        if (sCullClock.getElapsedTimeF32() < 0.25f)
        {
            return;
        }
        sCullClock.reset();
        wideCull();
        tickBoost();
        boostTextures(); // the faces of objects made since, or all of them again within a smaller radius
        // The drawn classic parts' bakes read on the GPU (between frames: no encoder is open in an idle call)
        LuminousRT::readBakes();
        if (!LuminousRT::kernelsReady())
        {
            LuminousRT::pollKernels();
        }
        if (sTrials == 0 || sTrialClock.getElapsedTimeF32() >= 0.5f)
        {
            sTrialClock.reset();
            trialCount();
        }
    }
    catch (...)
    {
        // The wait ends here; prepare draws the render untraced with this reason and endRender puts all back
        bool memory = false;
        sWaitFault = currentErrorReason("while the scene round the camera was read", memory);
        sWaitPlain = memory ? "there was not enough memory" : "an error stopped them";
        sHoldOver = true;
        LL_WARNS("LuminousRT") << "Traced reflections' wait ended by " << sWaitFault << LL_ENDL;
    }
}

bool waitHolds()
{
    if (!sWaiting || sHoldOver)
    {
        return false;
    }
    const std::string leaving_why = leaving();
    if (!leaving_why.empty())
    {
        // prepare ends the render as stopped
        sHoldOver = true;
        LL_INFOS("LuminousRT") << "Traced reflections' wait ended: " << leaving_why << LL_ENDL;
        putKeepAllBack();
        return false;
    }
    if (!sHolding)
    {
        sHolding = true;
        sHoldClock.reset(); // the cap counts from the end of the snapshot's own wait
    }
    static LLCachedControl<F32> settle(gSavedSettings, "LuminousRTSettleSeconds", 10.f);
    std::string bakes;
    const bool bakes_pending = LuminousRT::bakesPending(bakes);
    const bool kernels = LuminousRT::kernelsReady();
    // two trials or more, the same counts for a second
    const bool still = sTrials >= 2 && sStillClock.getElapsedTimeF32() >= 1.f;
    const F32 held = sHoldClock.getElapsedTimeF32();
    std::string texture_first;
    const U32 textures_short = boostTexturesShort(texture_first);
    if (still && !bakes_pending && kernels && textures_short == 0)
    {
        sHoldOver = true;
        LL_INFOS("LuminousRT") << "Traced reflections' wait settled, held " << held << " s past the snapshot's wait ("
                               << sTrials << " trial captures): faces drawn " << sTrialLast.facesDrawn << ", traced "
                               << sTrialLast.facesTraced << ", avatars whole " << sTrialLast.avatarsWhole << ", left out "
                               << sTrialLast.avatarsLeftOut << ", objects in reach " << sTrialLast.objectsInReach
                               << ", waiting " << sTrialLast.objectsWaiting << keepAllLine() << LL_ENDL;
        putKeepAllBack();
        return false;
    }
    if (held >= llmax((F32)settle, 0.f))
    {
        sHoldOver = true;
        std::string moving;
        if (!still)
        {
            moving = "the capture's counts (" + (sMoved.empty() ? std::string("fewer than two trial captures") : sMoved) + ")";
        }
        if (bakes_pending)
        {
            moving += (moving.empty() ? "" : "; ") + std::string("bakes: ") + bakes;
        }
        if (!kernels)
        {
            moving += (moving.empty() ? "" : "; ") + std::string("the ray-tracing kernels still loading");
        }
        if (textures_short > 0)
        {
            // the render goes on with these textures at the level they have
            moving += (moving.empty() ? "" : "; ") + llformat("%u of %u textures within the boost below the level their "
                                                              "distance asks for (the first ",
                                                              textures_short, (U32)sBoostTextures.size())
                      + texture_first + ")";
        }
        LL_INFOS("LuminousRT") << "Traced reflections' wait ended at its cap of " << (F32)settle
                               << " s past the snapshot's wait; still moving: " << moving << "; objects in reach "
                               << sTrialLast.objectsInReach << ", waiting " << sTrialLast.objectsWaiting
                               << keepAllLine() << LL_ENDL;
        putKeepAllBack();
        return false;
    }
    return true;
}

bool boosted(const LLFace* face)
{
    if (!sBoost || !face)
    {
        return false;
    }
    return dist_vec_squared(face->mCenterAgent, sEye) <= sBoostRadius * sBoostRadius;
}

F32 boostedImportance(const LLFace* face)
{
    // A face in view keeps the weight the texture list gives it
    if (!boosted(face) || face->mLuminousInView)
    {
        return 0.f;
    }
    // The distance LLFace::calcPixelArea weighs: to the centre of the face's box, less half its diagonal
    LLVector4a center;
    center.setAdd(face->mExtents[0], face->mExtents[1]);
    center.mul(0.5f);
    LLVector4a size;
    size.setSub(face->mExtents[1], face->mExtents[0]);
    size.mul(0.5f);
    LLVector4a eye;
    eye.load3(sEye.mV);
    LLVector4a to_face;
    to_face.setSub(center, eye);
    const F32 dist = llmax(to_face.getLength3().getF32() - size.getLength3().getF32(), 0.001f);
    return LLFace::calcImportanceToCamera(1.f, dist);
}

static bool prepareScene(U32 render_w, U32 render_h, std::string& why)
{
    why.clear();
    sWaiting = false;
    putKeepAllBack();
    if (!sRenderImage)
    {
        return false; // a preview, a picture kept as an image, or the option off when the wait began
    }
    if (sBoost)
    {
        LL_INFOS("LuminousRT") << "Traced render: textures held for mirrors within " << llformat("%.0f", sBoostRadius)
                               << " m (" << llformat("%.0f", boostHeldMB()) << " MB of the texture budget "
                               << llformat("%.0f", textureBudgetMB()) << " MB, share " << llformat("%.2f", boostShare())
                               << ")" << LL_ENDL;
        std::string first;
        const U32 short_count = boostTexturesShort(first);
        LL_INFOS("LuminousRT") << "Traced render: " << sBoostTextures.size() << " textures of faces within the boost, "
                               << short_count << " below the level their distance asks for"
                               << (short_count > 0 ? " (the first " + first + ")" : std::string()) << LL_ENDL;
    }
    dropBoostTextures();
    sBegun = true;
    sFailed = sRedo = sStop = sInFrames = sChecked = sProjected = false;
    sHaveCounts = sHaveShares = false;
    sPieceChecks.clear();
    sNarrowed = sRestartTraced = sAvatarsLimited = sFootprintTested = false;
    sAvatarsKept = sAvatarsAll = 0;
    sReachShrunk = 0.f;
    sPieces = 0;
    sPiece = Piece{};
    sTracedFrames = 0;
    sLeftOut.clear();
    sNote.clear();
    sAvatarNote.clear();
    sObjectNote.clear();
    sLeaveOutRounds = 0;
    sObjectsLeftOut = 0;
    {
        // the roughness limit and its fade as the frame constants clamp them
        static LLCachedControl<F32> rough_limit(gSavedSettings, "LuminousRTRoughLimit", 0.3f);
        static LLCachedControl<F32> rough_fade(gSavedSettings, "LuminousRTRoughFade", 0.25f);
        sRoughLimit = llclamp((F32)rough_limit, 0.f, 1.f);
        sRoughFade = llclamp((F32)rough_fade, 0.f, sRoughLimit);
    }
    sOutcome.clear();
    sBuildStop.clear();
    sLastFrameAt = -1.0;
    sPolls = 0;
    sFrameIndex = 0;
    sClock.reset();
    {
        // Both halves of a pair log it: the same held camera
        const LLViewerCamera* camera = LLViewerCamera::getInstance();
        const LLVector3 eye = camera->getOrigin();
        const LLVector3 at = camera->getAtAxis();
        const LLVector3 up = camera->getUpAxis();
        LL_INFOS("LuminousRT") << "Render camera: eye " << llformat("%.3f %.3f %.3f", eye.mV[0], eye.mV[1], eye.mV[2])
                               << ", looking " << llformat("%.4f %.4f %.4f", at.mV[0], at.mV[1], at.mV[2]) << ", up "
                               << llformat("%.4f %.4f %.4f", up.mV[0], up.mV[1], up.mV[2]) << ", view "
                               << llformat("%.4f", camera->getView()) << " rad, " << render_w << "x" << render_h
                               << (sPairStage == 1 ? " (untraced half of a pair)" : sPairStage == 2 ? " (traced half of a pair)" : "")
                               << LL_ENDL;
    }
    if (!available(&why))
    {
        return refuse(why);
    }
    if (!sWaitFault.empty())
    {
        why = sWaitFault;
        return refuse(why, sWaitPlain);
    }
    if (sPairStage == 1)
    {
        why = "the untraced half of a pair (LuminousRTBoardPair)";
        sOutcome = "untraced: " + why;
        LL_INFOS("LuminousRT") << "Traced reflections left out of this render: " << why << LL_ENDL;
        return false;
    }
    {
        const std::string leaving_why = leaving();
        if (!leaving_why.empty())
        {
            stopFor(leaving_why);
            return false;
        }
    }
    const bool on_this_mac = loopbackGrid();
    // The cap is lifted on a grid on this Mac, unless the test switch keeps it
    sCapLifted = on_this_mac && !gSavedSettings.getBOOL("LuminousRTTestCapAlways");
    if (testFail() == 3 && !on_this_mac)
    {
        LL_WARNS("LuminousRT") << "LuminousRTTestFail 3 (a real time-out) runs only on a grid on this Mac: cleared" << LL_ENDL;
        gSavedSettings.setU32("LuminousRTTestFail", 0);
    }
    // The scene follows the render frame by frame; the test switch pauses it for the render's length
    static LLCachedControl<bool> pause_scene(gSavedSettings, "LuminousRTPauseScene", false);
    if (pause_scene && !LuminousPhotoMode::scenePaused())
    {
        gSavedSettings.setBOOL("LuminousScenePaused", true);
        sPaused = true;
    }
    Tracer* t = tracer();
    if (!t)
    {
        return refuse("the tracer could not be made", "an error stopped them");
    }
    // The kernels: their load started here if the idle poll has not, then at most two seconds
    LLTimer kernel_wait;
    LuminousRT::pollKernels();
    while (!LuminousRT::kernelsReady() && kernel_wait.getElapsedTimeF32() < 2.f)
    {
        ms_sleep(10);
        LuminousRT::pollKernels();
    }
    if (!LuminousRT::kernelsReady())
    {
        return refuse("the ray-tracing kernels were not ready in time", "their programs were still loading");
    }

    // The scene's share of the render's memory (LuminousRTMemoryShare of the limit) holds the build's peak and the
    // capture's CPU copies; the traced pass's bytes a pixel are the render's estimate's. Over the share, the whole
    // avatars are limited to the nearest that fit, then the reach shrinks with the nearest avatar kept; under the
    // least reach the render is untraced.
    static LLCachedControl<F32> reach_min_setting(gSavedSettings, "LuminousRTReachMin", 24.f);
    static LLCachedControl<F32> share_setting(gSavedSettings, "LuminousRTMemoryShare", 0.25f);
    static LLCachedControl<U32> avatars_setting(gSavedSettings, "LuminousRTAvatarsMax", 0);
    const F32 reach_min = llmax((F32)reach_min_setting, 1.f);
    const U64 limit = LuminousHDRSnapshot::renderMemoryLimit();
    // the share lies within 0.0001 (for tests: a share that makes any scene too big) and 1
    const F64 share_asked = (F64)share_setting;
    const F64 share = llclamp(share_asked, 0.0001, 1.0);
    if (share != share_asked)
    {
        LL_INFOS("LuminousRT") << llformat("LuminousRTMemoryShare %g taken as %g (the share lies within 0.0001 and 1)",
                                           share_asked, share) << LL_ENDL;
    }
    const U64 budget = U64((F64)limit * share);
    CaptureLimits limits;
    limits.reach = reachSetting();
    limits.avatarsMax = avatars_setting;
    sOrigin = LLViewerCamera::getInstance()->getOrigin();
    const U64 footprint_before = LuminousHDRSnapshot::renderFootprint();
    sCapture = std::make_unique<Capture>();
    U64 need = 0;
    U64 structures = 0;
    U64 cpu = 0;
    U32 avatars_all = 0;
    LL::RHI::RayTrace::Estimate estimate{};
    constexpr int MOST_ATTEMPTS = 32;
    U32 keep_before = 0; // the avatar limit the attempt before set; 0: none
    for (int attempt = 0;; ++attempt)
    {
        if (!sCapture->capture(sOrigin, limits, why))
        {
            return refuse(why, "the scene round the camera could not be read");
        }
        estimate = t->estimate(sCapture->desc());
        if (estimate.builtBytes == 0 && estimate.peakBytes == 0)
        {
            return refuse("the scene could not be sized for ray tracing", "an error stopped them");
        }
        // the build peak at the built size: compacted sizes are known only after a build
        structures = llmax(estimate.peakBytes, estimate.geometryBytes + estimate.tableBytes + estimate.builtBytes +
                                                   estimate.scratchPeakBytes + estimate.marginBytes);
        cpu = sCapture->cpuBytes();
        need = structures + cpu;
        const std::vector<AvatarCost> costs = sCapture->avatarCosts();
        if (attempt == 0)
        {
            avatars_all = (U32)costs.size();
        }
        if (need <= budget || limit == 0)
        {
            break;
        }
        if (attempt + 1 >= MOST_ATTEMPTS)
        {
            return refuse(llformat("the scene did not fit its memory share after %d captures (%llu MB of %llu MB)",
                                   MOST_ATTEMPTS, (unsigned long long)(need >> 20), (unsigned long long)(budget >> 20)),
                          "the scene is too large for the memory they may use");
        }
        const U32 avatars = (U32)costs.size();
        // The avatars are limited while the limit bites: a capture that came back with more whole avatars than the
        // limit the attempt before set goes on to a smaller reach
        if (avatars > 1 && (keep_before == 0 || avatars <= keep_before))
        {
            // What each whole avatar holds (its structures and geometry copies, its CPU copies): the nearest that
            // fit beside the rest of the scene are kept, at least one, fewer than now
            std::vector<U64> bytes;
            bytes.reserve(avatars);
            U64 all = 0;
            for (const AvatarCost& a : costs)
            {
                U64 b = a.cpuBytes;
                for (U32 mesh : a.meshes)
                {
                    b += mesh < estimate.meshBytes.size() ? estimate.meshBytes[mesh] : 0;
                }
                bytes.push_back(b);
                all += b;
            }
            const U64 rest = need > all ? need - all : 0;
            U32 keep = 0;
            U64 kept = 0;
            while (keep < avatars && rest + kept + bytes[keep] <= budget)
            {
                kept += bytes[keep];
                ++keep;
            }
            keep = llclamp(keep, 1U, avatars - 1);
            keep_before = keep;
            limits.avatarsMax = keep;
            sAvatarsLimited = true;
            sAvatarsKept = keep;
            sAvatarsAll = avatars_all;
            LL_INFOS("LuminousRT") << "Traced scene: avatars limited to the nearest " << keep << " of " << avatars_all
                                   << " that fit (the scene needs " << (need >> 20) << " MB of its " << (budget >> 20)
                                   << " MB share)" << LL_ENDL;
        }
        else
        {
            limits.reach *= 0.75f;
            if (limits.reach < reach_min)
            {
                return refuse(llformat("reach under %.0f m: the scene within %.0f m does not fit its memory share "
                                       "(%llu MB of %llu MB)", reach_min, reach_min, (unsigned long long)(need >> 20),
                                       (unsigned long long)(budget >> 20)),
                              "the scene is too large for the memory they may use");
            }
            LL_INFOS("LuminousRT") << "Traced scene: reach shrinks to " << llformat("%.1f", limits.reach)
                                   << " m (the scene needs " << (need >> 20) << " MB of its " << (budget >> 20)
                                   << " MB share)" << LL_ENDL;
        }
    }

    LLTimer build_time;
    LL::RHI::RayTrace::BuildLimits build_limits;
    build_limits.testRefuseAllocation = testFail() == 6;
    sScene = t->build(sCapture->desc(), build_limits, []() { return betweenBatches() == Poll::Continue; }, why);
    if (t->lost())
    {
        sLost = true;
    }
    if (sScene.isNull())
    {
        if (sStop)
        {
            const std::string outcome = sOutcome.empty() ? std::string("stopped while the scene was built") : sOutcome;
            releaseScene();
            sOutcome = outcome;
            LL_INFOS("LuminousRT") << "Traced render stopped while its scene was built" << LL_ENDL;
            return false;
        }
        const std::string reason = !sBuildStop.empty() ? sBuildStop
                                                       : "the scene could not be built for ray tracing (" + why + ")";
        return refuse(reason, "the scene could not be prepared for them");
    }
    sCounts = sCapture->counts();
    sHaveCounts = true;
    // The local lights' table, grid and projectors: once a render, while nothing of the scene is in flight
    for (const SceneBuffer& buffer : sCapture->sceneBuffers())
    {
        if (!sScene->setBuffer(buffer.slot, buffer.bytes, why))
        {
            return refuse("the scene's lights were refused (" + why + ")", "an error stopped them");
        }
    }
    const LL::RHI::RayTrace::BuildStats& stats = sScene->stats();
    {
        // The estimate beside what the build and the capture held at the build's peak
        const U64 cpu_built = sCapture->cpuBytes();
        const U64 footprint_after = LuminousHDRSnapshot::renderFootprint();
        const std::string footprint = footprint_before > 0 && footprint_after > 0
            ? llformat("footprint %+lld MB across capture and build",
                       (long long)(((S64)footprint_after - (S64)footprint_before) / 1048576))
            : std::string("footprint not read");
        LL_INFOS("LuminousRT") << llformat("Traced scene memory: estimated %llu MB (structures %llu MB at the build's peak, "
                                           "capture CPU %llu MB), measured %llu MB (the build's peak %llu MB + CPU %llu MB), "
                                           "%s; share %llu MB",
                                           (unsigned long long)(need >> 20), (unsigned long long)(structures >> 20),
                                           (unsigned long long)(cpu >> 20),
                                           (unsigned long long)((stats.peakBytes + cpu_built) >> 20),
                                           (unsigned long long)(stats.peakBytes >> 20),
                                           (unsigned long long)(cpu_built >> 20), footprint.c_str(),
                                           (unsigned long long)(budget >> 20))
                               << LL_ENDL;
        // Term by term, in tenths of a MB: the structures as built without the refittable meshes' triangle data
        // (the estimate's Metal sizes without the buffers, the build's with them less what it measured that leaves
        // out), that triangle data, the tables, the scratch (the larger of the batches' and the instance
        // structure's), the geometry, and the estimate's allowance for the refittable triangles (printed as its
        // margin), which the build has no figure for
        const auto mb = [](F64 bytes) { return bytes / 1048576.0; };
        LL_INFOS("LuminousRT") << llformat("Traced scene memory by term, estimated / measured: structures as built "
                                           "%.1f / %.1f MB, triangle data %.1f / %.1f MB, tables %.1f / %.1f MB, "
                                           "scratch %.1f / %.1f MB, geometry %.1f / %.1f MB, margin %.1f MB; "
                                           "the build's peak %.1f / %.1f MB",
                                           mb((F64)(estimate.builtBytes - estimate.triangleDataBytes)),
                                           mb((F64)stats.builtBytes - (F64)stats.triangleDataBytes),
                                           mb((F64)estimate.triangleDataBytes), mb((F64)stats.triangleDataBytes),
                                           mb((F64)estimate.tableBytes), mb((F64)stats.tableBytes),
                                           mb((F64)estimate.scratchPeakBytes), mb((F64)stats.scratchBytes),
                                           mb((F64)estimate.geometryBytes), mb((F64)stats.geometryBytes),
                                           mb((F64)estimate.marginBytes), mb((F64)structures), mb((F64)stats.peakBytes))
                               << LL_ENDL;
    }
    sLeftOut = sCapture->leftOutAvatars();
    logLeftOut();
    sCapture->freeGeometry();
    sTracing = true;
    beginLongWork();
    LL_INFOS("LuminousRT") << "Traced scene within " << limits.reach << " m: " << sCapture->countsLine() << "; estimated "
                           << (estimate.builtBytes >> 20) << " MB built, " << (estimate.peakBytes >> 20)
                           << " MB at the peak; built " << stats.meshes << " meshes, " << stats.instances << " instances ("
                           << stats.instancesMirrored << " mirrored), " << stats.triangles << " triangles ("
                           << stats.placedTriangles << " placed), " << (stats.structureBytes >> 20) << " MB of structures, "
                           << (stats.geometryBytes >> 20) << " MB of geometry, " << stats.texturesBound << " textures ("
                           << stats.texturesMissing << " missing) in " << build_time.getElapsedTimeF64().value() * 1000.0
                           << " ms; the scene's share " << (budget >> 20) << " MB" << LL_ENDL;
    sReach = limits.reach;
    if (limits.reach < reachSetting())
    {
        sReachShrunk = limits.reach;
        say(llformat("Mirrors in this render show the scene out to %.0f m: more would not fit in memory. Farther away "
                     "they show the usual reflections.", limits.reach));
    }
    setAvatarNote(avatarNote());
    return true;
}

bool prepare(U32 render_w, U32 render_h, std::string& why)
{
    try
    {
        return prepareScene(render_w, render_h, why);
    }
    catch (...)
    {
        // Nothing of the scene is in flight yet: the render is drawn untraced with the reason, not enough memory
        // included (refuse lets the scene go before the render is drawn)
        bool memory = false;
        why = currentErrorReason("while the scene was captured or built", memory);
        return refuse(why, memory ? "there was not enough memory" : "an error stopped them");
    }
}

void setFrame(const Core& core, U32 frames, U32 pieces)
{
    sCore = core;
    sFrames = frames;
    sFrameIndex = 0;
    sPieces = pieces;
    sPiece = Piece{};
    sInFrames = sTracing;
    if (sTracing && sCapture)
    {
        // The render's frames draw with the occlusion state the live view left and never test it again: the groups
        // that hold traced objects are drawn, as the capture's culls saw them (test 7 leaves the state as it is)
        static LLCachedControl<U32> mutation(gSavedSettings, "LuminousRTTestMutation", 0);
        const U32 cleared = mutation == 7 ? 0 : sCapture->unoccludeTraced();
        if (cleared > 0)
        {
            LL_INFOS("LuminousRT") << "Traced render: " << cleared << " spatial groups holding traced objects were "
                                   << "held occluded by the live view; the render's frames draw them" << LL_ENDL;
        }
    }
}

void setPiece(const Piece& piece)
{
    sPiece = piece;
    if (piece.count == 0)
    {
        return;
    }
    // Each piece counts its own frames and checks on its own warm-up frame
    sFrameIndex = 0;
    sChecked = false;
    sPolls = 0;
    LL_DEBUGS("LuminousRT") << "Piece " << piece.index + 1 << " of " << piece.count << ": origin " << piece.originX << ", "
                            << piece.originY << " in " << piece.wholeW << "x" << piece.wholeH << ", ray core "
                            << piece.core.x0 << ", " << piece.core.y0 << " " << piece.core.w << "x" << piece.core.h << LL_ENDL;
}

bool tracing()
{
    return sTracing && !sFailed;
}

FrameState frameNow()
{
    FrameState state{ Mode::Off, nullptr, nullptr, sOrigin, sCore, sFrameIndex, sFrames };
    state.piece = sPiece;
    state.roughLimit = sRoughLimit;
    state.roughFade = sRoughFade;
    state.reach = sReach;
    if (sPieces > 0)
    {
        state.core = sPiece.core;
    }
    sMode = Mode::Off;
    if (!sTracing || sFailed || sStop || sScene.isNull() || sTracer.isNull() || !sCapture ||
        LuminousHDRSnapshot::finishingPieces())
    {
        return state;
    }
    if (sPieces > 0 && sPiece.count == 0)
    {
        return state; // the pieces' exposure is metered, or the whole picture is finished
    }
    const std::string leaving_why = leaving();
    if (!leaving_why.empty())
    {
        stopFor(leaving_why);
        return state;
    }
    const bool warming_up = LuminousPhotoMode::warmingUp();
    // The scene as the raster drew this frame: what moved or changed is refitted, rebuilt or added before the
    // frame's instances and textures are set. An exception here (a scene walk's allocation) gives the render up:
    // it is drawn again untraced with the scene released.
    try
    {
        // held here: the scene outlives the viewer's work between the update's batches, whatever that releases
        Ref<Scene> scene = sScene;
        LLTimer read_time;
        std::string why;
        FrameChanges changes;
        if (!sCapture->frameUpdate(sInstances, sRecords, sRefs, changes, why))
        {
            fail(Failure::Build, "the scene could not follow this frame (" + why + ")");
            return state;
        }
        const F64 read_ms = read_time.getElapsedTimeF64().value() * 1000.0;
        LLTimer update_time;
        LL::RHI::RayTrace::UpdateStats stats;
        if (!changes.meshes.empty() || !changes.faceRecords.empty())
        {
            if (!scene->updateMeshes(changes.meshes, changes.faceRecords,
                                     []() { return betweenBatches() == Poll::Continue; }, stats, why))
            {
                if (!sStop)
                {
                    fail(Failure::Build, "the scene's changes could not be built (" + why + ")");
                }
                return state;
            }
        }
        if (!scene->setInstances(sInstances, sRecords, why) || !scene->setTextures(sRefs, why))
        {
            fail(Failure::Build, "the frame's instances or textures were refused (" + why + ")");
            return state;
        }
        LL_INFOS("LuminousRT") << "Traced frame " << (warming_up ? std::string("warm-up") : std::to_string(sFrameIndex + 1))
                               << (sPieces > 0 ? llformat(" (piece %u of %u)", sPiece.index + 1, sPiece.count) : std::string())
                               << " changes: rebuilt " << changes.shapesRebuilt << " shapes, reposed " << changes.avatarsReposed
                               << " avatars (+" << changes.avatarsAdded << " -" << changes.avatarsRemoved << "), "
                               << changes.instancesMoved << " instances moved / " << changes.instancesAdded << " added / "
                               << changes.instancesRemoved << " removed"
                               << (changes.instancesLeftOut > 0 ? llformat(" / %u left out by the depth check", changes.instancesLeftOut)
                                                                : std::string())
                               << ", " << changes.facesChanged << " faces changed; scene read "
                               << llformat("%.2f", read_ms) << " ms, update "
                               << llformat("%.2f", update_time.getElapsedTimeF64().value() * 1000.0) << " ms (GPU "
                               << llformat("%.2f", stats.gpuMs) << " ms, peak " << (stats.peakBytes >> 20) << " MB)" << LL_ENDL;
    }
    catch (...)
    {
        failWithCurrentError("while the scene was followed in this frame");
        return state;
    }
    static LLCachedControl<U32> debug_view(gSavedSettings, "LuminousRTDebugView", 0);
    static LLCachedControl<bool> check_each_frame(gSavedSettings, "LuminousRTCheckEachFrame", false);
    if (debug_view != 0)
    {
        state.mode = Mode::Debug;
    }
    else if (warming_up)
    {
        state.mode = Mode::Check;
    }
    else
    {
        state.mode = sChecked && !check_each_frame ? Mode::Reflect : Mode::CheckAndReflect;
    }
    // the warm-up frame is not one of the render's frames, in a debug view too
    if (!warming_up)
    {
        ++sFrameIndex;
        ++sTracedFrames;
    }
    sMode = state.mode;
    state.tracer = sTracer.get();
    state.scene = sScene.get();
    state.lightCount = sCapture->lightCount();
    state.forwardLights = sCapture->forwardLights();
    return state;
}

Poll betweenBatches()
{
    if (sStop || sFailed)
    {
        return Poll::Stop;
    }
    try
    {
        ++sPolls;
        if (testFailHere(5) && sPolls == testFailAt())
        {
            throw std::runtime_error("thrown for a test (LuminousRTTestFail 5)");
        }
        const std::string leaving_why = leaving();
        if (!leaving_why.empty())
        {
            stopFor(leaving_why);
            return Poll::Stop;
        }
        if (LuminousHDRSnapshot::serviceDuringRender())
        {
            sStop = true;
            sOutcome = "stopped between the trace's batches";
            LL_INFOS("LuminousRT") << "Traced render stopped between batches" << LL_ENDL;
            return Poll::Stop;
        }
        static LLCachedControl<F32> cap(gSavedSettings, "LuminousRTTimeCap", 120.f);
        if (!sCapLifted && cap > 0.f && sClock.getElapsedTimeF32() > cap)
        {
            fail(Failure::TimeCap, "it reached the " + seconds((F32)cap) + " seconds a render may hold the viewer on this grid");
            return Poll::Stop;
        }
    }
    catch (...)
    {
        failWithCurrentError("between the trace's batches");
        return Poll::Stop;
    }
    return Poll::Continue;
}

namespace
{
    /// A nearer share over its limit: the rays meet something nearer than the picture shows it. The instances that
    /// hold most of those pixels (most first, as many as the shares need by their pixels, at most NEARER_MOST) are
    /// left out of the rays' scene for the rest of the render, and the next frame checks again; a render's frames
    /// are drawn again from the first when this frame counted, or in pieces past the first piece's warm-up. At most
    /// LEAVE_OUT_ROUNDS rounds a render. An object or avatar goes whole (an avatar with its classic body, hair and
    /// worn prims), its other instances' pixels with it. The solid share is taken to fall with the raw one in
    /// proportion. false:
    /// nothing left out (no rounds left, no culprit that belongs to one object): the render is given up.
    constexpr U32 LEAVE_OUT_ROUNDS = 2;
    bool leaveOutNearer(const CheckShares& shares, const CheckShares& judged, F32 nearer_limit, F32 nearer_raw_limit)
    {
        if (!sCapture || sLeaveOutRounds >= LEAVE_OUT_ROUNDS || judged.nearer == 0)
        {
            return false;
        }
        const F64 base = (F64)llmax(judged.checked > judged.excluded ? judged.checked - judged.excluded : 0U, 1U);
        const F64 solid_per_raw = (F64)judged.solidNearer / (F64)judged.nearer;
        U64 taken = 0;
        std::string names;
        U32 left = 0;
        for (U32 k = 0; k < NEARER_MOST && shares.nearerMost[k] != NO_CULPRIT; ++k)
        {
            const F64 raw_after = ((F64)judged.nearer - (F64)taken) / base;
            if (left > 0 && raw_after <= (F64)nearer_raw_limit && raw_after * solid_per_raw <= (F64)nearer_limit)
            {
                break; // the shares fall under their limits without the rest
            }
            std::string what;
            if (sCapture->leaveOutObject(shares.nearerMost[k], what))
            {
                taken += shares.nearerMostPixels[k];
                names += llformat("%s%s (%u nearer pixels)", names.empty() ? "" : "; ", what.c_str(),
                                  shares.nearerMostPixels[k]);
                ++left;
            }
            else if (sCapture->isLeftOut(shares.nearerMost[k]))
            {
                taken += shares.nearerMostPixels[k]; // another instance of what this round left out: an avatar's
                                                     // body, hair and worn prims are instances of their own kinds
            }
        }
        if (left == 0)
        {
            return false;
        }
        ++sLeaveOutRounds;
        sObjectsLeftOut = sCapture->leftOutCount();
        bool self = false;
        const U32 avatars = sCapture->leftOutAvatarCount(self);
        // this frame drew no reflection: a counted frame (or a piece past the first piece's warm-up) has the render
        // drawn again from its first frame; a warm-up's next frame checks again at once
        const bool warm_up = sMode == Mode::Check;
        const bool first_piece = sPieces == 0 || sPiece.index == 0;
        const bool again = !(warm_up && first_piece);
        sChecked = false;
        sHaveShares = false; // the render's line gives the checks after this one
        if (again)
        {
            sRestartTraced = true;
        }
        LL_INFOS("LuminousRT") << "Depth check: left out of the rays' scene for this render (round " << sLeaveOutRounds
                               << " of " << LEAVE_OUT_ROUNDS << ", " << sCapture->leftOutCount()
                               << " objects in all, " << avatars << " of them avatars): " << names << "; "
                               << (again ? "the render is drawn again from its first frame, checked again"
                                         : "the next frame checks again")
                               << LL_ENDL;
        setObjectNote(sCapture->leftOutCount() - avatars, avatars, self);
        return true;
    }
}

bool noteCheck(const CheckShares& shares)
{
    // first: the render's (in pieces, the piece's) first check
    const bool first = !sChecked;
    sChecked = true;
    static LLCachedControl<F32> nearer_limit(gSavedSettings, "LuminousRTCheckNearer", 0.0005f);
    static LLCachedControl<F32> nearer_raw_limit(gSavedSettings, "LuminousRTCheckNearerRaw", 0.005f);
    static LLCachedControl<F32> farther_raw_limit(gSavedSettings, "LuminousRTCheckFartherRaw", 0.30f);
    static LLCachedControl<F32> farther_limit(gSavedSettings, "LuminousRTCheckFarther", 0.30f);
    // How near a check comes to its limits: the largest share over its own limit
    const auto closeness = [&](const CheckShares& s)
    {
        const F64 b = (F64)llmax(s.checked > s.excluded ? s.checked - s.excluded : 0U, 1U);
        const auto over = [](F64 value, F32 limit) { return value / llmax((F64)limit, 1e-9); };
        return llmax(llmax(over(s.solidNearer / b, nearer_limit), over(s.nearer / b, nearer_raw_limit)),
                     llmax(over(s.fartherOrMissed / b, farther_raw_limit), over(s.solidFartherOrMissed / b, farther_limit)));
    };
    // In pieces each piece checks its own pixels; the render is judged on the sums of the pieces checked so far
    // (each by its latest check) over the whole ray core, so a mismatch weighs as its share of the whole picture
    CheckShares judged = shares;
    const bool in_pieces = sPieces > 0 && sPiece.count > 0 && sPiece.index < sPiece.count;
    U32 pieces_checked = 0;
    U64 pieces_counted = 0; // the pixels the pieces' checks counted, the overlaps by each piece that holds them
    if (in_pieces)
    {
        if (sPieceChecks.size() != sPiece.count)
        {
            sPieceChecks.assign(sPiece.count, CheckShares{});
        }
        sPieceChecks[sPiece.index] = shares;
        U64 checked = 0, agree = 0, nearer = 0, farther = 0, excluded = 0, solid_nearer = 0, solid_farther = 0;
        for (const CheckShares& p : sPieceChecks)
        {
            pieces_checked += p.checked > 0 ? 1U : 0U;
            checked += p.checked;
            agree += p.agree;
            nearer += p.nearer;
            farther += p.fartherOrMissed;
            excluded += p.excluded;
            solid_nearer += p.solidNearer;
            solid_farther += p.solidFartherOrMissed;
        }
        // The base is the whole ray core, counted once. The pieces' cores overlap at their seams, so once the
        // pieces' checked pixels pass the whole core their sums count the overlaps twice: every sum is then scaled
        // to the whole core (the shares stay the pieces' average over the pixels they checked).
        const U64 core_pixels = (U64)sCore.w * sCore.h;
        const F64 scale = core_pixels > 0 && checked > core_pixels ? (F64)core_pixels / (F64)checked : 1.0;
        const auto u32 = [scale](U64 value) { return (U32)llmin((U64)((F64)value * scale + 0.5), (U64)U32_MAX); };
        pieces_counted = checked;
        judged.checked = core_pixels > 0 ? (U32)llmin(core_pixels, (U64)U32_MAX) : u32(checked);
        judged.agree = u32(agree);
        judged.nearer = u32(nearer);
        judged.fartherOrMissed = u32(farther);
        judged.excluded = u32(excluded);
        judged.solidNearer = u32(solid_nearer);
        judged.solidFartherOrMissed = u32(solid_farther);
    }
    if (!sHaveShares || closeness(judged) > closeness(sShares))
    {
        sShares = judged;
        sHaveShares = true;
    }
    // the piece's (or the one piece's) own shares, as checked
    {
        const F64 own_base = (F64)llmax(shares.checked > shares.excluded ? shares.checked - shares.excluded : 0U, 1U);
        LL_INFOS("LuminousRT") << "Depth check: " << shares.checked << " pixels, " << shares.agree << " agree, nearer "
                               << shares.nearer / own_base * 100.0 << " %, farther or missed "
                               << shares.fartherOrMissed / own_base * 100.0 << " %, " << shares.excluded
                               << " excluded; solid: nearer " << shares.solidNearer / own_base * 100.0
                               << " %, farther or missed " << shares.solidFartherOrMissed / own_base * 100.0 << " %"
                               << LL_ENDL;
    }
    const F64 base = (F64)llmax(judged.checked > judged.excluded ? judged.checked - judged.excluded : 0U, 1U);
    const F64 nearer_raw = judged.nearer / base;
    const F64 farther_raw = judged.fartherOrMissed / base;
    // the limits judge the solid shares: mismatches that fill an area (geometry the picture lacks or does not show),
    // not the pixel-thin edges of alpha-cut faces that the render's jittered frames average away
    const F64 nearer = judged.solidNearer / base;
    const F64 farther = judged.solidFartherOrMissed / base;
    if (in_pieces)
    {
        LL_INFOS("LuminousRT") << "Depth check in pieces: " << pieces_checked << " of " << sPiece.count
                               << " pieces checked, judged over the whole ray core of " << judged.checked
                               << " pixels (the pieces' checks counted " << pieces_counted
                               << ", their overlaps in each piece that holds them): nearer " << nearer_raw * 100.0 << " %, farther or missed " << farther_raw * 100.0
                               << " %; solid: nearer " << nearer * 100.0 << " %, farther or missed " << farther * 100.0
                               << " %" << LL_ENDL;
    }
    if (sCapture)
    {
        bool found = false;
        const std::string changes = sCapture->geometryChanges(found);
        if (found)
        {
            LL_INFOS("LuminousRT") << "Depth check: " << changes << LL_ENDL;
        }
        else
        {
            LL_DEBUGS("LuminousRT") << "Depth check: " << changes << LL_ENDL;
        }
        if (first)
        {
            // The instances that hold most of the mismatches, once a render (in pieces, once a piece)
            auto culprit = [](U32 index, U32 pixels)
            {
                return index == NO_CULPRIT || pixels == 0 ? std::string("none")
                                                          : llformat("%u pixels on ", pixels) + sCapture->describeInstance(index);
            };
            LL_INFOS("LuminousRT") << "Depth check culprits: nearer: " << culprit(shares.nearerCulprit, shares.nearerCulpritPixels)
                                   << "; farther: " << culprit(shares.fartherCulprit, shares.fartherCulpritPixels) << LL_ENDL;
        }
    }
    if (testFailHere(4))
    {
        fail(Failure::Check, "a check failure forced for a test (LuminousRTTestFail 4)");
        return false;
    }
    if (sMode == Mode::Debug)
    {
        return true; // a debug view counts without deciding
    }
    // Any share over its limit gives the render up: the solid ones catch areas, the raw ones small shifts of all
    struct Limit { const char* share; F64 value; F32 limit; const char* found; bool nearer; };
    const Limit limits[] = {
        { "solid nearer", nearer, nearer_limit, "nearer than it is drawn", true },
        { "raw nearer", nearer_raw, nearer_raw_limit, "nearer than it is drawn", true },
        { "raw farther or missed", farther_raw, farther_raw_limit, "farther than it is drawn, or nothing", false },
        { "solid farther or missed", farther, farther_limit, "farther than it is drawn, or nothing", false } };
    for (const Limit& l : limits)
    {
        if (l.value > (F64)l.limit)
        {
            LL_INFOS("LuminousRT") << "Depth check: the " << l.share << " share " << l.value * 100.0 << " % is over its limit "
                                   << l.limit * 100.f << " %" << LL_ENDL;
            if (l.nearer && leaveOutNearer(shares, judged, nearer_limit, nearer_raw_limit))
            {
                return false;
            }
            fail(Failure::Check, llformat("the rays found %.3f %% of the picture %s (the %s share, over its %.3f %%)",
                                          l.value * 100.0, l.found, l.share, l.limit * 100.f) +
                                     (sObjectsLeftOut > 0 ? llformat(" with %u objects left out", sObjectsLeftOut)
                                                          : std::string()));
            return false;
        }
    }
    return true;
}

void frameDone(const FrameReport& report)
{
    // A render may draw a frame past the ones it counts (a debug view's last frame): it is named so
    LL_INFOS("LuminousRT") << "Traced frame " << sFrameIndex
                           << (sFrameIndex <= sFrames ? llformat(" of %u", sFrames) : llformat(", past the render's %u", sFrames))
                           << (sPieces > 0 && sPiece.count > 0 ? llformat(" (piece %u of %u)", sPiece.index + 1, sPiece.count)
                                                               : std::string())
                           << ": " << (report.traced ? "traced" : "untraced")
                            << ", " << report.rays << " rays in " << report.batches << " batches, " << report.gpuMs
                            << " ms on the GPU (longest batch " << report.maxBatchMs << " ms), " << report.wallMs << " ms" << LL_ENDL;
    static LLCachedControl<F32> cap(gSavedSettings, "LuminousRTTimeCap", 120.f);
    const F64 now = sClock.getElapsedTimeF64();
    // A whole frame's time (drawn and traced) from the end of the frame before; the trace's own time without one
    const F64 frame_s = sLastFrameAt >= 0.0 ? now - sLastFrameAt : report.wallMs / 1000.0;
    sLastFrameAt = now;
    // After the render's first traced frame (in pieces, the first piece's): the whole render's blocked time
    // projected over the frames left in every piece; over the cap, the roughness limit narrows once and the render
    // starts again traced, and over it again the render is untraced. LuminousRTTestFail 8 forces the first projection
    // over, once: the render narrows and runs on traced
    const bool forced = report.traced && testFailHere(8) && !sNarrowed;
    const bool first_piece = sPieces == 0 || sPiece.index == 0;
    if (report.traced && !sProjected && sFrames > 0 && first_piece && (forced || (!sCapLifted && cap > 0.f)))
    {
        sProjected = true;
        const U64 total = (U64)sFrames * llmax(sPieces, 1U);
        const U64 done = (sPieces > 0 ? (U64)sPiece.index * sFrames : 0) + llmin(sFrameIndex, sFrames);
        const F64 left = (F64)(total > done ? total - done : 0);
        const F64 projected = now + left * frame_s;
        if (forced || projected > (F64)cap)
        {
            const std::string over = forced
                ? std::string("a projection over the time cap forced for a test (LuminousRTTestFail 8)")
                : "it would hold the viewer about " + seconds(projected) + " seconds, over the " + seconds((F32)cap) +
                      " allowed on this grid";
            if (!narrow(over))
            {
                fail(Failure::TimeCap, over);
            }
        }
    }
}

void fail(Failure failure, const std::string& why)
{
    if (failure == Failure::TimedOut || (sTracer.notNull() && sTracer->lost()))
    {
        if (!sLost)
        {
            LL_WARNS("LuminousRT") << "Traced reflections are off until Luminous starts again" << LL_ENDL;
        }
        sLost = true;
    }
    if (sBegun && !sTracing && !sFailed && sBuildStop.empty())
    {
        // During the scene's build: prepare refuses the render with this reason
        sBuildStop = why.empty() ? std::string(failureName(failure)) : why;
    }
    if (sFailed || !sTracing)
    {
        return;
    }
    sFailed = true;
    sRedo = sInFrames;
    sRestartTraced = false;
    if (!sInFrames)
    {
        // no frame has begun: nothing of the tracer's or the capture's is in use; the memory is read again without
        // them and the render's line names no avatar left out of mirrors
        releaseScene();
        sLeftOut.clear();
    }
    const std::string text = why.empty() ? std::string(failureName(failure)) : why;
    sOutcome = std::string("given up (") + failureName(failure) + "): " + text +
               (sRedo ? (sPieces > 0 ? "; drawn again from its first piece, untraced" : "; drawn again untraced") : "");
    LL_WARNS("LuminousRT") << "Traced reflections given up for this render (" << failureName(failure) << "): " << text << LL_ENDL;
    setAvatarNote(std::string()); // no mirror holds an avatar now, nor leaves anything out
    setObjectNote(0);
    // The note in a user's words; the reason with its figures is the log's
    const char* plain = "an error stopped them";
    switch (failure)
    {
    case Failure::Check: plain = "part of the scene could not be matched"; break;
    case Failure::Memory: plain = "there was not enough memory"; break;
    case Failure::TimeCap:
    case Failure::Overran: plain = "they would have taken too long"; break;
    case Failure::TimedOut: plain = "the graphics processor stopped responding"; break;
    case Failure::Kernels: plain = "their programs were still loading"; break;
    case Failure::Test: plain = "a test setting asked for it"; break;
    case Failure::Build:
    case Failure::Exception: break;
    }
    say(skippedNote(plain) + (sLost ? " They stay off until Luminous starts again." : ""));
}

bool restartFromStart()
{
    if (sRedo)
    {
        sRedo = false;
        sRestartTraced = false;
        releaseScene();
        // The traced pass's render-sized targets and buffers go too: the untraced redraw holds only its own memory,
        // and the footprint it learns from no longer carries them
        LuminousRT::releaseTargets();
        sLeftOut.clear(); // drawn untraced: the render's line names no avatar left out of mirrors
        sInFrames = false;
        LL_INFOS("LuminousRT") << "The render is drawn again from its first frame" << (sPieces > 0 ? " in its first piece" : "")
                               << ", untraced" << LL_ENDL;
        return true;
    }
    if (sRestartTraced && tracing())
    {
        sRestartTraced = false;
        sFrameIndex = 0;
        sPieceChecks.clear(); // the pieces are checked again from the first
        LL_INFOS("LuminousRT") << "The render is drawn again from its first frame" << (sPieces > 0 ? " in its first piece" : "")
                               << ", traced"
                               << (sNarrowed ? llformat(" with the roughness limit narrowed to %.2f", sRoughLimit) : std::string())
                               << (sCapture && sCapture->leftOutCount() > 0
                                       ? llformat(" with %u objects left out by the depth check", sCapture->leftOutCount())
                                       : std::string())
                               << LL_ENDL;
        return true;
    }
    return false;
}

bool stopAsked()
{
    if (!sStop && tracing())
    {
        const std::string leaving_why = leaving();
        if (!leaving_why.empty())
        {
            stopFor(leaving_why);
        }
    }
    return sStop;
}

bool testFailHere(U32 which)
{
    if (testFail() != which)
    {
        return false;
    }
    static LLCachedControl<U32> piece(gSavedSettings, "LuminousRTTestFailPiece", 0);
    // in one piece, or with no piece named: wherever the failure is first reached
    return sPieces == 0 || sPiece.count == 0 || piece == 0 || piece == sPiece.index + 1;
}

bool testFootprintReached()
{
    if (!tracing() || testFail() != 7 || sFootprintTested || sTracedFrames + 1 < testFailAt())
    {
        return false;
    }
    sFootprintTested = true;
    LL_INFOS("LuminousRT") << "Test: the viewer's memory limit taken as reached before traced frame " << sTracedFrames + 1
                           << " of the render (LuminousRTTestFail 7)" << LL_ENDL;
    return true;
}

void endRender()
{
    // The avatars left out as the last frame had them
    if (sCapture)
    {
        sLeftOut = sCapture->leftOutAvatars();
    }
    const bool traced_to_end = sBegun && tracing() && !sStop;
    if (sBegun)
    {
        // One line per render: its outcome, the depth check's shares, the avatars it held and its time
        LL_INFOS("LuminousRT") << "Render ended: " << renderLine() << LL_ENDL;
    }
    if (traced_to_end)
    {
        setAvatarNote(avatarNote());
    }
    releaseScene();
    // The scene just let go, or an earlier one, leaves the device now unless a command buffer that used it is still
    // out (a time-out): then at the next render's wait
    if (sTracer.notNull())
    {
        sTracer->collect();
    }
    if (sPaused)
    {
        sPaused = false;
        unpause("the render");
    }
    putRearBack();
    putKeepAllBack();
    endLongWork();
    clearWideCull();
    sBoost = false;
    dropBoostTextures();
    sWaiting = false;
    sWaitFault.clear();
    sWaitPlain.clear();
    sBuildStop.clear();
    sRenderImage = false;
    resetHold();
    const bool begun = sBegun;
    sBegun = sFailed = sRedo = sStop = sInFrames = false;
    sNarrowed = sRestartTraced = sAvatarsLimited = sFootprintTested = false;
    sAvatarsKept = sAvatarsAll = 0;
    sReachShrunk = 0.f;
    sPieces = 0;
    sPiece = Piece{};
    sTracedFrames = 0;
    sPieceChecks.clear();
    sLeftOut.clear();
    sNote.clear();
    sAvatarNote.clear();
    sObjectNote.clear();
    sLeaveOutRounds = 0;
    sObjectsLeftOut = 0;
    sMode = Mode::Off;
    if (sPairStage == 1)
    {
        if (begun && sPairSecond)
        {
            sPairStage = 2;
            doOnIdleOneTime(sPairSecond);
        }
        else
        {
            finishPair();
        }
    }
    else if (sPairStage == 2 && (begun || sPairWaits >= 2))
    {
        finishPair();
    }
}

bool pairWanted()
{
    static LLCachedControl<bool> pair(gSavedSettings, "LuminousRTBoardPair", false);
    return pair && available(nullptr);
}

void beginPair(std::function<void()> second)
{
    sPairStage = 1;
    sPairWaits = 0;
    sPairSecond = std::move(second);
    // The pair holds the scene still from the untraced half through the traced half (LuminousRTPairPause)
    static LLCachedControl<bool> pair_pause(gSavedSettings, "LuminousRTPairPause", true);
    if (pair_pause && !LuminousPhotoMode::scenePaused())
    {
        gSavedSettings.setBOOL("LuminousScenePaused", true);
        sPairPaused = true;
    }
}

void cancelPair()
{
    if (sPairStage != 0)
    {
        LL_INFOS("LuminousRT") << "The untraced and traced pair stopped before it was rendered" << LL_ENDL;
        finishPair();
    }
}
}

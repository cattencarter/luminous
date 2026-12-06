/**
 * @file luminousoptimise.h
 * @brief Settings that fit the Mac, and the Optimise window.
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
#ifndef LUMINOUS_OPTIMISE_H
#define LUMINOUS_OPTIMISE_H

#include "llfloater.h"

#include <map>
#include <vector>

/**
 * At the very first start (no earlier run in the settings), setUpForThisMac()
 * chooses the live view's resolution (Standard, one pixel per point, unless
 * the display has more pixels than the chip draws well even so) and which
 * costly effects start live, from the number of graphics cores and the
 * display's pixels, and says in a message what it chose. Nothing else
 * changes for a Mac that has run Luminous before (checkStandardLiveScale,
 * checkLiveShadowMaps).
 *
 * The Optimise window measures, where the user stands, what each live effect
 * costs and what a lower preview resolution gives, and proposes the fewest
 * changes that reach LuminousOptimiseTargetFPS; nothing changes until Apply,
 * and Put back undoes it. On Metal with MetalFX upscaling off, where MetalFX
 * at Half would draw fewer pixels than the live view does, it measures
 * that first: where it reaches the aim it is proposed alone, where it helps
 * but does not the rest is measured with it on, and where it does not help
 * it is left out. Second Life's own settings far from what this Mac's level
 * gives them (draw distance, object detail, the avatars drawn in full, sun
 * shadows with transparent water and ambient occlusion) are listed too, not
 * measured, and changed only with the window's check box. It opens by itself
 * once a session when the live
 * view has stayed under LuminousOptimiseOfferFPS for a minute
 * (LuminousOptimiseOffer), and from the Settings tab.
 */
namespace LuminousOptimise
{
    /// Registers Luminous.SetUpForThisMac and starts the slow-view watch.
    void init();
    /// At start-up, after the window is made: on the very first start, the
    /// settings for this Mac, and a message saying what they are.
    void setUpForThisMac();
    /// Once, on a Mac that ran Luminous before (from setUpForThisMac): a Preview resolution the first start's set-up
    /// chose there becomes what the set-up chooses now, Standard unless the Mac needs fewer pixels; the user's own
    /// choice stays.
    void checkStandardLiveScale();
    /// Once, on a Mac that ran Luminous before (from setUpForThisMac): with the live view's full-size shadow maps the
    /// default, a base chip that never changed LuminousPhotoLowQualityLiveShadows keeps the smaller maps.
    void checkLiveShadowMaps();
    /// The Luminous settings that follow the Mac, as the set-up chooses them (the live view's resolution, the live
    /// shadow maps, and on a base chip volumetric light and projector beams in renders only), set again without a
    /// message and without Second Life's graphics settings: after the window's Reset all.
    void applyForThisMac();
    /// Measuring: llappviewer.cpp then leaves out the frame cap and the
    /// background yield, as for the benchmark.
    bool running();
    /// Second Life's graphics level the set-up picks for this Mac's chip and backend: also Second Life's recommended
    /// level on Apple's GPUs (LLFeatureManager::applyRecommendedSettings), and what Optimise compares with.
    U32 levelForThisMac();
}

class LuminousOptimiseFloater : public LLFloater
{
public:
    LuminousOptimiseFloater(const LLSD& key);
    bool postBuild() override;
    void onOpen(const LLSD& key) override;
    void onClose(bool app_quitting) override;

private:
    struct Setting
    {
        std::string name;
        LLSD value;           // the value the step measures with
        LLSD before;          // the value it puts back, read as the step begins
    };
    struct Step
    {
        std::string label;              // what the result line names
        std::vector<Setting> settings;  // what the step changes, none for the baseline
        F32 settle = 1.5f;              // seconds before counting frames
        F32 ms = 0.f;                   // the frame time measured
        F32 err = 0.f;                  // how far the frame time measured may be off, from how much it swung
        F32 spread = 0.f;               // how much the half-second frame times swung, as a share of their mean
        bool baseline = false;          // the view as the user has it, nothing changed (or MetalFX upscaling kept on)
        bool resolution = false;        // a lower preview resolution, not an effect
        bool metalfx = false;           // MetalFX upscaling switched on, weighed on its own
        bool scaler = false;            // counted only once MetalFX's scaler scales the frames
        bool unavailable = false;       // MetalFX upscaling did not scale here: not measured
        bool together = false;          // effects that each saved too little alone, kept for renders at once
    };
    struct Change
    {
        std::string label;
        std::vector<std::pair<std::string, LLSD>> settings;
        F32 fps_after = 0.f;
    };
    // What a step saved against the view as it stood then, and how much of that the swing leaves uncertain
    struct Saving
    {
        const Step* step;
        F32 then;   // the view as it is, at the step: interpolated between its measures before and after
        F32 ms;     // the frame time saved
        F32 noise;  // a saving counts only above this
    };

    void onMeasure();
    void onApply();
    void onPutBack();
    bool step();
    bool next();
    void beginStep();
    void endStep();
    void stop(const std::string& status);
    void finish();
    static Step baselineStep();
    std::vector<Step> laterSteps() const;
    void weighMetalFX();
    void putKeptBack();
    F32 baseMs(F32* lowest = nullptr, F32* highest = nullptr) const;
    std::vector<Saving> savings() const;
    bool addTogether();
    void propose();
    void showStatus(const std::string& text);
    bool cameraMoved() const;
    std::string compareWithMac(bool down, bool up);
    void updateApply();
    void keepPresetName();

    std::vector<Step> mSteps;
    size_t mStep = 0;
    size_t mFirst = 0;                  // the first step the proposal counts from: MetalFX kept on from there
    size_t mMetalFX = 0;                // the MetalFX upscaling step, if mMeasureMetalFX
    bool mMeasureMetalFX = false;       // MetalFX upscaling is measured first
    bool mMetalFXWeighed = false;
    bool mMetalFXKept = false;          // it helps: proposed, and the rest measured with it on
    size_t mLater = 0;                  // steps expected after MetalFX's, for the status line
    size_t mTogether = 0;               // the step that keeps the small effects for renders together, once added
    std::vector<Setting> mKept;         // MetalFX upscaling's settings while the rest is measured with it
    bool mCounting = false;
    U32 mFrames = 0;
    std::vector<F32> mChunks;           // the frame time of each half second counted
    U32 mChunkFrames = 0;
    F32 mChunkStart = 0.f;
    LLTimer mTimer;
    LLVector3 mCameraOrigin;
    LLVector3 mCameraAt;
    std::vector<Change> mChanges;
    std::vector<Change> mMacChanges;    // Second Life settings far from this Mac's, changed only with mac_check
    std::map<std::string, LLSD> mPutBack;
    std::string mPresetName;            // the graphics preset's name as the measure began
};

#endif // LUMINOUS_OPTIMISE_H

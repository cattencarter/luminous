/**
 * @file luminousquietfan.cpp
 * @brief Quiet fan: the live view holds its frame rate and lets the Mac rest a share of every frame.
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

#include "luminousquietfan.h"

#include "llagent.h"
#include "llcallbacklist.h"
#include "llfocusmgr.h"
#include "llnotificationsutil.h"
#include "llperfstats.h"
#include "llrhi.h"
#include "llstartup.h"
#include "llviewercontrol.h"
#include "llviewerdisplay.h"
#include "llviewerregion.h"
#include "llviewerwindow.h"
#include "llwindow.h"
#include "luminousbenchmark.h"
#include "luminousoptimise.h"
#include "luminousphotomode.h"

#include <map>
#include <set>
#include <vector>

namespace
{
    const F64 SAMPLE = 1.0;             // seconds of frames in one sample
    const U32 MEASURE_SAMPLES = 3;      // samples the frame rate is measured over
    const U32 SETTLE_SAMPLES = 2;       // samples left out after a change: targets and shaders are made again
    const U32 WINDOW_FIRST = 3;         // samples judged together while the steps are first found
    const U32 WINDOW = 5;               // and afterwards
    const F32 SHORT = 0.03f;            // the rest may be this much under the aim
    const F32 RETURN_MARGIN = 0.02f;    // a step is returned when the rest without what it gave is this much over
    const F32 RAISE_PAST = 0.05f;       // a lowered limit goes back up when the rest is this much over the aim
    const F32 PAST = 0.2f;              // with nothing held, a rest this much over the aim means a lighter place
    const U32 SHORT_WINDOWS = 2;        // windows in a row short of the rest before the next step
    const U32 PAST_WINDOWS = 6;         // windows in a row past it before a step is returned
    const U32 AGAIN_WINDOWS = 12;       // and, with nothing left to return, before the frame rate is measured again
    const F32 GAIN_LEAST = 0.02f;       // a step that gives less of the frame than this gave nothing
    const F64 ARRIVE_WAIT = 60.0;       // seconds after login or a teleport before the place is measured: it loads
    const F64 RETURN_WAIT = 60.0;       // seconds before a returned step that cost the rest is tried again; doubles
    const F64 RETURN_WAIT_MOST = 600.0;
    const F32 LIMIT_LEAST = 5.f;        // the frame limit is never lowered under this
    const U32 LEVELS = 6;

    enum class Phase { Off, Wait, Measure, Hold };

    struct Sample
    {
        F64 wall = 0.0;     // seconds
        F64 slept = 0.0;    // of them, the frame limit's sleep
        F64 busy = -1.0;    // of them, the GPU busy; under 0 when not known
        U32 frames = 0;
    };

    Phase sPhase = Phase::Off;
    F32 sLimit = 0.f;               // the frames per second held
    F32 sBase = 0.f;                // the frames per second measured
    U32 sLevel = 0;                 // the steps taken
    struct Step
    {
        U32 before = 0;     // the level before the step
        F32 gain = 0.f;     // the share of the frame the step gave when it was taken
    };
    std::vector<Step> sPath;        // the steps taken, to step back by
    std::set<std::string> sHeld;    // the settings holding an unsaved value of the function's
    std::set<std::string> sTheirs;  // settings the user changed while it was on: left alone until it is switched on again
    bool sApplying = false;
    bool sListening = false;

    // the frames since the last sample
    F64 sWork = 0.0;
    F64 sSlept = 0.0;
    F64 sLongest = 0.0;
    F64 sFrameAt = 0.0;             // the clock at the last frame's end
    U32 sFrames = 0;
    F64 sBusyAt = -1.0;
    U64 sLateAt = 0;

    std::vector<Sample> sWindow;
    U32 sSettle = 0;
    bool sFirst = true;             // the steps are still being found: short windows, no patience
    bool sTold = false;             // what the function holds has been said since it was switched on
    U32 sShortRuns = 0;
    U32 sPastRuns = 0;
    F32 sGainFrom = -1.f;           // what the view could run before the step just taken; under 0 when none was
    std::set<U32> sNoGain;          // steps that gave no rest where the frame rate was measured: not taken again there
    bool sReturned = false;         // the last change returned a step
    F64 sNoReturnUntil = 0.0;
    F64 sReturnWait = RETURN_WAIT;
    F64 sQuietUntil = 0.0;
    bool sTeleporting = false;
    std::string sNote;              // why the limit is under the frame rate measured, while it is
    F32 sAim = 0.f;
    F32 sUserLimit = -1.f;

    F32 aim()
    {
        static LLCachedControl<F32> rest(gSavedSettings, "LuminousQuietFanRest", 0.2f);
        return llclamp(rest(), 0.05f, 0.5f);
    }

    // The user's own frame limit; 0 when they have none.
    F32 userLimit()
    {
        static LLCachedControl<U32> max_fps(gSavedSettings, "FramePerSecondLimit");
        static LLCachedControl<bool> limited(gSavedSettings, "FSLimitFramerate");
        return limited() && max_fps() > 0 ? (F32)max_fps() : 0.f;
    }

    LLSD theirs(const std::string& name)
    {
        LLControlVariable* control = gSavedSettings.getControl(name);
        return control ? control->getSaveValue() : LLSD();
    }

    // A lower preview resolution acts only where the setting sizes the live view: photo mode on, no FXAA (it holds
    // full size) and no MetalFX temporal scaling (its range and history follow the setting).
    bool scaleActs()
    {
        return LuminousPhotoMode::isOn() && gSavedSettings.getU32("RenderFSAAType") != 1
            && LuminousPhotoMode::temporal() == LuminousPhotoMode::Temporal::Off;
    }

    void addScale(std::vector<std::pair<std::string, LLSD>>& settings, F32 factor)
    {
        if (!scaleActs())
        {
            return;
        }
        F32 base = (F32)theirs("LuminousPhotoLiveScale").asReal();
        if (base <= 0.f)
        {
            base = gViewerWindow && gViewerWindow->getWindow()
                ? 1.f / llmax(gViewerWindow->getWindow()->getSystemUISize(), 1.f) : 1.f;
        }
        base = llclamp(base, 0.25f, 1.f);
        const F32 scale = llmax(base * factor, 0.25f);
        if (scale < base - 0.01f)
        {
            settings.push_back({ "LuminousPhotoLiveScale", LLSD((F64)scale) });
        }
    }

    void addTrue(std::vector<std::pair<std::string, LLSD>>& settings, const char* name, const char* needs = nullptr)
    {
        if (!theirs(name).asBoolean() && (!needs || gSavedSettings.getBOOL(needs)))
        {
            settings.push_back({ name, LLSD(true) });
        }
    }

    // What a step changes, from the user's own settings; empty when it would change nothing here. The steps go from
    // what shows least to what shows most.
    std::vector<std::pair<std::string, LLSD>> levelSettings(U32 level)
    {
        std::vector<std::pair<std::string, LLSD>> settings;
        switch (level)
        {
        case 1:
            addTrue(settings, "LuminousPhotoLowQualityLiveShadows");
            addTrue(settings, "LuminousPhotoLowQualityLiveAO");
            addTrue(settings, "LuminousPhotoLowQualityLiveBeams");
            addTrue(settings, "LuminousPhotoLowQualityLiveVolumetric");
            break;
        case 2:
            addScale(settings, 0.87f); // three quarters of the pixels
            break;
        case 3:
            addScale(settings, 0.75f); // over half of them
            break;
        case 4:
            addTrue(settings, "LuminousPhotoVolumetricLightRenderOnly", "LuminousPhotoVolumetricLight");
            addTrue(settings, "LuminousPhotoProjectorBeamsRenderOnly", "LuminousPhotoProjectorBeams");
            break;
        case 5:
            addTrue(settings, "LuminousPhotoAORenderOnly", "LuminousPhotoAO");
            addTrue(settings, "LuminousPhotoSoftShadowsRenderOnly", "LuminousPhotoSoftShadows");
            addTrue(settings, "LuminousPhotoContactShadowsRenderOnly", "LuminousPhotoContactShadows");
            addTrue(settings, "LuminousPhotoSunShaftsRenderOnly", "LuminousPhotoSunShafts");
            addTrue(settings, "LuminousPhotoDepthOfFieldRenderOnly", "RenderDepthOfField");
            break;
        case 6:
            addScale(settings, 0.65f); // two fifths of the pixels
            break;
        default:
            break;
        }
        settings.erase(std::remove_if(settings.begin(), settings.end(),
                                      [](const std::pair<std::string, LLSD>& s) { return sTheirs.count(s.first) > 0; }),
                       settings.end());
        return settings;
    }

    // The next step after `level` that changes something here; 0 when none is left.
    U32 nextLevel(U32 level)
    {
        for (U32 next = level + 1; next <= LEVELS; ++next)
        {
            if (!sNoGain.count(next) && !levelSettings(next).empty())
            {
                return next;
            }
        }
        return 0;
    }

    const char* const LEVER_SETTINGS[] =
    {
        "LuminousPhotoLowQualityLiveShadows", "LuminousPhotoLowQualityLiveAO", "LuminousPhotoLowQualityLiveBeams",
        "LuminousPhotoLowQualityLiveVolumetric", "LuminousPhotoLiveScale", "LuminousPhotoVolumetricLightRenderOnly",
        "LuminousPhotoProjectorBeamsRenderOnly", "LuminousPhotoAORenderOnly", "LuminousPhotoSoftShadowsRenderOnly",
        "LuminousPhotoContactShadowsRenderOnly", "LuminousPhotoSunShaftsRenderOnly",
        "LuminousPhotoDepthOfFieldRenderOnly",
    };

    // A setting the function holds, changed by anyone else, is the user's from then on.
    void listen()
    {
        if (sListening)
        {
            return;
        }
        sListening = true;
        for (const char* name : LEVER_SETTINGS)
        {
            LLControlVariable* control = gSavedSettings.getControl(name);
            if (!control)
            {
                continue;
            }
            const std::string setting(name);
            control->getSignal()->connect([setting](LLControlVariable*, const LLSD&, const LLSD&)
            {
                if (!sApplying && sHeld.erase(setting) > 0)
                {
                    sTheirs.insert(setting);
                }
            });
        }
    }

    // Holds the steps up to `level` as unsaved values and returns every other held setting to the user's own.
    void setLevel(U32 level)
    {
        std::map<std::string, LLSD> want;
        for (U32 l = 1; l <= level; ++l)
        {
            for (const auto& setting : levelSettings(l))
            {
                want[setting.first] = setting.second;
            }
        }
        sApplying = true;
        {
            LuminousPhotoMode::HoldSettingTips quiet;
            const std::set<std::string> held = sHeld;
            for (const std::string& name : held)
            {
                if (!want.count(name))
                {
                    if (LLControlVariable* control = gSavedSettings.getControl(name))
                    {
                        control->setValue(control->getSaveValue(), true);
                    }
                    sHeld.erase(name);
                }
            }
            for (const auto& setting : want)
            {
                if (LLControlVariable* control = gSavedSettings.getControl(setting.first))
                {
                    control->setValue(setting.second, false);
                    sHeld.insert(setting.first);
                }
            }
        }
        sApplying = false;
        sLevel = level;
        sSettle = SETTLE_SAMPLES;
        sWindow.clear();
    }

    void stepDown(U32 next)
    {
        sPath.push_back({ sLevel, 0.f });
        setLevel(next);
    }

    void stepBack()
    {
        const U32 before = sPath.empty() ? 0 : sPath.back().before;
        if (!sPath.empty())
        {
            sPath.pop_back();
        }
        setLevel(before);
    }

    void clearJudging()
    {
        sWindow.clear();
        sShortRuns = 0;
        sPastRuns = 0;
        sGainFrom = -1.f;
        sReturned = false;
    }

    // The steps returned and no limit held: the view as the user has it.
    void release()
    {
        if (sLevel > 0 || !sHeld.empty())
        {
            setLevel(0);
        }
        sPath.clear();
        sLimit = 0.f;
        sNote.clear();
        clearJudging();
    }

    void measure()
    {
        release();
        sNoGain.clear();
        sPhase = Phase::Measure;
        sSettle = SETTLE_SAMPLES;
        sFirst = true;
        sNoReturnUntil = 0.0;
        sReturnWait = RETURN_WAIT;
    }

    void tell(const std::string& text)
    {
        LL_INFOS("LuminousQuietFan") << text << LL_ENDL;
        LLNotificationsUtil::add("SystemMessageTip", LLSD().with("MESSAGE", text));
    }

    // The frames since the last sample as one, and the count begun again.
    Sample take()
    {
        Sample sample;
        sample.wall = sWork + sSlept;
        sample.slept = sSlept;
        sample.frames = sFrames;
        F64 busy = 0.0;
        U64 late = 0;
        LL::RHI::Device* device = LL::RHI::viewerDevice();
        if (device && device->gpuBusyTotal(busy, late))
        {
            // A late report leaves the total short: that sample's share is not known.
            if (sBusyAt >= 0.0 && late == sLateAt && busy >= sBusyAt)
            {
                sample.busy = busy - sBusyAt;
            }
            sBusyAt = busy;
            sLateAt = late;
        }
        sWork = 0.0;
        sSlept = 0.0;
        sFrames = 0;
        sLongest = 0.0;
        return sample;
    }

    // The steps are found: said once after the function is switched on.
    void found()
    {
        sFirst = false;
        if (sTold)
        {
            return;
        }
        sTold = true;
        tell(llformat("Quiet fan: holding %.0f frames a second, with %s.", sLimit,
                      sHeld.empty() ? "the live view as you set it: the Mac already rests here"
                                    : "a slightly cheaper live view"));
    }

    void lowerLimit(F32 capable, bool heavy)
    {
        const F32 lower = llmax(capable * (1.f - aim()), LIMIT_LEAST);
        if (lower >= sLimit * 0.99f)
        {
            return;
        }
        const bool first = sNote.empty();
        sLimit = lower;
        sNote = heavy ? "no cheaper live view is left here" : "a cheaper live view would not give the rest here";
        sSettle = SETTLE_SAMPLES;
        sWindow.clear();
        if (first)
        {
            sTold = true;
            tell(llformat("Quiet fan: the frame limit is now %.0f, under the %.0f measured: %s.", sLimit, sBase,
                          sNote.c_str()));
        }
    }

    void judge(F32 rest, F32 fps, F32 busy)
    {
        const F64 now = LLTimer::getTotalSeconds();
        const F32 want = aim();
        static LLCachedControl<bool> log(gSavedSettings, "LuminousQuietFanLog", false);
        if (log())
        {
            LL_INFOS("LuminousQuietFan") << "window: " << fps << " fps, limit " << sLimit << " of " << sBase
                << " measured, rest " << rest << " (aim " << want << "), GPU busy " << busy << ", step " << sLevel
                << LL_ENDL;
        }
        // The frames per second the view could run here with no rest at all.
        const F32 capable = fps / llmax(1.f - rest, 0.05f);
        if (sGainFrom >= 0.f)
        {
            // What the step gave, as a share of the frame: counted from what the view could run before and after,
            // so a step counts also where the view is still too heavy to rest at all.
            const F32 gain = 1.f - sGainFrom / llmax(capable, 1.f);
            sGainFrom = -1.f;
            if (gain < GAIN_LEAST)
            {
                // The step gave no rest here: the view gets it back at once. A lower preview resolution that gives
                // none is not tried at its other sizes either.
                const bool scale = sLevel == 2 || sLevel == 3 || sLevel == 6;
                LL_INFOS("LuminousQuietFan") << "step " << sLevel << " gave no rest (" << rest << "): returned"
                                             << LL_ENDL;
                if (scale)
                {
                    sNoGain.insert({ 2, 3, 6 });
                }
                sNoGain.insert(sLevel);
                stepBack();
                return;
            }
            if (!sPath.empty())
            {
                sPath.back().gain = gain;
            }
        }

        if (rest < want - SHORT)
        {
            sPastRuns = 0;
            const bool returned = sReturned;
            sReturned = false;
            if (returned)
            {
                // The step just returned cost the rest: it is taken again at once, and the next try waits longer.
                sNoReturnUntil = now + sReturnWait;
                sReturnWait = llmin(sReturnWait * 2.0, RETURN_WAIT_MOST);
            }
            else if (++sShortRuns < (sFirst ? 1U : SHORT_WINDOWS))
            {
                return;
            }
            sShortRuns = 0;
            // The GPU has its rest already: the main thread is the busier one, and cheaper frames do not help it.
            const bool gpu_rests = busy >= 0.f && 1.f - busy >= want - SHORT;
            const U32 next = nextLevel(sLevel);
            if (!gpu_rests && next)
            {
                sGainFrom = capable;
                stepDown(next);
                LL_INFOS("LuminousQuietFan") << "rest " << rest << " under " << want << ": step " << next << LL_ENDL;
                return;
            }
            lowerLimit(capable, !gpu_rests);
            found();
            return;
        }

        sShortRuns = 0;
        sReturned = false;
        // More rest than aimed at. A lowered limit goes back up first; then the last step is returned, once the rest
        // without what that step gave still reaches the aim; with nothing held, a rest far over the aim means the
        // place is lighter than when it was measured.
        const bool limit_low = sLimit < sBase * 0.99f;
        const bool raise = limit_low && rest > want + RAISE_PAST;
        const bool give_back = !limit_low && sLevel > 0 && !sPath.empty()
            && 1.f - (1.f - rest) / llmax(1.f - sPath.back().gain, 0.05f) >= want + RETURN_MARGIN;
        const bool lighter = !limit_low && sLevel == 0 && rest > want + PAST;
        found();
        if (!raise && !give_back && !lighter)
        {
            sPastRuns = 0;
            return;
        }
        if (++sPastRuns < PAST_WINDOWS)
        {
            return;
        }
        if (raise)
        {
            sLimit = llmin(sBase, llmax(capable * (1.f - want), sLimit));
            if (sLimit >= sBase * 0.99f)
            {
                sLimit = sBase;
                sNote.clear();
            }
            sPastRuns = 0;
            sSettle = SETTLE_SAMPLES;
            sWindow.clear();
            LL_INFOS("LuminousQuietFan") << "rest " << rest << " past " << want << ": limit " << sLimit << LL_ENDL;
            return;
        }
        if (give_back)
        {
            if (now >= sNoReturnUntil)
            {
                stepBack();
                sReturned = true;
                sPastRuns = 0;
                LL_INFOS("LuminousQuietFan") << "rest " << rest << " past " << want << ": back to step " << sLevel
                                             << LL_ENDL;
            }
            return;
        }
        const F32 user = userLimit();
        if (sPastRuns >= AGAIN_WINDOWS && (user <= 0.f || sBase < user * 0.99f))
        {
            LL_INFOS("LuminousQuietFan") << "rest " << rest << " with nothing held: measuring again" << LL_ENDL;
            measure();
        }
    }

    bool watch()
    {
        static LLCachedControl<bool> on(gSavedSettings, "LuminousQuietFan", false);
        static bool in_world = false;
        if (!in_world && LLStartUp::getStartupState() == STATE_STARTED)
        {
            in_world = true;
            sQuietUntil = LLTimer::getTotalSeconds() + ARRIVE_WAIT;
        }
        if (!on())
        {
            if (sPhase != Phase::Off)
            {
                release();
                sTheirs.clear();
                sPhase = Phase::Off;
                LL_INFOS("LuminousQuietFan") << "off: the live view is as set" << LL_ENDL;
            }
            return false;
        }
        const F64 now = LLTimer::getTotalSeconds();
        if (sPhase == Phase::Off)
        {
            listen();
            sPhase = Phase::Wait;
            sTold = false;
            sAim = aim();
            sUserLimit = userLimit();
            sWork = sSlept = sLongest = sFrameAt = 0.0;
            sFrames = 0;
            sBusyAt = -1.0;
            LL_INFOS("LuminousQuietFan") << "on: rest aimed at " << sAim << LL_ENDL;
        }
        if (sWork + sSlept < SAMPLE)
        {
            return false;
        }
        const F64 longest = sLongest;
        const Sample sample = take();

        // Stands down while something else measures or tunes the view.
        if (LuminousOptimise::running() || LuminousBenchmark::running() || LLPerfStats::tunables.userAutoTuneEnabled)
        {
            // Auto tune changes the same settings, towards more frames.
            if (sPhase != Phase::Wait)
            {
                release();
                sPhase = Phase::Wait;
            }
            return false;
        }

        // A teleport: the new place is measured once it has had time to load.
        const bool teleporting = gAgent.getTeleportState() != LLAgent::TELEPORT_NONE || gTeleportDisplay;
        if (teleporting || sTeleporting)
        {
            sTeleporting = teleporting;
            sQuietUntil = now + ARRIVE_WAIT;
            if (sPhase != Phase::Wait)
            {
                release();
                sPhase = Phase::Wait;
            }
            return false;
        }

        // A background window is held by the background yield, not by the frame limit: not the live view's pace.
        static LLCachedControl<S32> yield_time(gSavedSettings, "BackgroundYieldTime", 40);
        const bool counted = LLStartUp::getStartupState() == STATE_STARTED && gAgent.getRegion() && now > sQuietUntil
            && gViewerWindow && !gViewerWindow->getWindow()->getMinimized()
            && (gFocusMgr.getAppHasFocus() || yield_time() <= 0)
            && longest < 1.0 && sample.frames > 0; // a render or a load stalls the frame
        if (!counted)
        {
            return false;
        }

        if (sAim != aim())
        {
            sAim = aim();
            sFirst = true;
            clearJudging();
        }
        if (sUserLimit != userLimit())
        {
            sUserLimit = userLimit();
            measure();
            return false;
        }

        if (sPhase == Phase::Wait)
        {
            measure();
            return false;
        }
        if (sSettle > 0)
        {
            --sSettle;
            return false;
        }
        sWindow.push_back(sample);
        const size_t size = sPhase == Phase::Measure ? MEASURE_SAMPLES : (sFirst ? WINDOW_FIRST : WINDOW);
        if (sWindow.size() < size)
        {
            return false;
        }
        F64 wall = 0.0;
        F64 slept = 0.0;
        F64 busy = 0.0;
        F64 busy_wall = 0.0;
        U32 frames = 0;
        for (const Sample& s : sWindow)
        {
            wall += s.wall;
            slept += s.slept;
            frames += s.frames;
            if (s.busy >= 0.0)
            {
                busy += s.busy;
                busy_wall += s.wall;
            }
        }
        sWindow.clear();
        const F32 fps = (F32)(frames / wall);
        const F32 busy_share = busy_wall > 0.0 ? (F32)llmin(busy / busy_wall, 1.0) : -1.f;
        // The main thread sleeps while the GPU still draws the frame it was sent, so each has its own idle share:
        // the rest is the smaller of the two, what the busier one gets.
        const F32 sleep_share = (F32)(slept / wall);
        const F32 rest = busy_share >= 0.f ? llmin(sleep_share, 1.f - busy_share) : sleep_share;

        if (sPhase == Phase::Measure)
        {
            const F32 user = userLimit();
            sBase = user > 0.f ? llmin(fps, user) : fps;
            sLimit = llmax(sBase, 1.f);
            sPhase = Phase::Hold;
            LL_INFOS("LuminousQuietFan") << "measured " << fps << " fps, rest " << rest << ", GPU busy " << busy_share
                                         << ": holding " << sLimit << LL_ENDL;
            return false;
        }
        judge(rest, fps, busy_share);
        return false;
    }
}

namespace LuminousQuietFan
{
    void init()
    {
        doOnIdleRepeating([]() { return watch(); });
    }

    F32 frameLimit()
    {
        return sPhase == Phase::Hold ? sLimit : 0.f;
    }

    void frameEnded(F64 slept)
    {
        if (sPhase == Phase::Off)
        {
            return;
        }
        const F64 now = LLTimer::getTotalSeconds();
        if (sFrameAt > 0.0)
        {
            const F64 whole = now - sFrameAt;
            sWork += llmax(whole - slept, 0.0);
            sSlept += llmin(slept, whole);
            sLongest = llmax(sLongest, whole);
            ++sFrames;
        }
        sFrameAt = now;
    }
}

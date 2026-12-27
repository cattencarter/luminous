/**
 * @file luminousquietfan.h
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
#ifndef LUMINOUS_QUIET_FAN_H
#define LUMINOUS_QUIET_FAN_H

#include "stdtypes.h"

/**
 * While LuminousQuietFan is on, the live view is measured where the user stands: its frames per second, the share
 * of each frame the main loop's frame limit sleeps, and the share of the time the GPU is busy. The frame rate
 * measured is then held as the frame limit, and the live view is made cheaper one step at a time (the live effects
 * at low quality, a lower preview resolution, the costly effects kept for renders) until both the GPU and the main
 * thread are idle LuminousQuietFanRest of the time: the same frames per second as measured, with a rest in every
 * frame. A step that gives no rest where it is tried is returned at once.
 *
 * The steps are held as unsaved values of the settings they change: the settings file keeps the user's own, a
 * step back or switching the function off returns to them, and a setting the user changes while it is on is theirs
 * from then on. Renders never see the steps: they draw every effect at full quality and size as always.
 *
 * Where cheaper frames do not give the rest (the GPU is already idle that share and the main thread is the busy
 * one, or no step is left), the frame limit is lowered instead until it does, and a message says so. Where the
 * rest has grown well past the aim for a while, the limit goes back up and then the steps are returned one at a
 * time; with nothing left to return, or in a new region, the frame rate is measured again.
 */
namespace LuminousQuietFan
{
    /// Registers the settings' listeners and the once-a-second watch.
    void init();
    /// The frames per second the main loop holds for the function this frame; 0 while it holds none (off,
    /// measuring, or standing down).
    F32 frameLimit();
    /// From the main loop at the end of every frame, after the frame limit's sleep: the seconds it slept. The
    /// frame's whole time is taken from the clock, call to call, so the waits for the GPU outside the main loop's
    /// own function count as work.
    void frameEnded(F64 slept);
}

#endif // LUMINOUS_QUIET_FAN_H

/**
 * @file llmetalcrashmarker.h
 * @brief The record of a crash in Metal's code, for the next start
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2026, Viewer Lab contributors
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

#ifndef LL_LLMETALCRASHMARKER_H
#define LL_LLMETALCRASHMARKER_H

#include <string>

// [Viewer Lab] A crash in Metal's code makes the next start a safe start (llappviewer.cpp, choose_render_backend);
// a crash anywhere else does not. Metal's code: the images of Metal, MetalFX, Metal's validation (MetalTools), IOGPU
// and the GPU driver (AGXMetal...). A crash is in Metal's code when, reading the crashed thread's stack from the fault
// outwards, a frame of Metal's code comes before any frame of the viewer's own executable; so a fault in the viewer's
// own code is none, even inside a handler that Metal calls.

/// From this call on, the process's first fatal signal (SIGABRT, SIGBUS, SIGFPE, SIGILL, SIGSEGV, SIGTRAP), when it
/// is in Metal's code, writes one line to the file at path: "signal N in IMAGE". The signal then goes on to the
/// system as before. A second fatal signal, on this or another thread, is not looked at. With exit_after (a test
/// run's injected fault) the process ends there instead, with status 71 when the line was written and 70 when not,
/// so no crash report is made, and the file at path + ".test" says what the look found. Called once, on the main
/// thread.
void metal_crash_marker_watch(const std::string& path, bool exit_after);

/// The line a crash left in the file at path; empty when there is no file.
std::string metal_crash_marker_read(const std::string& path);
/// The file at path is removed, when there is one.
void metal_crash_marker_remove(const std::string& path);

#endif // LL_LLMETALCRASHMARKER_H

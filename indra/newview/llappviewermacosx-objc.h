/**
 * @file llappviewermacosx.h
 * @brief The LLAppViewerMacOSX class declaration
 *
 * $LicenseInfo:firstyear=2007&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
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

#ifndef LL_LLAPPVIEWERMACOSX_OBJC_H
#define LL_LLAPPVIEWERMACOSX_OBJC_H

#include <string>
#include <vector>

void force_ns_sxeption();

// <Luminous> For sharing a picture through another app or a web page.
// The user's Pictures folder.
std::string luminousPicturesFolder();
// Opens a Finder window with the file selected.
void luminousRevealInFinder(const std::string& path);
// Puts a JPEG or PNG file's picture on the clipboard: the file's own bytes,
// and for a JPEG a PNG made from them when an app pastes it (web browsers
// read that). False if the file cannot be read.
bool luminousCopyPictureFileToClipboard(const std::string& path);
// </Luminous>

// <Luminous> Work the user waits for while it holds the app for minutes. From begin to end macOS neither lets the
// Mac sleep idle nor naps the app; the display may still sleep. The reason is the text macOS's own tools show for
// it. One at a time: a begin before the end of another does nothing. Main thread.
void luminous_begin_long_work(const char* reason);
void luminous_end_long_work();
// </Luminous>

#endif // LL_LLAPPVIEWERMACOSX_OBJC_H

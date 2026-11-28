/**
 * @file luminousbugreport.h
 * @brief Report a Bug: a report sent to Needful, with the viewer's logs and a picture.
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
#ifndef LUMINOUS_BUG_REPORT_H
#define LUMINOUS_BUG_REPORT_H

#include "llfloater.h"

/// Help > Report a Bug. What went wrong, in the user's words, with the
/// viewer log (ticked as it opens: bugs are hard to find without it), the
/// last session's log (ticked when that session crashed) and a picture of
/// the user's choosing, sent to Needful's bug report API
/// (LuminousBugReportURL) in one request when Send is clicked -- the
/// viewer's only call to it. The key comes from outside the repository at
/// build time (luminousbugreportkey.h.in).
class LuminousBugReportFloater : public LLFloater
{
public:
    LuminousBugReportFloater(const LLSD& key);
    bool postBuild() override;
    void onOpen(const LLSD& key) override;

    /// The outcome of a send. Received: the window closes, its text cleared,
    /// and the server's thanks show -- with the report's own page to follow
    /// it (follow_url, until follow_expires) when the server gave one, else
    /// as a tip. Not: what went wrong shows in the window, the text kept.
    void sent(bool success, const std::string& message, const std::string& follow_url = LLStringUtil::null,
              const std::string& follow_expires = LLStringUtil::null);

private:
    void onChoosePicture();
    void onSend();
    void showStatus(const std::string& text);

    std::string mPicturePath;
    bool mSending = false;
    bool mSendingWithName = false; // the avatar's name went with the report being sent
};

/// <Luminous> The settings whose value is not their default, written to the
/// log (tag LuminousSettings), so the log that goes with a bug report tells
/// them: at startup (the global ones), after the login (the account's) and as
/// a report is sent (both). Numbers, ticks, colours, sizes and directions
/// with their values; a text, a list or a place in the world by its name
/// only, since it can hold names, folders or places (a few texts that cannot
/// -- the language and the skin -- with their values).
void luminous_log_changed_settings(const std::string& when, bool global, bool per_account);

#endif // LUMINOUS_BUG_REPORT_H

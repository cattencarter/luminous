/**
 * @file luminoussettingsimport.h
 * @brief Imports the non-graphical settings of Firestorm or the Second Life viewer.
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
#ifndef LUMINOUS_SETTINGS_IMPORT_H
#define LUMINOUS_SETTINGS_IMPORT_H

#include "llsd.h"

#include <string>
#include <vector>

/// Imports the non-graphical settings of another viewer on this Mac:
/// Firestorm (~/Library/Application Support/Firestorm, shared by its Second
/// Life and OpenSim builds) or Linden's Second Life viewer
/// (~/Library/Application Support/SecondLife), or the folder in the debug
/// setting LuminousImportSourceDir. A folder counts when it holds
/// user_settings/settings.xml. The source is only read, never written.
///
/// Settings Luminous also has are taken as they are, except graphics (the
/// Graphics tab, its advanced window and the Luminous window; Render*,
/// environment, water and sky names; Phototools, performance and environment
/// windows unless the setting is also on another Preferences tab), window and
/// machine settings (sizes and places, cache, crash and debug, and what
/// Firestorm keeps out of its backups), grid, login, update and URL settings,
/// skin, theme and font, the settings whose defaults Luminous changed, settings
/// of another type than Luminous's, and folders that are missing or lie inside
/// the source viewer's own folder. The account settings come only for the
/// avatar logged in. Nothing is written before the caller has backed up the
/// current settings; the viewer must then quit without saving its settings, as
/// a restore does.
namespace LuminousSettingsImport
{
    struct Source
    {
        std::string viewer; ///< "Firestorm", "Second Life", or the folder's name
        std::string dir;    ///< the folder that holds user_settings
    };

    /// The folders to import from, Firestorm first.
    std::vector<Source> findSources();

    struct Plan
    {
        Source source;
        LLSD global;                            ///< name -> value for gSavedSettings
        LLSD warnings;                          ///< name -> value for gWarningSettings
        LLSD account;                           ///< name -> value for gSavedPerAccountSettings
        std::vector<std::string> global_files;  ///< paths under user_settings, folders' files included
        std::vector<std::string> account_files; ///< file names in the account folder
        bool logged_in = false;
        std::string account_name;               ///< the account folder's name, when logged in
        bool account_found = false;             ///< the source has a folder for that account
        bool asks_for_folder = false;           ///< an imported folder is in Documents, Desktop or Downloads
        S32 skipped = 0;                        ///< settings left out
        std::string error;                      ///< why nothing can be imported, when set
    };

    /// Reads the source and decides what to import; writes nothing.
    Plan makePlan(const Source& source);

    /// The text of the confirmation for a plan.
    LLSD confirmArgs(const Plan& plan);

    /// A path as the notices show it: the home folder as ~.
    std::string displayPath(const std::string& path);

    /// Writes the plan into Luminous's settings files and folders. The current
    /// settings must have been backed up first; afterwards the viewer must
    /// quit without saving its settings. Returns false with a reason when
    /// the settings file could not be written.
    bool apply(const Plan& plan, std::string& error);
}

#endif // LUMINOUS_SETTINGS_IMPORT_H

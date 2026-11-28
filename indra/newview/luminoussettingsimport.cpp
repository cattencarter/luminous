/**
 * @file luminoussettingsimport.cpp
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

#include "llviewerprecompiledheaders.h"

#include "luminoussettingsimport.h"

#include "exogroupmutelist.h"
#include "llagentui.h"
#include "llappviewer.h"
#include "llcontrol.h"
#include "lldir.h"
#include "llfile.h"
#include "llfloaterreg.h"
#include "llpanelmaininventory.h"
#include "llsdserialize.h"
#include "lltoolbarview.h"
#include "lltrans.h"
#include "lluictrlfactory.h"
#include "llviewercontrol.h"
#include "llviewernetwork.h"
#include "llvoiceclient.h"
#include "llxmlnode.h"

#include <map>
#include <set>

namespace
{
    // Files under user_settings copied as they are.
    const char* const GLOBAL_FILES[] = { "autoreplace.xml", "key_bindings.xml", "omnifilter.xml" };
    // A file under user_settings whose entries are added to Luminous's own.
    const char* const MERGED_GRIDS = "grids.user.xml";
    // Folders under user_settings whose files are copied.
    const char* const GLOBAL_FOLDERS[] = { "beams", "beamsColors", "dictionaries", "presets/camera" };
    // Files in the account folder copied as they are.
    const char* const ACCOUNT_FILES[] = { "asset_blacklist.xml", "filters.xml", "media_autoplay.xml", "medialist.xml",
                                          "muted_groups.xml", "region_group_titles.xml", "settings_friends_groups.xml",
                                          "toolbars.xml", "tracked_regions.json", "url_history.xml",
                                          "volume_settings.xml" };

    // Settings shared with Firestorm whose defaults Luminous changed.
    const std::set<std::string> CHANGED_DEFAULTS = {
        "AutoQueryGridStatusURL", "BackgroundYieldTime", "FSGridBuilderURL", "FSOpenSimAlwaysForceShowGrid",
        "FSTurnAvatarToSelectedObject", "GridListDownload", "GridListDownloadURL", "HelpURLFormat", "HowToHelpURL",
        "RenderCASSharpness", "RenderHiDPI", "ReportBugURL", "SkinCurrent" };

    // Machine, session and test state: the session settings files choose Firestorm's modes.
    const std::set<std::string> MACHINE_NAMES = {
        "CameraPosOnLogout", "CoroutineStackSize", "FSDestroyGLTexturesImmediately", "FSDestroyGLTexturesThreshold",
        "FSLastOpenIMs", "ForceAddressSize", "LastUIFeatureVersion", "MaxHeapSize64", "NumSessions", "PoolSizeAIS",
        "PoolSizeAssetStorage", "PoolSizeUpload", "ProbeHardwareOnStartup", "QAMode", "SessionSettingsFile",
        "SettingsBackupPath", "ShowConsoleWindow", "TextureFetchConcurrency", "ThreadPoolSizes", "UserLogFile",
        "UserSessionSettingsFile", "VersionChannelName", "VivoxLogDirectory" };

    const std::set<std::string> LOGIN_NAMES = {
        "AutoQueryGridStatus", "ForceShowGrid", "FSDisableLoginScreens", "FSNoVersionPopup", "FSRememberUsername",
        "FSUseLegacyLoginPanel", "GridStatusRSS", "GridStatusUpdateDelay", "LumenUseStockLoginPage",
        "RememberPassword", "RememberUser", "ShowBetaGrids", "ShowStartLocation", "TestGridStatusRSSFromFile",
        "UserLoginInfo", "UserLoginInfoCmdLine" };

    const std::set<std::string> SKIN_NAMES = {
        "FontScreenDPI", "FSFontSettingsFile", "FSSkinCurrentReadableName", "FSSkinCurrentThemeReadableName",
        "SkinCurrent", "SkinCurrentTheme" };

    const char* const GRAPHICS_PREFIXES[] = { "360Capture", "FSRender", "Luminous", "Metal", "Octree", "Render", "Sky",
                                              "Water", "WindLight", "WL" };
    const char* const GRAPHICS_PARTS[] = { "DoF", "EEP", "Environment" };
    const std::set<std::string> GRAPHICS_NAMES = {
        "AnimateTextures", "FSRepeatedEnvTogglesShared", "GraphicsBackend", "IgnoreFOVZoomForLODs",
        "PresetGraphicActive", "TextureLoadFullRes" };

    // Windows whose settings are graphics.
    const char* const CORE_GRAPHICS_XUI[] = { "panel_preferences_graphics1.xml", "floater_preferences_graphics_advanced.xml",
                                              "floater_luminous.xml", "floater_luminous_optimise.xml",
                                              "floater_luminous_picture.xml", "floater_luminous_render.xml" };
    // Windows whose settings are graphics unless another Preferences tab shows them too.
    const char* const OTHER_GRAPHICS_XUI[] = { "floater_adjust_environment.xml", "floater_fixedenvironment.xml",
                                               "floater_fs_fixedenvironment.xml", "floater_fs_performance.xml",
                                               "floater_my_environments.xml", "floater_performance.xml",
                                               "floater_phototools.xml", "panel_region_environment.xml" };
    const char* const SKIN_XUI = "panel_preferences_skins.xml";
    // Preferences tabs that are not settings to import from another viewer.
    const std::set<std::string> PREFS_TABS_LEFT_OUT = { "panel_preferences_backup.xml",
                                                        "panel_preferences_crashreports.xml",
                                                        "panel_preferences_graphics1.xml", SKIN_XUI };

    bool starts_with(const std::string& s, const std::string& prefix)
    {
        return s.compare(0, prefix.size(), prefix) == 0;
    }

    bool ends_with(const std::string& s, const std::string& suffix)
    {
        return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    bool contains(const std::string& s, const std::string& part)
    {
        return s.find(part) != std::string::npos;
    }

    std::string trim_slash(std::string path)
    {
        while (path.size() > 1 && path.back() == '/')
        {
            path.pop_back();
        }
        return path;
    }

    std::string join(const std::string& dir, const std::string& name)
    {
        return trim_slash(dir) + "/" + name;
    }

    bool read_llsd(const std::string& path, LLSD& out)
    {
        llifstream file(path.c_str(), std::ios::in | std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }
        out = LLSD();
        return LLSDSerialize::fromXML(out, file) != LLSDParser::PARSE_FAILURE && out.isMap();
    }

    bool write_llsd(const std::string& path, const LLSD& data)
    {
        llofstream file(path.c_str(), std::ios::out | std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }
        LLSDSerialize::toPrettyXML(data, file);
        file.close();
        return !file.fail();
    }

    /// The control names a XUI file and the files it includes show.
    void collect_controls(LLXMLNodePtr node, std::set<std::string>& names, std::set<std::string>& files,
                          const std::set<std::string>& left_out);

    void collect_file(const std::string& filename, std::set<std::string>& names, std::set<std::string>& files,
                      const std::set<std::string>& left_out)
    {
        if (left_out.count(filename) || !files.insert(filename).second)
        {
            return;
        }
        LLXMLNodePtr root;
        if (LLUICtrlFactory::getLayeredXMLNode(filename, root) && root.notNull())
        {
            collect_controls(root, names, files, left_out);
        }
    }

    void collect_controls(LLXMLNodePtr node, std::set<std::string>& names, std::set<std::string>& files,
                          const std::set<std::string>& left_out)
    {
        std::string value;
        if (node->getAttributeString("control_name", value) && !value.empty())
        {
            names.insert(value);
        }
        if (node->getAttributeString("filename", value) && ends_with(value, ".xml"))
        {
            collect_file(value, names, files, left_out);
        }
        for (LLXMLNodePtr child = node->getFirstChild(); child.notNull(); child = child->getNextSibling())
        {
            collect_controls(child, names, files, left_out);
        }
    }

    struct Rules
    {
        std::set<std::string> core_graphics; // always graphics
        std::set<std::string> other_graphics; // graphics unless on another Preferences tab
        std::set<std::string> skin;
        std::set<std::string> prefs;          // shown on a Preferences tab other than Graphics and Skins

        Rules()
        {
            const std::set<std::string> none;
            for (const char* file : CORE_GRAPHICS_XUI)
            {
                std::set<std::string> seen;
                collect_file(file, core_graphics, seen, none);
            }
            for (const char* file : OTHER_GRAPHICS_XUI)
            {
                std::set<std::string> seen;
                collect_file(file, other_graphics, seen, none);
            }
            std::set<std::string> seen_skin;
            collect_file(SKIN_XUI, skin, seen_skin, none);
            std::set<std::string> seen_prefs;
            collect_file("floater_preferences.xml", prefs, seen_prefs, PREFS_TABS_LEFT_OUT);
            LL_INFOS("SettingsImport") << "graphics controls: " << core_graphics.size() << " + " << other_graphics.size()
                                       << ", skin " << skin.size() << ", other Preferences tabs " << prefs.size()
                                       << " (" << seen_prefs.size() << " files)" << LL_ENDL;
        }
    };

    bool graphics_name(const std::string& name)
    {
        for (const char* prefix : GRAPHICS_PREFIXES)
        {
            if (starts_with(name, prefix))
            {
                return true;
            }
        }
        for (const char* part : GRAPHICS_PARTS)
        {
            if (contains(name, part))
            {
                return true;
            }
        }
        return GRAPHICS_NAMES.count(name) > 0;
    }

    bool folder_setting(const std::string& name)
    {
        return ends_with(name, "Path") || ends_with(name, "Dir") || ends_with(name, "Directory") ||
               ends_with(name, "Folder") || ends_with(name, "Location");
    }

    /// Why a setting from the source is left out; empty when it is imported.
    std::string skip_reason(LLControlGroup& group, const std::string& name, const LLSD& entry, const Rules& rules,
                            const std::string& source_dir, bool& asks_for_folder)
    {
        LLControlVariable* control = group.getControl(name);
        if (!control)
        {
            return "not a Luminous setting";
        }
        if (!entry.isMap() || !entry.has("Value") ||
            LLControlGroup::typeStringToEnum(entry["Type"].asString()) != control->type())
        {
            return "another type";
        }
        if (!control->isPersisted() || !control->isBackupable())
        {
            return "machine or session (kept out of backups)";
        }
        if (CHANGED_DEFAULTS.count(name))
        {
            return "default changed in Luminous";
        }
        if (MACHINE_NAMES.count(name) || contains(name, "Cache") || contains(name, "Crash"))
        {
            return "machine, session or test";
        }
        if (LOGIN_NAMES.count(name) || starts_with(name, "Login") || starts_with(name, "Updater") ||
            (control->type() == TYPE_STRING && (contains(name, "URL") || contains(name, "URI"))))
        {
            return "grid, login, update or URL";
        }
        if (starts_with(name, "Window") || starts_with(name, "FullScreen") || starts_with(name, "MinWindow") ||
            ends_with(name, "Rect") || starts_with(name, "floater_") || starts_with(name, "layout_size_"))
        {
            return "window";
        }
        if (SKIN_NAMES.count(name))
        {
            return "skin or font";
        }
        if (rules.core_graphics.count(name))
        {
            return "graphics";
        }
        if (!rules.prefs.count(name))
        {
            if (rules.other_graphics.count(name) || graphics_name(name))
            {
                return "graphics";
            }
            if (rules.skin.count(name))
            {
                return "skin or font";
            }
            if (starts_with(name, "Debug"))
            {
                return "debug";
            }
        }
        if (control->type() == TYPE_STRING && folder_setting(name))
        {
            const std::string path = trim_slash(entry["Value"].asString());
            if (starts_with(path, "/"))
            {
                const std::string source = trim_slash(source_dir);
                if (path == source || starts_with(path, source + "/"))
                {
                    return "folder inside the other viewer's own folder";
                }
                if (!LLFile::isdir(path))
                {
                    return "folder missing";
                }
                const std::string home = trim_slash(LLStringUtil::getenv("HOME"));
                for (const char* asked : { "/Documents", "/Desktop", "/Downloads" })
                {
                    if (!home.empty() && (path == home + asked || starts_with(path, home + asked + "/")))
                    {
                        asks_for_folder = true;
                    }
                }
            }
        }
        return std::string();
    }

    /// Picks the settings of a source file that Luminous takes; logs the rest by reason.
    LLSD filter_settings(LLControlGroup& group, const LLSD& source, const Rules* rules, const std::string& source_dir,
                         const std::string& what, S32& skipped, bool& asks_for_folder)
    {
        LLSD taken = LLSD::emptyMap();
        std::map<std::string, std::vector<std::string>> left_out;
        for (LLSD::map_const_iterator it = source.beginMap(); it != source.endMap(); ++it)
        {
            const std::string reason = rules ? skip_reason(group, it->first, it->second, *rules, source_dir, asks_for_folder)
                                             : std::string();
            LLControlVariable* control = group.getControl(it->first);
            if (!rules && (!control || !it->second.isMap() || !it->second.has("Value") ||
                           LLControlGroup::typeStringToEnum(it->second["Type"].asString()) != control->type()))
            {
                left_out["not known or another type"].push_back(it->first);
            }
            else if (reason.empty())
            {
                taken[it->first] = it->second["Value"];
            }
            else
            {
                left_out[reason].push_back(it->first);
            }
        }
        for (const auto& [reason, names] : left_out)
        {
            std::string list;
            for (const std::string& name : names)
            {
                list += (list.empty() ? "" : " ") + name;
            }
            LL_INFOS("SettingsImport") << what << ": left out " << names.size() << " (" << reason << "): " << list
                                       << LL_ENDL;
            skipped += (S32)names.size();
        }
        std::string list;
        for (LLSD::map_const_iterator it = taken.beginMap(); it != taken.endMap(); ++it)
        {
            list += (list.empty() ? "" : " ") + it->first;
        }
        LL_INFOS("SettingsImport") << what << ": importing " << taken.size() << ": " << list << LL_ENDL;
        return taken;
    }

    /// Writes a settings group to its file as the viewer would at quit, with the imported values in place.
    bool write_group(LLControlGroup& group, const std::string& filename, const LLSD& imports)
    {
        struct Collect : public LLControlGroup::ApplyFunctor
        {
            LLSD out = LLSD::emptyMap();
            void apply(const std::string& name, LLControlVariable* control) override
            {
                if (control->shouldSave(true))
                {
                    out[name]["Type"] = LLControlGroup::typeEnumToString(control->type());
                    out[name]["Comment"] = control->getComment();
                    out[name]["Value"] = control->getSaveValue();
                    out[name]["Backup"] = control->isBackupable();
                }
            }
        } collect;
        group.applyToAll(&collect);
        for (LLSD::map_const_iterator it = imports.beginMap(); it != imports.endMap(); ++it)
        {
            LLControlVariable* control = group.getControl(it->first);
            if (control)
            {
                LLSD& out = collect.out[it->first];
                out["Type"] = LLControlGroup::typeEnumToString(control->type());
                out["Comment"] = control->getComment();
                out["Value"] = it->second;
                out["Backup"] = control->isBackupable();
            }
        }
        const bool written = write_llsd(filename, collect.out);
        LL_INFOS("SettingsImport") << (written ? "wrote " : "could not write ") << filename << " ("
                                   << imports.size() << " imported)" << LL_ENDL;
        return written;
    }

    void copy_file(const std::string& from, const std::string& to)
    {
        const bool copied = LLFile::copy(from, to);
        LL_INFOS("SettingsImport") << (copied ? "copied " : "could not copy ") << from << " to " << to << LL_ENDL;
    }

}

std::string LuminousSettingsImport::displayPath(const std::string& path)
{
    const std::string home = trim_slash(LLStringUtil::getenv("HOME"));
    if (!home.empty() && starts_with(path, home + "/"))
    {
        return "~" + path.substr(home.size());
    }
    return path;
}

std::vector<LuminousSettingsImport::Source> LuminousSettingsImport::findSources()
{
    std::vector<Source> sources;
    const std::string chosen = trim_slash(gSavedSettings.getString("LuminousImportSourceDir"));
    if (!chosen.empty())
    {
        if (LLFile::isfile(join(chosen, "user_settings/settings.xml")))
        {
            sources.push_back({ gDirUtilp->getBaseFileName(chosen, false), chosen });
        }
        LL_INFOS("SettingsImport") << "source from LuminousImportSourceDir: " << chosen
                                   << (sources.empty() ? " (no user_settings/settings.xml)" : "") << LL_ENDL;
        return sources;
    }
    // The viewers' folders sit beside Luminous's own in Application Support.
    const std::string app_support = trim_slash(gDirUtilp->getDirName(trim_slash(gDirUtilp->getOSUserAppDir())));
    const std::pair<const char*, const char*> viewers[] = { { "Firestorm", "Firestorm" }, { "Second Life", "SecondLife" } };
    for (const auto& [viewer, folder] : viewers)
    {
        const std::string dir = join(app_support, folder);
        if (LLFile::isfile(join(dir, "user_settings/settings.xml")))
        {
            sources.push_back({ viewer, dir });
        }
        LL_INFOS("SettingsImport") << "looked in " << dir << ": "
                                   << (!sources.empty() && sources.back().dir == dir ? "found" : "no settings") << LL_ENDL;
    }
    return sources;
}

LuminousSettingsImport::Plan LuminousSettingsImport::makePlan(const Source& source)
{
    Plan plan;
    plan.source = source;
    const std::string user_settings = join(source.dir, "user_settings");
    const std::string settings_file = join(user_settings, "settings.xml");
    LLSD settings;
    if (!read_llsd(settings_file, settings))
    {
        LLSD args;
        args["FILE"] = displayPath(settings_file);
        plan.error = LLTrans::getString("LuminousImportUnreadable", args);
        return plan;
    }

    const Rules rules;
    plan.global = filter_settings(gSavedSettings, settings, &rules, source.dir, "settings", plan.skipped,
                                  plan.asks_for_folder);

    LLSD dialogs;
    const std::string dialogs_file =
        join(user_settings, LLAppViewer::instance()->getSettingsFilename("User", "Warnings"));
    if (read_llsd(dialogs_file, dialogs))
    {
        S32 skipped_dialogs = 0;
        bool unused = false;
        plan.warnings = filter_settings(gWarningSettings, dialogs, nullptr, source.dir, "dialogs", skipped_dialogs, unused);
    }

    for (const char* file : GLOBAL_FILES)
    {
        if (LLFile::isfile(join(user_settings, file)))
        {
            plan.global_files.push_back(file);
        }
    }
    if (LLFile::isfile(join(user_settings, MERGED_GRIDS)))
    {
        plan.global_files.push_back(MERGED_GRIDS);
    }
    for (const char* folder : GLOBAL_FOLDERS)
    {
        const std::string dir = join(user_settings, folder) + "/";
        if (!LLFile::isdir(dir))
        {
            continue;
        }
        std::string name;
        while (gDirUtilp->getNextFileInDir(dir, "*", name))
        {
            if (!name.empty() && name[0] != '.' && LLFile::isfile(dir + name))
            {
                plan.global_files.push_back(std::string(folder) + "/" + name);
            }
        }
    }

    // The account part needs the account's own settings, which exist only while logged in.
    plan.logged_in = !gSavedSettings.getString("PerAccountSettingsFile").empty() &&
                     !gDirUtilp->getLindenUserDir().empty();
    if (plan.logged_in)
    {
        plan.account_name = gDirUtilp->getBaseFileName(trim_slash(gDirUtilp->getLindenUserDir()), false);
        const std::string account_dir = join(source.dir, plan.account_name);
        LLSD account;
        const std::string account_settings =
            join(account_dir, LLAppViewer::instance()->getSettingsFilename("Default", "PerAccount"));
        if (LLFile::isdir(account_dir))
        {
            plan.account_found = true;
            if (read_llsd(account_settings, account))
            {
                plan.account = filter_settings(gSavedPerAccountSettings, account, &rules, source.dir,
                                               "account settings", plan.skipped, plan.asks_for_folder);
            }
            for (const char* file : ACCOUNT_FILES)
            {
                if (LLFile::isfile(join(account_dir, file)))
                {
                    plan.account_files.push_back(file);
                }
            }
        }
        LL_INFOS("SettingsImport") << "account folder " << account_dir << (plan.account_found ? "" : " not found")
                                   << LL_ENDL;
    }

    if (plan.global.size() + plan.warnings.size() + plan.account.size() == 0 && plan.global_files.empty() &&
        plan.account_files.empty())
    {
        LLSD args;
        args["VIEWER"] = source.viewer;
        plan.error = LLTrans::getString("LuminousImportNothing", args);
    }
    LL_INFOS("SettingsImport") << "plan from " << source.dir << ": " << plan.global.size() << " settings, "
                               << plan.warnings.size() << " dialog choices, " << plan.global_files.size()
                               << " files; account " << (plan.logged_in ? plan.account_name : "(not logged in)")
                               << ": " << plan.account.size() << " settings, " << plan.account_files.size()
                               << " files; " << plan.skipped << " settings left out" << LL_ENDL;
    return plan;
}

LLSD LuminousSettingsImport::confirmArgs(const Plan& plan)
{
    LLSD args;
    args["VIEWER"] = plan.source.viewer;
    args["FOLDER"] = displayPath(plan.source.dir);
    args["SETTINGS"] = llformat("%d", (S32)(plan.global.size() + plan.warnings.size()));
    args["FILES"] = llformat("%d", (S32)plan.global_files.size());

    LLSD account_args;
    account_args["VIEWER"] = plan.source.viewer;
    std::string name;
    LLAgentUI::buildFullname(name);
    account_args["NAME"] = name.empty() ? plan.account_name : name;
    account_args["SETTINGS"] = llformat("%d", (S32)plan.account.size());
    account_args["FILES"] = llformat("%d", (S32)plan.account_files.size());
    args["ACCOUNT"] = LLTrans::getString(!plan.logged_in     ? "LuminousImportAccountLogin"
                                         : plan.account_found ? "LuminousImportAccount"
                                                              : "LuminousImportAccountMissing",
                                         account_args);
    args["FOLDER_NOTE"] = plan.asks_for_folder ? LLTrans::getString("LuminousImportFolderNote") : std::string();
    return args;
}

bool LuminousSettingsImport::apply(const Plan& plan, std::string& error)
{
    const std::string user_settings = join(plan.source.dir, "user_settings");

    const std::string global_file = gSavedSettings.getString("ClientSettingsFile");
    if (!write_group(gSavedSettings, global_file, plan.global))
    {
        LLSD args;
        args["FILE"] = displayPath(global_file);
        error = LLTrans::getString("LuminousImportWriteFailed", args);
        return false;
    }
    if (plan.warnings.size() > 0)
    {
        write_group(gWarningSettings,
                    gDirUtilp->getExpandedFilename(LL_PATH_USER_SETTINGS,
                                                   LLAppViewer::instance()->getSettingsFilename("User", "Warnings")),
                    plan.warnings);
    }

    for (const std::string& file : plan.global_files)
    {
        const std::string to = gDirUtilp->getExpandedFilename(LL_PATH_USER_SETTINGS, file);
        if (file == MERGED_GRIDS)
        {
            // Luminous's own grids stay; the other viewer's are added.
            LLSD grids = LLSD::emptyMap();
            LLSD theirs;
            read_llsd(to, grids);
            if (read_llsd(join(user_settings, file), theirs))
            {
                for (LLSD::map_const_iterator it = theirs.beginMap(); it != theirs.endMap(); ++it)
                {
                    if (!grids.has(it->first))
                    {
                        grids[it->first] = it->second;
                    }
                }
                LL_INFOS("SettingsImport") << (write_llsd(to, grids) ? "merged " : "could not merge ") << file << LL_ENDL;
            }
            continue;
        }
        // Make the file's folders, outermost first (presets before presets/camera).
        for (size_t slash = file.find('/'); slash != std::string::npos; slash = file.find('/', slash + 1))
        {
            LLFile::mkdir(gDirUtilp->getExpandedFilename(LL_PATH_USER_SETTINGS, file.substr(0, slash)));
        }
        copy_file(join(user_settings, file), to);
    }

    if (plan.logged_in && plan.account_found)
    {
        const std::string account_dir = join(plan.source.dir, plan.account_name);
        const std::string account_file = gSavedSettings.getString("PerAccountSettingsFile");
        if (!write_group(gSavedPerAccountSettings, account_file, plan.account))
        {
            LLSD args;
            args["FILE"] = displayPath(account_file);
            error = LLTrans::getString("LuminousImportWriteFailed", args);
            return false;
        }
        for (const std::string& file : plan.account_files)
        {
            if (file == "tracked_regions.json" && LLFloaterReg::findInstance("region_tracker"))
            {
                // The open Region Tracker writes its own list when it closes at quit.
                LL_INFOS("SettingsImport") << "left out " << file << ": the Region Tracker is open" << LL_ENDL;
                continue;
            }
            if (file == "volume_settings.xml" && LLSpeakerVolumeStorage::instanceExists())
            {
                // It writes its volumes at quit; made again, it reads the imported file.
                LLSpeakerVolumeStorage::deleteSingleton();
            }
            copy_file(join(account_dir, file), gDirUtilp->getExpandedFilename(LL_PATH_PER_SL_ACCOUNT, file));
            if (file == "filters.xml")
            {
                // The inventory writes its filters at quit unless told not to.
                LLPanelMainInventory::sSaveFilters = false;
            }
            else if (file == "toolbars.xml" && gToolBarView)
            {
                // The toolbars write their file when they close at quit, so they take the imported one now.
                gToolBarView->clearToolbars();
                gToolBarView->loadToolbars(false);
            }
#ifdef OPENSIM
            else if (file == "muted_groups.xml" && LLGridManager::instance().isInOpenSim())
            {
                exoGroupMuteList::instance().loadMuteList();
            }
#endif
        }
    }
    return true;
}

/**
 * @file luminousai.cpp
 * @brief The AI assistant's switch: Preferences > Extras > "Allow an AI assistant".
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"

#include "luminousai.h"

#include "llcheckboxctrl.h"
#include "llcommandmanager.h"
#include "llfloaterreg.h"
#include "llmenugl.h"
#include "llnotificationsutil.h"
#include "llpanel.h"
#include "llsecapi.h"
#include "llstartup.h"
#include "lltabcontainer.h"
#include "lltextbox.h"
#include "lltoolbarview.h"
#include "lltrans.h"
#include "llviewercontrol.h"
#include "lumenaikeys.h"

#include <filesystem>

namespace
{
    bool sOn = false;

    // The switch (global, as RestrainedLove is): one person's choice covers their accounts.
    const char* const ENABLED     = "LuminousAIEnabled";
    // How many times the assistant was turned on; the buttons are added once for each.
    const char* const TURNED_ON   = "LuminousAITurnedOn";
    // Per account: the TURNED_ON count the toolbar buttons were last added for.
    const char* const BUTTONS_FOR = "LuminousAIButtonsAddedFor";
    // Set by "Turn off and remove my keys and its memory": the files go again at the next
    // start, before anything could write them.
    const char* const REMOVE_DATA = "LuminousAIRemoveData";

    // The menu items the assistant adds: the Comm menu's three, the inventory gear menu's Undo
    // and Redo with their separator.
    const char* const MENU_ITEMS[] = { "Assistant", "Skills", "Assistant Memory",
                                       "lumen_undo", "lumen_redo", "lumen_undo_separator" };

    // The assistant's files in each account folder.
    const char* const ACCOUNT_FILES[] = {
        "ai_memory.txt", "ai_remembered.txt",
        "notecard_cache.db", "notecard_cache.db-journal", "notecard_cache.db-wal", "notecard_cache.db-shm",
        "lumen_skills_last_good.json", "lumen_skills_trusted.json", "lumen_skills_own.json",
        "lumen_skills_web.json" };

    // The folders it keeps in user_settings for the programs it can run (Codex, Claude Code,
    // Mistral Vibe). The programs' own sign-ins are elsewhere and stay.
    const char* const WORK_FOLDERS[] = { "codex_work", "claude_code", "vibe" };

    // The skill keys' entries in the protected store (lumenaiskills.cpp).
    const char* const SKILL_KEY_STORE = "lumen_skill_key";

    bool isAssistantSetting(const std::string& name)
    {
        return (name.rfind("LumenAI", 0) == 0 || name.rfind("LuminousAI", 0) == 0) && name != ENABLED;
    }

    void hideSettings(LLControlGroup& group)
    {
        struct Hider : public LLControlGroup::ApplyFunctor
        {
            void apply(const std::string& name, LLControlVariable* control) override
            {
                if (control && isAssistantSetting(name))
                {
                    control->setHiddenFromSettingsEditor(true);
                }
            }
        } hider;
        group.applyToAll(&hider);
    }

    void removeFiles()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        for (const char* folder : WORK_FOLDERS)
        {
            fs::remove_all(fs::path(gDirUtilp->getExpandedFilename(LL_PATH_USER_SETTINGS, folder)), ec);
        }
        const fs::path base(gDirUtilp->getOSUserAppDir());
        for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code dir_ec;
            if (!it->is_directory(dir_ec))
            {
                continue;
            }
            for (const char* file : ACCOUNT_FILES)
            {
                std::error_code file_ec;
                fs::remove(it->path() / file, file_ec);
            }
        }
        std::error_code pic_ec;
        fs::remove(fs::path(gDirUtilp->getExpandedFilename(LL_PATH_LOGS, "lumen-picture.jpg")), pic_ec);
        LL_INFOS("LuminousAI") << "Removed the AI assistant's files" << LL_ENDL;
    }

    void removeKeys()
    {
        for (const std::string& provider : LumenAIKeys::providers())
        {
            LumenAIKeys::clear(provider);
        }
        if (gSecAPIHandler)
        {
            gSecAPIHandler->deleteProtectedDataType(SKILL_KEY_STORE);
            gSecAPIHandler->syncProtectedMap();
        }
        LL_INFOS("LuminousAI") << "Removed the AI assistant's keys" << LL_ENDL;
    }

    // While off nothing of the assistant runs, but one thing it did is still undone: a pose it played may have
    // switched the AO off for the pose (per account, LumenPosePausedAO, lumenaictl.cpp), and the AO is given back
    // at the next login, as the assistant itself does when it is on.
    void giveBackAOAtLogin()
    {
        LLEventPumps::instance().obtain("mainloop").listen("LuminousAIGiveBackAO",
            [](const LLSD&)
            {
                if (LLStartUp::getStartupState() < STATE_STARTED)
                {
                    return false;
                }
                const char* const paused = "LumenPosePausedAO";
                if (gSavedPerAccountSettings.controlExists(paused) && gSavedPerAccountSettings.getBOOL(paused))
                {
                    gSavedPerAccountSettings.setBOOL("UseAO", true);
                    gSavedPerAccountSettings.setBOOL(paused, false);
                    LL_INFOS("Luminous") << "The AO a pose switched off last session is switched back on" << LL_ENDL;
                }
                LLEventPumps::instance().obtain("mainloop").stopListening("LuminousAIGiveBackAO");
                return false;
            });
    }

    void refreshOpenPreferences()
    {
        if (LLFloater* prefs = LLFloaterReg::findInstance("preferences"))
        {
            LuminousAI::refreshSwitch(prefs);
        }
    }

    bool onTurnOn(const LLSD& notification, const LLSD& response)
    {
        if (LLNotificationsUtil::getSelectedOption(notification, response) == 0)
        {
            gSavedSettings.setU32(TURNED_ON, gSavedSettings.getU32(TURNED_ON) + 1);
            gSavedSettings.setBOOL(ENABLED, true);
            LL_INFOS("LuminousAI") << "The AI assistant will be on from the next start" << LL_ENDL;
        }
        refreshOpenPreferences();
        return false;
    }

    bool onTurnOff(const LLSD& notification, const LLSD& response)
    {
        const S32 option = LLNotificationsUtil::getSelectedOption(notification, response);
        if (option == 0 || option == 1)
        {
            gSavedSettings.setBOOL(ENABLED, false);
            LL_INFOS("LuminousAI") << "The AI assistant will be off from the next start" << LL_ENDL;
        }
        if (option == 1)
        {
            removeKeys();
            removeFiles();
            gSavedSettings.setBOOL(REMOVE_DATA, true);
        }
        refreshOpenPreferences();
        return false;
    }

    // The box is not tied to the setting: it asks first, and the answer changes the setting.
    // Called with no control (a LEAP script's "UI" call of Luminous.AISwitch), the parameter says which way: the
    // same dialog is shown, and only its answer changes the setting.
    void onSwitch(LLUICtrl* ctrl, const LLSD& param)
    {
        LLCheckBoxCtrl* box = dynamic_cast<LLCheckBoxCtrl*>(ctrl);
        if (ctrl && !box)
        {
            return;
        }
        const bool wanted = box ? box->get() : param.asBoolean();
        const bool now = gSavedSettings.getBOOL(ENABLED);
        if (box)
        {
            box->set(now);
        }
        if (wanted == now)
        {
            return;
        }
        if (wanted)
        {
            LLNotificationsUtil::add("LuminousAITurnOn", LLSD(), LLSD(), &onTurnOn);
        }
        else
        {
            LLNotificationsUtil::add("LuminousAITurnOff", LLSD(), LLSD(), &onTurnOff);
        }
    }
}

void LuminousAI::init()
{
    sOn = gSavedSettings.getBOOL(ENABLED);
    LLCommandManager::setFeatureEnabled("ai", sOn);
    LLUICtrl::CommitCallbackRegistry::defaultRegistrar().add("Luminous.AISwitch",
        [](LLUICtrl* ctrl, const LLSD& param) { onSwitch(ctrl, param); });

    if (gSavedSettings.getBOOL(REMOVE_DATA))
    {
        removeFiles();
        gSavedSettings.setBOOL(REMOVE_DATA, false);
    }

    if (sOn)
    {
        // Turned on without the box (Debug Settings): the buttons all the same.
        if (gSavedSettings.getU32(TURNED_ON) == 0)
        {
            gSavedSettings.setU32(TURNED_ON, 1);
        }
        LL_INFOS("LuminousAI") << "The AI assistant is on" << LL_ENDL;
    }
    else
    {
        hideSettings(gSavedSettings);
        hideSettings(gSavedPerAccountSettings);
        giveBackAOAtLogin();
    }
}

bool LuminousAI::on()
{
    return sOn;
}

void LuminousAI::addToolbarButtonsOnce(LLToolBarView& view)
{
    if (!sOn || !gSavedPerAccountSettings.controlExists(BUTTONS_FOR))
    {
        return;
    }
    const U32 turned_on = gSavedSettings.getU32(TURNED_ON);
    if (gSavedPerAccountSettings.getU32(BUTTONS_FOR) == turned_on)
    {
        return;
    }
    // In reverse, so that each lands at the front: Assistant first, then Skills.
    for (const char* name : { "skills", "assistant" })
    {
        const LLCommandId id(name);
        if (LLCommandManager::instance().getCommand(id) && view.hasCommand(id) == LLToolBarEnums::TOOLBAR_NONE)
        {
            view.addCommand(id, LLToolBarEnums::TOOLBAR_LEFT, 0);
        }
    }
    gSavedPerAccountSettings.setU32(BUTTONS_FOR, turned_on);
    LL_INFOS("LuminousAI") << "Added the Assistant and Skills buttons to the toolbar" << LL_ENDL;
}

void LuminousAI::removeMenuItems(LLMenuGL* menu)
{
    if (sOn || !menu)
    {
        return;
    }
    std::vector<LLMenuItemGL*> doomed;
    for (LLMenuItemGL* item : *menu->getItems())
    {
        if (!item)
        {
            continue;
        }
        if (LLMenuItemBranchGL* branch = dynamic_cast<LLMenuItemBranchGL*>(item))
        {
            removeMenuItems(branch->getBranch());
        }
        for (const char* name : MENU_ITEMS)
        {
            if (item->getName() == name)
            {
                doomed.push_back(item);
                break;
            }
        }
    }
    for (LLMenuItemGL* item : doomed)
    {
        menu->removeChild(item);
        delete item;
    }
    if (!doomed.empty())
    {
        menu->needsArrange();
    }
}

void LuminousAI::addPreferencesTab(LLTabContainer* tabs)
{
    if (!sOn || !tabs || tabs->getPanelByName("ai"))
    {
        return;
    }
    // The panel's own class, from the registry a class="..." in XUI is looked up
    // in. LLPanel::createFactoryPanel() does not look there: it answers with a
    // plain LLPanel, which shows every provider's fields at once and saves no key.
    LLPanel* panel = LLRegisterPanelClass::instance().createPanelClass("panel_preference_ai");
    if (!panel)
    {
        return;
    }
    if (!panel->buildFromFile("panel_preferences_ai.xml"))
    {
        delete panel;
        return;
    }
    panel->setName("ai");
    S32 at = LLTabContainer::END;
    if (LLPanel* advanced = tabs->getPanelByName("advanced1"))
    {
        at = tabs->getIndexForPanel(advanced) + 1;
    }
    tabs->addTabPanel(LLTabContainer::TabPanelParams()
                          .panel(panel)
                          .label(LLTrans::getString("LuminousAITab"))
                          .insert_at((LLTabContainer::eInsertionPoint)at));
}

void LuminousAI::refreshSwitch(LLPanel* preferences)
{
    if (!preferences)
    {
        return;
    }
    const bool setting = gSavedSettings.getBOOL(ENABLED);
    if (LLCheckBoxCtrl* box = preferences->findChild<LLCheckBoxCtrl>("checkLuminousAI"))
    {
        box->set(setting);
    }
    if (LLTextBox* note = preferences->findChild<LLTextBox>("textLuminousAIRestart"))
    {
        note->setText(LLTrans::getString(setting != sOn ? "LuminousAIPendingRestart" : "LuminousAIRequiresRestart"));
    }
}

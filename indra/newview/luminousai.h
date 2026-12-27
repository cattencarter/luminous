/**
 * @file luminousai.h
 * @brief The AI assistant's switch: Preferences > Extras > "Allow an AI assistant".
 *
 * The switch is off by default. While it is off, nothing of the assistant is set up: no
 * toolbar commands, windows, menu items, AI tab, notices or settings in Debug Settings, and
 * nothing of it starts. Its value is read once at startup and holds for the session; a
 * change takes effect at the next start, both ways.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * $/LicenseInfo$
 */

#ifndef LUMINOUS_AI_H
#define LUMINOUS_AI_H

class LLMenuGL;
class LLPanel;
class LLTabContainer;
class LLToolBarView;

namespace LuminousAI
{
    // Reads the switch (LuminousAIEnabled). Called once, after the settings are loaded and
    // before anything it gates is set up. While off, it also hides the assistant's settings
    // from Debug Settings and removes what the person asked to remove at the last turn-off.
    void init();

    // The switch as it was at startup; false before init().
    bool on();

    // After the toolbars are loaded: adds the Assistant and Skills buttons once after each
    // time the assistant is turned on (per account), unless a toolbar has them already.
    void addToolbarButtonsOnce(LLToolBarView& view);

    // While off: takes the assistant's items out of a menu and its submenus (the main menu,
    // the inventory's gear menu). Removed rather than hidden, as the menu search in the status
    // bar finds hidden items too.
    void removeMenuItems(LLMenuGL* menu);

    // While on: adds the AI tab to Preferences, after Advanced. While off it is never built.
    void addPreferencesTab(LLTabContainer* tabs);

    // Sets the switch's box and its note ("requires restart" / "pending restart") from the
    // setting, in the Preferences floater given.
    void refreshSwitch(LLPanel* preferences);
}

#endif // LUMINOUS_AI_H

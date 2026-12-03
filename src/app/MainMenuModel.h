#pragma once

#include <JuceHeader.h>

#include <functional>

namespace mini_daw_app_menu
{

struct MainMenuActions
{
    std::function<void()> saveProject;
    std::function<void()> loadProject;
    std::function<void()> newProject;
    std::function<void()> openAudioMixdown;
    /// P1J (steering §16.6): explicit portable packaging operation.
    std::function<void()> preparePortableProject;
    std::function<void()> openAudioSettings;
    std::function<void()> openHelp;
    /// Window > Mixer (F3): show / hide the single mixer window.
    std::function<void()> toggleMixerWindow;
    /// Whether the mixer window is visible right now (ticks the menu item).
    std::function<bool()> isMixerWindowVisible;
    /// Edit > Insert silence...: opens the dialog, suggesting the bar the playhead is in.
    std::function<void()> insertSilence;
    /// "" when Insert silence is available; otherwise the reason (item disabled, reason shown).
    std::function<juce::String()> insertSilenceUnavailableReason;
};

enum class MainMenuCommandId : int
{
    FileSaveProject = 1,
    FileLoadProject = 2,
    FileNewProject = 5,
    FileAudioMixdown = 3,
    FilePreparePortableProject = 4,
    AudioSettings = 10,
    HelpRoot = 20,
    WindowMixer = 30,
    EditInsertSilence = 40,
};

/// Standard top-level menu bar (File / Edit / Audio / Window / Help) for the main transport shell.
class MainMenuModel final : public juce::MenuBarModel
{
public:
    explicit MainMenuModel(MainMenuActions actions);

    juce::StringArray getMenuBarNames() override;

    juce::PopupMenu getMenuForIndex(int topLevelMenuIndex,
                                    const juce::String& menuName) override;

    void menuItemSelected(int menuItemID, int topLevelMenuIndex) override;

private:
    MainMenuActions actions_;
};

} // namespace mini_daw_app_menu
